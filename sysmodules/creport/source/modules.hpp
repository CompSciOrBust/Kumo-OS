#pragma once

#include <span>
#include <switch.h>

namespace creport {

constexpr size_t MaxModules = 48;
constexpr size_t MaxModuleName = 63;
constexpr size_t MaxSymbolName = 95;

struct Module {
    u64 base;
    u64 size;
    char name[MaxModuleName + 1];
    char build_id[65];
};

struct Address {
    u64 pc;
    const Module *module;
    u64 symbol_offset;
    char symbol[MaxSymbolName + 1];
};

class Modules {
public:
    const Module *Find(Handle debug, u64 pc);
    void Capture(Handle debug, bool is_64_bit, std::span<Address *> addresses);
    std::span<const Module> Get() const { return {modules_, count_}; }
    bool IsIncomplete() const { return incomplete_; }

private:
    const Module *Add(const MemoryInfo &memory);
    Module modules_[MaxModules]{};
    size_t count_ = 0;
    bool incomplete_ = false;
};

} // namespace creport
