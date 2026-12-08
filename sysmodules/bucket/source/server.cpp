#include "server.hpp"
#include "gcs_request.hpp"
#include <algorithm>
#include <atomic>
#include <bucket/protocol.hpp>
#include <bucket/wire.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <cstring>

namespace bucket {
using namespace kumo::ipc;

namespace {
constexpr CommandOptions mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

std::string Snapshot(InBuffer b, size_t maximum) {
    if (!b.GetSize() || b.GetSize() > maximum || !b.GetPointer())
        return {};
    return {reinterpret_cast<const char *>(b.GetPointer()), b.GetSize()};
}

bool PutMetadata(const gcs::ObjectMetadata &m, OutBuffer b, wire::Reply &reply) {
    // Header: size u64, name/type/revision lengths u32, then byte strings.
    const size_t n = 20 + m.name.size() + m.content_type.size() + m.revision.size();
    if (n > b.GetSize()) {
        reply.error = static_cast<u32>(Error::BufferTooSmall);
        reply.bytes_written = n;
        return false;
    }
    auto *p = static_cast<unsigned char *>(b.GetPointer());
    u32 sizes[]{static_cast<u32>(m.name.size()), static_cast<u32>(m.content_type.size()),
                static_cast<u32>(m.revision.size())};
    std::memcpy(p, &m.size, 8);
    std::memcpy(p + 8, sizes, 12);
    p += 20;
    for (const auto *s : {&m.name, &m.content_type, &m.revision}) {
        std::memcpy(p, s->data(), s->size());
        p += s->size();
    }
    reply.bytes_written = n;
    return true;
}

class ReadStream final : public ServiceObject {
  public:
    ReadStream(std::string bucket, std::string key, std::string revision, u64 position, u64 end,
               std::shared_ptr<RuntimeCredential> credential)
        : bucket_(std::move(bucket)), key_(std::move(key)), revision_(std::move(revision)),
          position_(position), end_(end), credential_(std::move(credential)) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<ReadStream, NoData, wire::Reply, 0, 1,
                        [](ReadStream &self, const NoData &, wire::Reply &out,
                           Arguments<0, 1> &args) -> Result {
                            std::scoped_lock guard(self.mutex_);
                            if (self.closed_) {
                                out.error = static_cast<u32>(Error::InvalidArgument);
                                return 0;
                            }
                            if (self.position_ >= self.end_) {
                                out.flags = 1;
                                return 0;
                            }
                            auto capacity = args.Out(0).GetSize();
                            if (!capacity || (capacity > MaxBlock)) {
                                out.error = static_cast<u32>(Error::InvalidArgument);
                                return 0;
                            }
                            auto amount =
                                static_cast<u32>(std::min<u64>(capacity, self.end_ - self.position_));
                            std::string data;
                            std::scoped_lock network(self.credential_->mutex);
                            auto e = self.credential_->backend->Read(self.bucket_, self.key_, self.revision_,
                                                                     self.position_, amount, data);
                            out.error = static_cast<u32>(e);
                            if (e == Error::Ok) {
                                if (data.size() != amount) {
                                    out.error = static_cast<u32>(Error::Internal);
                                    return 0;
                                }
                                std::memcpy(args.Out(0).GetPointer(), data.data(), data.size());
                                self.position_ += data.size();
                                out.bytes_written = data.size();
                            }
                            return 0;
                        }>(0, mapped),

            MakeCommand<ReadStream, NoData, NoData, 0, 0,
                        [](ReadStream &self, const NoData &, NoData &, Arguments<0, 0> &) -> Result {
                            std::scoped_lock lock(self.mutex_);
                            self.closed_ = true;
                            return 0;
                        }>(1),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    std::string bucket_, key_, revision_;
    u64 position_, end_;
    std::shared_ptr<RuntimeCredential> credential_;
    std::mutex mutex_;
    bool closed_ = false;
};

std::atomic<unsigned> active_writes{0};

class WriteStream final : public ServiceObject {
  public:
    WriteStream(std::string bucket, std::string key, std::string session, u64 size,
                std::shared_ptr<RuntimeCredential> credential)
        : bucket_(std::move(bucket)), key_(std::move(key)), session_(std::move(session)), size_(size),
          credential_(std::move(credential)) {}

