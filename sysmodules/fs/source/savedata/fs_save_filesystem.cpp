#include "fs_save_filesystem.hpp"
#include <vector>

namespace kumo::horizon::hzfs::savedata {
namespace {
using namespace kumo::horizon::fs;
using namespace kumo::horizon::fs::fsa;

Result Join(Path &out, const Path &dir, const char *name) {
    char text[0x301];
    const int size = std::snprintf(text, sizeof(text), "%s/%s", dir.GetString(), name);
    KUMO_UNLESS(size >= 0 && static_cast<size_t>(size) < sizeof(text), ResultTooLongPath());
    return out.InitializeWithNormalization(text);
}

Result CopyFile(IFileSystem &fs, const Path &target, const Path &source, s64 extent, std::span<std::byte> buffer) {
    std::unique_ptr<IFile> src, dst;
    KUMO_TRY(fs.OpenFile(&src, source, OpenMode_Read));
    KUMO_TRY(fs.CreateFile(target, extent, extent > UINT32_MAX ? FsCreateOption_BigFile : 0));
    KUMO_TRY(fs.OpenFile(&dst, target, OpenMode_Write));
    for (s64 offset = 0; offset < extent;) {
        const size_t size = std::min<u64>(extent - offset, buffer.size());
        size_t read;
        KUMO_TRY(src->Read(&read, offset, buffer.data(), size, ReadOption::None));
        KUMO_UNLESS(read == size, ResultUnexpected());
        KUMO_TRY(dst->Write(offset, buffer.data(), size, WriteOption::None));
        offset += size;
    }
    return dst->Flush();
}

Result WalkTree(IFileSystem &fs, const Path &root, const auto &visit) {
    struct Frame {
        Path path;
        std::unique_ptr<IDirectory> dir;
    };
    try {
        std::vector<Frame> stack;
        auto descend = [&](const Path &path) -> Result {
            Frame frame{path, {}};
            KUMO_TRY(fs.OpenDirectory(&frame.dir, path, OpenDirectoryMode_All));
            stack.push_back(std::move(frame));
            return 0;
        };
        KUMO_TRY(descend(root));
        while (!stack.empty()) {
            const auto &current = stack.back();
            DirectoryEntry entry;
            s64 count;
            KUMO_TRY(current.dir->Read(&count, &entry, 1));
            if (count == 0) {
                stack.pop_back();
                continue;
            }
            Path path;
            KUMO_TRY(Join(path, current.path, entry.name));
            KUMO_TRY(visit(path, entry));
            if (entry.type == DirectoryEntryType_Directory)
                KUMO_TRY(descend(path));
        }
        return 0;
    } catch (const std::bad_alloc &) {
        return ResultAllocationMemoryFailed();
    }
}

Result CopyTree(IFileSystem &fs, const Path &target, const Path &source, std::span<std::byte> buffer) {
    const size_t prefix = std::strlen(source.GetString()) + 1;
    return WalkTree(fs, source, [&](const Path &from, const DirectoryEntry &entry) -> Result {
        Path to;
        KUMO_TRY(Join(to, target, from.GetString() + prefix));
        if (entry.type == DirectoryEntryType_Directory)
            return fs.CreateDirectory(to);
        return CopyFile(fs, to, from, entry.file_size, buffer);
    });
}

Result MeasureTree(s64 &used, IFileSystem &fs, const Path &root) {
    used = 0;
    return WalkTree(fs, root, [&](const Path &, const DirectoryEntry &entry) -> Result {
        if (entry.type == DirectoryEntryType_File) {
            KUMO_UNLESS(entry.file_size >= 0 && entry.file_size <= INT64_MAX - used, ResultInvalidSize());
            used += entry.file_size;
        }
        return 0;
    });
}

Result RetryLocked(const auto &operation) {
    Result rc = operation();
    for (int attempt = 0; attempt < 10 && rc == ResultTargetLocked(); ++attempt) {
        svcSleepThread(100'000'000);
        rc = operation();
    }
    return rc;
}

struct Journal {
    std::shared_ptr<IFileSystem> root;
    std::unique_ptr<IFile> lock;
    kumo::Mutex mutex;
    size_t writers = 0;
    const s64 capacity;
    s64 used = 0;
    bool accounting_valid = true;
    Path working, committed, staging, backup;

    Journal(std::shared_ptr<IFileSystem> fs, s64 size) : root(std::move(fs)), capacity(size) {}

