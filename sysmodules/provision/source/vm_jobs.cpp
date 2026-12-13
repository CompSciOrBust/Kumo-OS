#include "vm_jobs.hpp"

#include "journal_file.hpp"
#include "provider.hpp"

#include <kumo/cloud/credential_config.hpp>
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <sys/stat.h>

namespace kumo::provision {
namespace {

constexpr char Directory[] = "system:/provision-vm-v1";
constexpr char Stage[] = "system:/provision-vm-v1/stage";
constexpr size_t MaxPending = 8;
constexpr Result StorageError = PROVISION_RESULT(ProvisionStorageError);

bool ValidId(const ProvisionRequestId &id) {
    return std::ranges::any_of(id.bytes, [](u8 byte) { return byte != 0; });
}

std::string Path(const ProvisionRequestId &id) {
    return std::string(Directory) + '/' + RequestIdHex(id);
}

class Progress final : public VmProgress {
public:
    Progress(const std::string &path, Mutex &mutex) : path_(path), mutex_(mutex) {}

    bool MarkSubmitted() override {
        const std::scoped_lock lock(mutex_);
        return Save(path_ + ".sent", u8{1}, Stage);
    }

    bool SaveCheckpoint(const VmCheckpoint &checkpoint) override {
        const std::scoped_lock lock(mutex_);
        return Save(path_ + ".progress", checkpoint, Stage);
    }

private:
    const std::string &path_;
    Mutex &mutex_;
};

bool Remove(const std::string &path) {
    return std::remove(path.c_str()) == 0 || errno == ENOENT;
}
}

VmJobs::~VmJobs() {
    if (!started_)
        return;
    {
        const std::scoped_lock lock(mutex_);
        stopping_ = true;
        condvarWakeOne(&ready_);
    }
    threadWaitForExit(&thread_);
    threadClose(&thread_);
}

bool VmJobs::Start() {
    if ((mkdir(Directory, 0700) && errno != EEXIST) || R_FAILED(fsdevCommitDevice("system")))
        return false;
    std::unique_ptr<DIR, decltype(&closedir)> directory(opendir(Directory), closedir);
    if (!directory)
        return false;
    for (;;) {
        errno = 0;
        const auto *entry = readdir(directory.get());
        if (!entry) {
            if (errno)
                return false;
            break;
        }
        const std::string_view name(entry->d_name);
        if (name.size() != 39 || !name.ends_with(".intent"))
            continue;
        const auto path = std::string(Directory) + '/' + std::string(name.substr(0, 32));
        ProvisionVmResult result{};
        if (Read(path + ".result", result) == ReadStatus::Missing)
            queue_.push_back(path);
    }
    directory.reset();
    if (R_FAILED(threadCreate(&thread_, [](void *self) { static_cast<VmJobs *>(self)->Run(); },
                              this, nullptr, 0x18000, 44, -2)))
        return false;
    started_ = R_SUCCEEDED(threadStart(&thread_));
    if (!started_)
        threadClose(&thread_);
    return started_;
}

Result VmJobs::Launch(const ProvisionRequestId &id, const wire::VmLaunchSpec &spec) {
    const auto length = strnlen(spec.alias, sizeof(spec.alias));
    if (length == sizeof(spec.alias) || !cloud::ValidAlias({spec.alias, length}) ||
        std::ranges::any_of(spec.alias + length, spec.alias + sizeof(spec.alias), [](char ch) { return ch; }))
        return PROVISION_RESULT(ProvisionInvalidArgument);
    VmIntent intent{.id = id};
    std::memcpy(intent.alias, spec.alias, sizeof(spec.alias));
    return Queue(intent);
}

Result VmJobs::Terminate(const ProvisionRequestId &id, const ProvisionVmRef &ref) {
    if (!ValidVmRef(ref))
        return PROVISION_RESULT(ProvisionInvalidArgument);
    VmIntent intent{.id = id};
    intent.launch.target = ref;
    return Queue(intent);
}

Result VmJobs::Queue(const VmIntent &requested) {
    if (!ValidId(requested.id))
        return PROVISION_RESULT(ProvisionInvalidArgument);
    const std::scoped_lock lock(mutex_);
    const auto path = Path(requested.id);
    VmIntent existing{};
    const auto found = Read(path + ".intent", existing);
    if (found == ReadStatus::Error)
        return StorageError;
    const bool launch = requested.alias[0] != 0;
    if (found == ReadStatus::Present) {
        const bool matches = std::memcmp(requested.alias, existing.alias, sizeof(requested.alias)) == 0 &&
            (launch || std::memcmp(&requested.launch.target, &existing.launch.target, sizeof(ProvisionVmRef)) == 0);
        return matches ? 0 : PROVISION_RESULT(ProvisionRequestMismatch);
    }
    ProvisionVmResult old{};
    if (Read(path + ".result", old) != ReadStatus::Missing)
        return StorageError;
    if (queue_.size() + !active_.empty() >= MaxPending)
        return PROVISION_RESULT(ProvisionBusy);

    auto intent = requested;
    if (launch) {
        const auto item = config_.vm_templates.find(intent.alias);
        if (item == config_.vm_templates.end())
            return PROVISION_RESULT(ProvisionNotFound);
        intent.launch = item->second;
        if (intent.launch.target.provider == ProvisionGcp) {
            const auto name = "hz-" + RequestIdHex(intent.id);
            std::memcpy(intent.launch.target.instance, name.data(), name.size());
        }
    }
    if (!Save(path + ".intent", intent, Stage))
        return StorageError;
    queue_.push_back(path);
    condvarWakeOne(&ready_);
    return 0;
}

Result VmJobs::Get(const ProvisionRequestId &id, ProvisionVmResult &out) {
    if (!ValidId(id))
        return PROVISION_RESULT(ProvisionInvalidArgument);
    const std::scoped_lock lock(mutex_);
    const auto path = Path(id);
    VmIntent intent{};
    const auto found = Read(path + ".intent", intent);
    if (found != ReadStatus::Present)
        return found == ReadStatus::Missing ? PROVISION_RESULT(ProvisionNotFound) : StorageError;
    const auto result = Read(path + ".result", out);
    if (result == ReadStatus::Present)
        return out.status >= ProvisionCreated && out.status <= ProvisionDestroyed ? 0 : StorageError;
    if (result == ReadStatus::Error || (path != active_ && std::ranges::find(queue_, path) == queue_.end()))
        return StorageError;
    VmCheckpoint checkpoint{};
    const auto saved = Read(path + ".progress", checkpoint);
    if (saved == ReadStatus::Error)
        return StorageError;
    out = {ProvisionPending, 0, saved == ReadStatus::Present ? checkpoint.vm : intent.launch.target};
    return 0;
}

Result VmJobs::Acknowledge(const ProvisionRequestId &id) {
    if (!ValidId(id))
        return PROVISION_RESULT(ProvisionInvalidArgument);
    const std::scoped_lock lock(mutex_);
    const auto path = Path(id);
    if (path == active_ || std::ranges::find(queue_, path) != queue_.end())
        return PROVISION_RESULT(ProvisionBusy);
    ProvisionVmResult result{};
    const auto saved = Read(path + ".result", result);
    VmIntent intent{};
    if (saved == ReadStatus::Error ||
        (saved == ReadStatus::Missing && Read(path + ".intent", intent) != ReadStatus::Missing))
        return StorageError;
    if (!Remove(path + ".intent") || R_FAILED(fsdevCommitDevice("system")))
        return StorageError;
    return Remove(path + ".sent") && Remove(path + ".progress") && Remove(path + ".result") &&
           R_SUCCEEDED(fsdevCommitDevice("system")) ? 0 : StorageError;
}

void VmJobs::Run() {
    for (;;) {
        VmIntent intent{};
        VmCheckpoint checkpoint{};
        u8 sent = 0;
        std::string path;
        bool valid;
        {
            std::unique_lock lock(mutex_);
            while (queue_.empty() && !stopping_)
                condvarWait(&ready_, mutex_.native_handle());
            if (stopping_)
                return;
            path = std::move(queue_.front());
            queue_.pop_front();
            active_ = path;
            valid = Read(path + ".intent", intent) == ReadStatus::Present && Path(intent.id) == path &&
                    Read(path + ".sent", sent) != ReadStatus::Error &&
                    Read(path + ".progress", checkpoint) != ReadStatus::Error;
        }
        Progress progress(path, mutex_);
        const auto result = valid ? ExecuteVm(config_, intent, sent, checkpoint, progress)
                                  : ProvisionVmResult{.status = ProvisionOutcomeUnknown};
        const std::scoped_lock lock(mutex_);
        Save(path + ".result", result, Stage);
        active_.clear();
    }
}

}