    ~WriteStream() override {
        std::scoped_lock network(credential_->mutex);
        credential_->backend->DiscardUpload(session_);
        ReleaseSlot();
    }

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<WriteStream, NoData, wire::Reply, 1, 0,
                        [](WriteStream &self, const NoData &, wire::Reply &out,
                           Arguments<1, 0> &args) -> Result {
                            std::scoped_lock lock(self.mutex_);
                            auto n = args.In(0).GetSize();
                            if (self.closed_ || !n || (n > MaxBlock) || (n > self.size_ - self.received_)) {
                                out.error = static_cast<u32>(Error::InvalidArgument);
                                return 0;
                            }
                            constexpr size_t chunk = 256 * 1024;
                            const auto *source = reinterpret_cast<const char *>(args.In(0).GetPointer());
                            size_t remaining = n;
                            while (remaining) {
                                auto take = std::min(remaining, chunk - self.pending_.size());
                                self.pending_.append(source, take);
                                source += take;
                                remaining -= take;
                                self.received_ += take;
                                if (self.pending_.size() == chunk && self.received_ < self.size_) {
                                    gcs::ObjectMetadata ignored;
                                    std::scoped_lock network(self.credential_->mutex);
                                    auto e = self.credential_->backend->UploadChunk(
                                        self.session_, self.sent_, self.size_, self.pending_, false, ignored);
                                    if (e != Error::Ok) {
                                        self.closed_ = true;
                                        self.ReleaseSlot();
                                        out.error = static_cast<u32>(e);
                                        return 0;
                                    }
                                    self.sent_ += self.pending_.size();
                                    self.pending_.clear();
                                }
                            }
                            return 0;
                        }>(0, mapped),

            MakeCommand<WriteStream, NoData, wire::Reply, 0, 1,
                        [](WriteStream &self, const NoData &, wire::Reply &out,
                           Arguments<0, 1> &args) -> Result {
                            std::scoped_lock lock(self.mutex_);
                            if (self.closed_ || self.received_ != self.size_) {
                                out.error = static_cast<u32>(Error::InvalidArgument);
                                return 0;
                            }
                            if ((args.Out(0).GetSize() < 20 + MaxKey + MaxContentType + MaxRevision)) {
                                out.error = static_cast<u32>(Error::BufferTooSmall);
                                out.bytes_written = 20 + MaxKey + MaxContentType + MaxRevision;
                                return 0;
                            }
                            self.closed_ = true;
                            gcs::ObjectMetadata metadata;
                            std::scoped_lock network(self.credential_->mutex);
                            auto e = self.credential_->backend->UploadChunk(
                                self.session_, self.sent_, self.size_, self.pending_, true, metadata);
                            if (e == Error::Ok && metadata.name != self.key_)
                                e = Error::OutcomeUnknown;
                            out.error = static_cast<u32>(e);
                            if (e == Error::Ok)
                                PutMetadata(metadata, args.Out(0), out);
                            self.ReleaseSlot();
                            return 0;
                        }>(1, mapped),

            MakeCommand<WriteStream, NoData, NoData, 0, 0,
                        [](WriteStream &self, const NoData &, NoData &, Arguments<0, 0> &) -> Result {
                            std::scoped_lock lock(self.mutex_);
                            self.closed_ = true;
                            self.pending_.clear();
                            std::scoped_lock network(self.credential_->mutex);
                            self.credential_->backend->DiscardUpload(self.session_);
                            self.ReleaseSlot();
                            return 0;
                        }>(2),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    void ReleaseSlot() {
        if (reserved_) {
            reserved_ = false;
            --active_writes;
        }
    }

    std::string bucket_, key_, session_, pending_;
    u64 size_, received_ = 0, sent_ = 0;
    std::shared_ptr<RuntimeCredential> credential_;
    std::mutex mutex_;
    bool closed_ = false, reserved_ = true;
};

class Bucket final : public ServiceObject {
  public:
    Bucket(std::string name, std::string signer, std::shared_ptr<RuntimeCredential> credential)
        : name_(std::move(name)), signer_(std::move(signer)), credential_(std::move(credential)) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Bucket, NoData, wire::Reply, 1, 1,
                        [](Bucket &self, const NoData &, wire::Reply &out, Arguments<1, 1> &args) -> Result {
                            auto key = Snapshot(args.In(0), MaxKey);
                            gcs::ObjectMetadata metadata;
                            std::scoped_lock lock(self.credential_->mutex);
                            Error result = self.credential_->backend->Stat(self.name_, key, metadata);
                            out.error = static_cast<u32>(result);
                            if (result == Error::Ok)
                                PutMetadata(metadata, args.Out(0), out);
                            return 0;
                        }>(0, mapped),