    Result CheckGrowth(s64 growth) const {
        KUMO_UNLESS(accounting_valid, ResultUnexpected());
        KUMO_UNLESS(growth <= std::max<s64>(0, capacity - used), ResultNotEnoughFreeSpace());
        return 0;
    }

    void UpdateUsed(s64 before, s64 after) {
        if (before < 0 || after < 0 || before > used || after > INT64_MAX - (used - before)) {
            accounting_valid = false;
            return;
        }
        used = used - before + after;
    }

    Result Copy(const Path &target, const Path &source) {
        constexpr size_t BufferSize = 32 * 1024;
        auto buffer = std::unique_ptr<std::byte[]>(new (std::nothrow) std::byte[BufferSize]);
        KUMO_UNLESS(buffer, ResultAllocationMemoryFailed());
        const Result rc = root->DeleteDirectoryRecursively(target);
        if (rc != ResultPathNotFound())
            KUMO_TRY(rc);
        KUMO_TRY(root->CreateDirectory(target));
        KUMO_TRY(CopyTree(*root, target, source, {buffer.get(), BufferSize}));
        return root->Flush();
    }

    Result Initialize(bool read_only) {
        Path lock_path;
        KUMO_TRY(lock_path.InitializeWithNormalization("/.lock"));
        KUMO_TRY(working.InitializeWithNormalization("/1"));
        KUMO_TRY(committed.InitializeWithNormalization("/0"));
        KUMO_TRY(staging.InitializeWithNormalization("/_"));
        KUMO_TRY(backup.InitializeWithNormalization("/old"));

        Result rc = root->OpenFile(&lock, lock_path, OpenMode_ReadWrite);
        if (rc == ResultPathNotFound()) {
            KUMO_TRY(root->CreateFile(lock_path, 0, 0));
            rc = root->OpenFile(&lock, lock_path, OpenMode_ReadWrite);
        }
        KUMO_TRY(rc);
        KUMO_TRY(RestoreBackup());
        DirectoryEntryType type;
        const Result committed_result = root->GetEntryType(&type, committed);
        if (committed_result == ResultPathNotFound())
            KUMO_TRY(root->CreateDirectory(committed));
        else
            KUMO_TRY(committed_result);

        KUMO_TRY(MeasureTree(used, *root, committed));
        return read_only ? 0 : Copy(working, committed);
    }

    Result RestoreBackup() {
        DirectoryEntryType type;
        const Result committed_result = root->GetEntryType(&type, committed);
        if (committed_result != ResultPathNotFound())
            return committed_result;

        const Result backup_result = root->GetEntryType(&type, backup);
        if (backup_result == ResultPathNotFound())
            return 0;
        KUMO_TRY(backup_result);
        KUMO_TRY(RetryLocked([&] { return root->RenameDirectory(backup, committed); }));
        return root->Flush();
    }

    Result Commit() {
        KUMO_UNLESS(writers == 0, ResultWriteModeFileNotClosed());
        KUMO_TRY(RestoreBackup());
        KUMO_TRY(RetryLocked([&] { return Copy(staging, working); }));

        const Result remove = root->DeleteDirectoryRecursively(backup);
        if (remove != ResultPathNotFound())
            KUMO_TRY(remove);
        KUMO_TRY(RetryLocked([&] { return root->RenameDirectory(committed, backup); }));
        KUMO_TRY(RetryLocked([&] { return root->RenameDirectory(staging, committed); }));
        KUMO_TRY(root->Flush());
        /* A leftover backup is harmless and will be cleared before the next commit. */
        (void)root->DeleteDirectoryRecursively(backup);
        return 0;
    }
};

class JournalFile final : public IFile {
    std::shared_ptr<Journal> journal_;
    std::unique_ptr<IFile> file_;
    OpenMode mode_;

  public:
    JournalFile(std::shared_ptr<Journal> journal, std::unique_ptr<IFile> file, OpenMode mode)
        : journal_(std::move(journal)), file_(std::move(file)), mode_(mode) {
        if (mode_ & OpenMode_Write)
            ++journal_->writers;
    }
    ~JournalFile() override {
        std::scoped_lock lock(journal_->mutex);
        file_.reset();
        if (mode_ & OpenMode_Write)
            --journal_->writers;
    }

