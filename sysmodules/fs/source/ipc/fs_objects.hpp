#pragma once
#include "fs_commands.hpp"

namespace kumo::horizon::hzfs::ipc {
Result ReturnFile(ConcurrentReply &reply, std::shared_ptr<fs::fsa::IFileSystem> owner,
                  std::unique_ptr<fs::fsa::IFile> file);
Result ReturnFileSystem(ConcurrentReply &reply, std::shared_ptr<fs::fsa::IFileSystem> fs);
}