            MakeCommand<Bucket, wire::ReadOptions, wire::Reply, 2, 1,
                        [](Bucket &self, const wire::ReadOptions &in, wire::Reply &out,
                           Arguments<2, 1> &args) -> Result {
                            auto key = Snapshot(args.In(0), MaxKey), rev = Snapshot(args.In(1), MaxRevision);
                            if (in.reserved || in.padding || (args.In(0).GetSize() > MaxKey) ||
                                (args.In(1).GetSize() > MaxRevision)) {
                                return MAKERESULT(491, static_cast<u32>(Error::InvalidArgument));
                            }
                            gcs::ObjectMetadata metadata;
                            std::scoped_lock lock(self.credential_->mutex);
                            auto e = self.credential_->backend->Stat(self.name_, key, metadata);
                            if (e == Error::Ok && !rev.empty() && rev != metadata.revision)
                                e = Error::PreconditionFailed;
                            if (e != Error::Ok)
                                return MAKERESULT(491, static_cast<u32>(e));
                            if (!PutMetadata(metadata, args.Out(0), out))
                                return MAKERESULT(491, static_cast<u32>(Error::BufferTooSmall));
                            u64 start = std::min(in.offset, metadata.size);
                            u64 end = in.length == UINT64_MAX
                                          ? metadata.size
                                          : start + std::min<u64>(in.length, metadata.size - start);
                            auto object = MakeObject<ReadStream>(self.name_, key, metadata.revision, start,
                                                                 end, self.credential_);
                            if (!object)
                                return MAKERESULT(491, static_cast<u32>(Error::ResourceExhausted));
                            args.ReturnObject(std::move(object));
                            return 0;
                        }>(1, mapped),

            MakeCommand<Bucket, wire::WriteOptions, wire::Reply, 3, 0,
                        [](Bucket &self, const wire::WriteOptions &in, wire::Reply &,
                           Arguments<3, 0> &args) -> Result {
                            auto key = Snapshot(args.In(0), MaxKey),
                                 type = Snapshot(args.In(1), MaxContentType),
                                 rev = Snapshot(args.In(2), MaxRevision);
                            if (in.reserved || (in.size > MaxObjectBytes) || (in.condition > 2) ||
                                !ValidKey(key.data(), key.size()) ||
                                (args.In(1).GetSize() > MaxContentType) ||
                                (args.In(2).GetSize() > MaxRevision) ||
                                (in.condition == 2 && (rev.empty() || !ValidUtf8(rev.data(), rev.size()))) ||
                                (in.condition != 2 && !rev.empty())) {
                                return MAKERESULT(491, static_cast<u32>(Error::InvalidArgument));
                            }
                            unsigned expected = 0;
                            if (!active_writes.compare_exchange_strong(expected, 1))
                                return MAKERESULT(491, static_cast<u32>(Error::ResourceExhausted));
                            std::string session;
                            {
                                std::scoped_lock lock(self.credential_->mutex);
                                auto e = self.credential_->backend->BeginUpload(
                                    self.name_, key, type, in.size, static_cast<WriteCondition>(in.condition),
                                    rev, session);
                                if (e != Error::Ok) {
                                    --active_writes;
                                    return MAKERESULT(491, static_cast<u32>(e));
                                }
                            }
                            auto object =
                                MakeObject<WriteStream>(self.name_, key, session, in.size, self.credential_);
                            if (!object) {
                                --active_writes;
                                return MAKERESULT(491, static_cast<u32>(Error::ResourceExhausted));
                            }
                            args.ReturnObject(std::move(object));
                            return 0;
                        }>(2, mapped),

            MakeCommand<Bucket, NoData, wire::Reply, 2, 0,
                        [](Bucket &self, const NoData &, wire::Reply &out, Arguments<2, 0> &args) -> Result {
                            auto key = Snapshot(args.In(0), MaxKey), rev = Snapshot(args.In(1), MaxRevision);
                            if ((args.In(0).GetSize() > MaxKey) || (args.In(1).GetSize() > MaxRevision)) {
                                out.error = static_cast<u32>(Error::InvalidArgument);
                                return 0;
                            }
                            std::scoped_lock lock(self.credential_->mutex);
                            out.error =
                                static_cast<u32>(self.credential_->backend->Delete(self.name_, key, rev));
                            return 0;
                        }>(3, mapped),