  private:
    Result DoRead(size_t *out, s64 offset, void *buf, size_t size, const ReadOption &option) override {
        return file_->Read(out, offset, buf, size, option);
    }
    Result DoWrite(s64 offset, const void *buf, size_t size, const WriteOption &option) override {
        const auto end = static_cast<u64>(offset) + size;
        KUMO_UNLESS(end <= INT64_MAX, ResultInvalidSize());
        return ChangeSize(end, mode_ & OpenMode_AllowAppend, [&] { return file_->Write(offset, buf, size, option); });
    }

    Result DoFlush() override {
        std::scoped_lock lock(journal_->mutex);
        return file_->Flush();
    }

    Result DoSetSize(s64 size) override {
        return ChangeSize(size, true, [&] { return file_->SetSize(size); });
    }

    Result ChangeSize(s64 target, bool can_grow, const auto &operation) {
        KUMO_UNLESS(mode_ & OpenMode_Write, ResultWriteNotPermitted());
        std::scoped_lock lock(journal_->mutex);
        s64 before;
        KUMO_TRY(file_->GetSize(&before));
        if (target > before) {
            KUMO_UNLESS(can_grow, ResultFileExtensionWithoutOpenModeAllowAppend());
            KUMO_TRY(journal_->CheckGrowth(target - before));
        }
        const Result result = operation();
        s64 after;
        const Result measured = file_->GetSize(&after);
        if (R_FAILED(measured))
            journal_->accounting_valid = false;
        else
            journal_->UpdateUsed(before, after);
        return R_FAILED(result) ? result : measured;
    }
    Result DoGetSize(s64 *out) override { return file_->GetSize(out); }
    Result DoOperateRange(void *out, size_t n, OperationId id, s64 offset, s64 size, const void *in,
                          size_t m) override {
        return file_->OperateRange(out, n, id, offset, size, in, m);
    }
};

class JournalFileSystem final : public SubDirectoryFileSystem {
    std::shared_ptr<Journal> journal_;
    const bool read_only_;

  public:
    JournalFileSystem(std::shared_ptr<Journal> journal, bool read_only)
        : SubDirectoryFileSystem(journal->root), journal_(std::move(journal)), read_only_(read_only) {}
    Result Initialize() { return SubDirectoryFileSystem::Initialize(read_only_ ? journal_->committed : journal_->working); }

  private:
    static constexpr Result ReadOnly = kumo::fs::Error(6369);

    Result DoCreateFile(const Path &path, s64 size, int flags) override {
        std::scoped_lock lock(journal_->mutex);
        KUMO_UNLESS(!read_only_, ReadOnly);
        Path resolved;
        KUMO_TRY(Resolve(resolved, path));
        DirectoryEntryType type;
        const Result existing = base_->GetEntryType(&type, resolved);
        KUMO_UNLESS(R_FAILED(existing), ResultPathAlreadyExists());
        if (existing != ResultPathNotFound())
            return existing;
        KUMO_TRY(journal_->CheckGrowth(size));
        const Result result = base_->CreateFile(resolved, size, flags);
        if (R_SUCCEEDED(result)) {
            journal_->UpdateUsed(0, size);
        } else if (base_->GetEntryType(&type, resolved) != ResultPathNotFound()) {
            /* A failed create may leave a partial file if the backend is unable to clean up. */
            journal_->accounting_valid = false;
        }
        return result;
    }

    Result DoDeleteFile(const Path &path) override {
        std::scoped_lock lock(journal_->mutex);
        KUMO_UNLESS(!read_only_, ReadOnly);
        Path resolved;
        KUMO_TRY(Resolve(resolved, path));
        s64 size;
        {
            std::unique_ptr<IFile> file;
            KUMO_TRY(base_->OpenFile(&file, resolved, OpenMode_Read));
            KUMO_TRY(file->GetSize(&size));
        }
        const Result result = SubDirectoryFileSystem::DoDeleteFile(path);
        if (R_SUCCEEDED(result)) {
            journal_->UpdateUsed(size, 0);
        } else {
            /* A concatenation-file deletion may remove trailing parts before failing. */
            std::unique_ptr<IFile> file;
            const Result opened = base_->OpenFile(&file, resolved, OpenMode_Read);
            s64 remaining = 0;
            if (opened == ResultPathNotFound() || (R_SUCCEEDED(opened) && R_SUCCEEDED(file->GetSize(&remaining))))
                journal_->UpdateUsed(size, remaining);
            else
                journal_->accounting_valid = false;
        }
        return result;
    }

    Result DoCreateDirectory(const Path &path) override {
        std::scoped_lock lock(journal_->mutex);
        return read_only_ ? ReadOnly : SubDirectoryFileSystem::DoCreateDirectory(path);
    }

    Result DoDeleteDirectory(const Path &path) override {
        std::scoped_lock lock(journal_->mutex);
        return read_only_ ? ReadOnly : SubDirectoryFileSystem::DoDeleteDirectory(path);
    }

    Result DoDeleteDirectoryRecursively(const Path &path) override {
        std::scoped_lock lock(journal_->mutex);
        return RemoveTree(path, false);
    }

    Result DoCleanDirectoryRecursively(const Path &path) override {
        std::scoped_lock lock(journal_->mutex);
        return RemoveTree(path, true);
    }

    Result RemoveTree(const Path &path, bool clean) {
        KUMO_UNLESS(!read_only_, ReadOnly);
        Path resolved;
        KUMO_TRY(Resolve(resolved, path));
        s64 before;
        KUMO_TRY(MeasureTree(before, *base_, resolved));
        const Result result = clean ? SubDirectoryFileSystem::DoCleanDirectoryRecursively(path)
                                    : SubDirectoryFileSystem::DoDeleteDirectoryRecursively(path);
        s64 after = 0;
        if (R_FAILED(result) || clean) {
            const Result measured = MeasureTree(after, *base_, resolved);
            if (R_FAILED(measured) && measured != ResultPathNotFound()) {
                journal_->accounting_valid = false;
                return R_FAILED(result) ? result : measured;
            }
        }
        journal_->UpdateUsed(before, after);
        return result;
    }

    Result DoGetTotalSpaceSize(s64 *out, const Path &) override {
        *out = journal_->capacity;
        return 0;
    }

    Result DoGetFreeSpaceSize(s64 *out, const Path &path) override {
        std::scoped_lock lock(journal_->mutex);
        KUMO_UNLESS(journal_->accounting_valid, ResultUnexpected());
        s64 volume_free;
        KUMO_TRY(SubDirectoryFileSystem::DoGetFreeSpaceSize(&volume_free, path));
        *out = std::min(volume_free, std::max<s64>(0, journal_->capacity - journal_->used));
        return 0;
    }

    Result DoRenameFile(const Path &from, const Path &to) override {
        std::scoped_lock lock(journal_->mutex);
        return read_only_ ? ReadOnly : SubDirectoryFileSystem::DoRenameFile(from, to);
    }

    Result DoRenameDirectory(const Path &from, const Path &to) override {
        std::scoped_lock lock(journal_->mutex);
        return read_only_ ? ReadOnly : SubDirectoryFileSystem::DoRenameDirectory(from, to);
    }

    Result DoSetConcatenationFileAttribute(const Path &path) override {
        std::scoped_lock lock(journal_->mutex);
        return read_only_ ? ReadOnly : SubDirectoryFileSystem::DoSetConcatenationFileAttribute(path);
    }

    Result DoOpenFile(std::unique_ptr<IFile> *out, const Path &path, OpenMode mode) override {
        std::unique_lock lock(journal_->mutex);
        KUMO_UNLESS(!read_only_ || mode == OpenMode_Read, ResultInvalidOpenMode());
        Path resolved;
        KUMO_TRY(Resolve(resolved, path));
        std::unique_ptr<IFile> file;
        KUMO_TRY(base_->OpenFile(&file, resolved, mode));
        auto journal_file = std::unique_ptr<IFile>(new (std::nothrow) JournalFile(journal_, std::move(file), mode));
        KUMO_UNLESS(journal_file, ResultAllocationMemoryFailed());
        lock.unlock();
        *out = std::move(journal_file);
        return 0;
    }

    Result DoCommit() override {
        std::scoped_lock lock(journal_->mutex);
        return read_only_ ? 0 : journal_->Commit();
    }
};
}

Result MountJournal(std::shared_ptr<IFileSystem> *out, std::shared_ptr<IFileSystem> save_root, s64 capacity, bool read_only) {
    KUMO_UNLESS(capacity >= 0, ResultInvalidSize());
    auto journal = AllocateShared<Journal>(std::move(save_root), capacity);
    KUMO_UNLESS(journal, ResultAllocationMemoryFailed());
    KUMO_TRY(journal->Initialize(read_only));
    auto fs = AllocateShared<JournalFileSystem>(std::move(journal), read_only);
    KUMO_UNLESS(fs, ResultAllocationMemoryFailed());
    KUMO_TRY(fs->Initialize());
    *out = std::move(fs);
    return 0;
}
}