            MakeCommand<Bucket, wire::ListOptions, wire::Reply, 2, 1,
                        [](Bucket &self, const wire::ListOptions &in, wire::Reply &out,
                           Arguments<2, 1> &args) -> Result {
                            auto prefix = Snapshot(args.In(0), MaxKey),
                                 token = Snapshot(args.In(1), MaxContinuation);
                            if (in.reserved || (args.In(0).GetSize() > MaxKey) ||
                                (args.In(1).GetSize() > MaxContinuation)) {
                                out.error = static_cast<u32>(Error::InvalidArgument);
                                return 0;
                            }
                            std::vector<gcs::ObjectMetadata> objects;
                            std::string next;
                            std::scoped_lock lock(self.credential_->mutex);
                            auto e = self.credential_->backend->List(self.name_, prefix, token, in.limit,
                                                                     objects, next);
                            out.error = static_cast<u32>(e);
                            if (e != Error::Ok)
                                return 0;
                            size_t needed = 4 + next.size();
                            for (const auto &m : objects)
                                needed += 20 + m.name.size() + m.content_type.size() + m.revision.size();
                            if ((needed > args.Out(0).GetSize())) {
                                out.error = static_cast<u32>(Error::BufferTooSmall);
                                out.bytes_written = needed;
                                return 0;
                            }
                            auto *p = static_cast<unsigned char *>(args.Out(0).GetPointer());
                            u32 n = next.size();
                            std::memcpy(p, &n, 4);
                            p += 4;
                            std::memcpy(p, next.data(), next.size());
                            p += next.size();
                            for (const auto &m : objects) {
                                u32 sizes[]{static_cast<u32>(m.name.size()),
                                            static_cast<u32>(m.content_type.size()),
                                            static_cast<u32>(m.revision.size())};
                                std::memcpy(p, &m.size, 8);
                                std::memcpy(p + 8, sizes, 12);
                                p += 20;
                                for (const auto *v : {&m.name, &m.content_type, &m.revision}) {
                                    std::memcpy(p, v->data(), v->size());
                                    p += v->size();
                                }
                            }
                            out.bytes_written = needed;
                            out.count = objects.size();
                            return 0;
                        }>(4, mapped),

            MakeCommand<Bucket, wire::PresignOptions, wire::Reply, 1, 2,
                        [](Bucket &self, const wire::PresignOptions &in, wire::Reply &out,
                           Arguments<1, 2> &args) -> Result {
                            const auto key = Snapshot(args.In(0), MaxKey);
                            const bool upload = in.flags & wire::PresignUpload;
                            const bool overwrite = in.flags & wire::AllowOverwrite;
                            if ((in.flags & ~(wire::PresignUpload | wire::AllowOverwrite)) ||
                                (overwrite && !upload) || !in.expires_in ||
                                (in.expires_in > MaxPresignSeconds) || !ValidKey(key.data(), key.size())) {
                                out.error = static_cast<u32>(Error::InvalidArgument);
                                return 0;
                            }
                            gcs::SignedRequest result;
                            {
                                std::scoped_lock lock(self.credential_->mutex);
                                out.error = static_cast<u32>(self.credential_->backend->Presign(
                                    self.name_, key, self.signer_, in.expires_in, upload, overwrite, result));
                            }
                            if (out.error)
                                return 0;
                            if ((result.url.size() > MaxSignedUrl) ||
                                (result.required_header.size() > MaxSignedHeader)) {
                                out.error = static_cast<u32>(Error::Internal);
                                return 0;
                            }
                            out.bytes_written = result.url.size();
                            out.count = result.required_header.size();
                            if ((out.bytes_written > args.Out(0).GetSize()) ||
                                (out.count > args.Out(1).GetSize())) {
                                out.error = static_cast<u32>(Error::BufferTooSmall);
                                return 0;
                            }
                            std::memcpy(args.Out(0).GetPointer(), result.url.data(), result.url.size());
                            if (out.count)
                                std::memcpy(args.Out(1).GetPointer(), result.required_header.data(),
                                            result.required_header.size());
                            return 0;
                        }>(5, mapped),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    std::string name_, signer_;
    std::shared_ptr<RuntimeCredential> credential_;
};

class Root final : public ServiceObject {
  public:
    explicit Root(Runtime *runtime) : runtime_(runtime) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Root, NoData, wire::Protocol, 0, 0,
                        [](Root &, const NoData &, wire::Protocol &out, Arguments<0, 0> &) -> Result {
                            out = {ProtocolMajor, ProtocolMinor, MaxBlock, MaxKey};
                            return 0;
                        }>(0),

            MakeCommand<Root, NoData, wire::Reply, 1, 0,
                        [](Root &self, const NoData &, wire::Reply &, Arguments<1, 0> &args) -> Result {
                            auto name = Snapshot(args.In(0), MaxLogicalName);
                            if (!ValidLogicalName(name.data(), name.size())) {
                                return MAKERESULT(491, static_cast<u32>(Error::InvalidArgument));
                            }
                            std::scoped_lock registry(self.runtime_->registry_mutex);
                            for (const auto &entry : self.runtime_->config.buckets)
                                if (entry.name == name) {
                                    auto object =
                                        MakeObject<Bucket>(entry.provider_bucket, entry.signing_service_account,
                                                           self.runtime_->credentials[entry.backend]);
                                    if (!object)
                                        return MAKERESULT(491, static_cast<u32>(Error::ResourceExhausted));
                                    args.ReturnObject(std::move(object));
                                    return 0;
                                }
                            return MAKERESULT(491, static_cast<u32>(Error::NotFound));
                        }>(1, mapped),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    Runtime *runtime_;
};
} // namespace

ObjectRef OpenRoot(Runtime *runtime) {
    return MakeObject<Root>(runtime);
}
} // namespace bucket
