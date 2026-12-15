#include "modules.hpp"

#include <algorithm>
#include <cstring>
#include <elf.h>
#include <string_view>

namespace creport {
namespace {

bool Query(Handle debug, u64 address, MemoryInfo &memory) {
    u32 page = 0;
    return R_SUCCEEDED(svcQueryDebugProcessMemory(&memory, &page, debug, address)) &&
           memory.size != 0 && memory.addr <= address && address - memory.addr < memory.size;
}

bool Contains(const MemoryInfo &memory, u64 address, size_t size) {
    return address >= memory.addr && address - memory.addr <= memory.size &&
           size <= memory.size - (address - memory.addr);
}

bool Read(Handle debug, const MemoryInfo &memory, u64 address, void *out, size_t size) {
    return Contains(memory, address, size) &&
           R_SUCCEEDED(svcReadDebugProcessMemory(out, debug, address, size));
}

bool Displayable(std::string_view value) {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch >= 0x20 && ch < 0x7f && ch != '"' && ch != '\\';
    });
}

void ReadBuildId(Handle debug, const MemoryInfo &ro, char (&id)[65]) {
    alignas(4) u8 bytes[8192];
    const size_t size = std::min<u64>(sizeof(bytes), ro.size);
    constexpr size_t HeaderSize = sizeof(Elf64_Nhdr) + 4;
    if (size <= HeaderSize || !Read(debug, ro, ro.addr + (ro.size - size), bytes, size)) return;

    for (size_t offset = (size - HeaderSize) & ~size_t{3};; offset -= 4) {
        Elf64_Nhdr note;
        std::memcpy(&note, bytes + offset, sizeof(note));
        if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
            note.n_descsz > 0 && note.n_descsz <= (sizeof(id) - 1) / 2 &&
            note.n_descsz <= size - offset - HeaderSize &&
            std::memcmp(bytes + offset + sizeof(note), "GNU", 4) == 0) {
            constexpr char Hex[] = "0123456789abcdef";
            const u8 *value = bytes + offset + HeaderSize;
            for (size_t i = 0; i < note.n_descsz; ++i) {
                id[2 * i] = Hex[value[i] >> 4];
                id[2 * i + 1] = Hex[value[i] & 0xf];
            }
            return;
        }
        if (offset == 0) return;
    }
}

void ReadModuleName(Handle debug, const MemoryInfo &ro, char (&name)[MaxModuleName + 1]) {
    struct PathHeader { u32 reserved; u32 length; } header{};
    if (!Read(debug, ro, ro.addr, &header, sizeof(header)) || header.reserved != 0 ||
        header.length == 0 || header.length > 512) return;

    char path[512];
    if (!Read(debug, ro, ro.addr + sizeof(header), path, header.length)) return;
    std::string_view basename(path, header.length);
    if (basename.back() == '\0') basename.remove_suffix(1);
    if (const auto slash = basename.find_last_of("/\\"); slash != basename.npos)
        basename.remove_prefix(slash + 1);
    if (basename.size() <= MaxModuleName && Displayable(basename)) basename.copy(name, basename.size());
}

struct DynamicSymbols {
    u64 hash = 0;
    u64 symbols = 0;
    u64 strings = 0;
    u64 strings_size = 0;
    u64 symbol_size = 0;
};

bool ReadDynamic(Handle debug, const MemoryInfo &ro, u64 address,
                 DynamicSymbols &tables) {
    MemoryInfo dynamic{};
    if (!Query(debug, address, dynamic) || (dynamic.perm & Perm_R) == 0 ||
        (dynamic.addr != ro.addr && dynamic.addr != ro.addr + ro.size)) return false;

    // Inspect only the readable mapping containing the MOD0 dynamic table.
    for (unsigned i = 0; i < 128 && Contains(dynamic, address, sizeof(Elf64_Dyn)); ++i) {
        Elf64_Dyn entry{};
        if (!Read(debug, dynamic, address, &entry, sizeof(entry))) return false;
        const u64 value = entry.d_un.d_val;
        switch (entry.d_tag) {
            case DT_NULL: return true;
            case DT_HASH: tables.hash = value; break;
            case DT_SYMTAB: tables.symbols = value; break;
            case DT_STRTAB: tables.strings = value; break;
            case DT_STRSZ: tables.strings_size = value; break;
            case DT_SYMENT: tables.symbol_size = value; break;
        }
        if (address > UINT64_MAX - sizeof(entry)) return false;
        address += sizeof(entry);
    }
    return false;
}

void ResolveModule(Handle debug, const MemoryInfo &text, const MemoryInfo &ro,
                   u64 dynamic, const Module &module, std::span<Address *> addresses) {
    if (std::none_of(addresses.begin(), addresses.end(), [&](const Address *a) {
            return a->module == &module;
        })) return;

    DynamicSymbols tables;
    if (!ReadDynamic(debug, ro, dynamic, tables) ||
        tables.symbol_size != sizeof(Elf64_Sym) || tables.strings_size == 0 ||
        tables.hash > UINT64_MAX - text.addr || tables.symbols > UINT64_MAX - text.addr ||
        tables.strings > UINT64_MAX - text.addr) return;

    const u64 strings = text.addr + tables.strings;
    const u64 symbols = text.addr + tables.symbols;
    u32 hash_header[2];
    if (!Read(debug, ro, text.addr + tables.hash, hash_header, sizeof(hash_header)) ||
        !Contains(ro, strings, tables.strings_size) ||
        !Contains(ro, symbols, static_cast<u64>(hash_header[1]) * sizeof(Elf64_Sym))) return;

    // Read each bounded symbol table once, even when many threads share a PC.
    const u32 count = std::min(hash_header[1], 4096u);
    Elf64_Sym batch[32];
    for (u32 first = 0; first < count;) {
        const u32 entries = std::min<u32>(count - first, sizeof(batch) / sizeof(batch[0]));
        if (!Read(debug, ro, symbols + first * sizeof(Elf64_Sym), batch, entries * sizeof(Elf64_Sym)))
            return;
        first += entries;
        for (u32 i = 0; i < entries; ++i) {
            const auto &symbol = batch[i];
            if (ELF64_ST_TYPE(symbol.st_info) != STT_FUNC ||
                symbol.st_shndx == SHN_UNDEF || symbol.st_shndx >= SHN_LORESERVE ||
                symbol.st_size == 0 || symbol.st_value >= text.size ||
                symbol.st_size > text.size - symbol.st_value || symbol.st_name >= tables.strings_size)
                continue;

            const u64 start = text.addr + symbol.st_value;
            char name[MaxSymbolName + 1];
            bool read_name = false;
            for (Address *a : addresses) {
                if (a->module != &module || a->pc < start || a->pc - start >= symbol.st_size ||
                    (a->symbol[0] && a->symbol_offset <= a->pc - start)) continue;
                if (!read_name) {
                    const size_t size = std::min<u64>(sizeof(name), tables.strings_size - symbol.st_name);
                    if (!Read(debug, ro, strings + symbol.st_name, name, size)) break;
                    const auto *end = static_cast<const char *>(std::memchr(name, '\0', size));
                    if (!end || !Displayable({name, static_cast<size_t>(end - name)})) break;
                    read_name = true;
                }
                std::strcpy(a->symbol, name);
                a->symbol_offset = a->pc - start;
            }
        }
    }
}

void ReadModule(Handle debug, Module &module, std::span<Address *> addresses) {
    MemoryInfo text{}, ro{};
    if (module.size > UINT64_MAX - module.base || !Query(debug, module.base, text) ||
        !Query(debug, module.base + module.size, ro) || ro.addr != module.base + module.size ||
        ro.perm != Perm_R || ro.type != text.type) return;

    u32 mod_offset = 0;
    if (!Read(debug, text, text.addr + sizeof(u32), &mod_offset, sizeof(mod_offset)) ||
        mod_offset > UINT64_MAX - text.addr) return;
    struct ModuleHeader { char magic[4]; s32 dynamic_offset; } header{};
    const u64 mod = text.addr + mod_offset;
    if (!Read(debug, text, mod, &header, sizeof(header)) ||
        std::memcmp(header.magic, "MOD0", sizeof(header.magic)) != 0) return;

    ReadModuleName(debug, ro, module.name);
    ReadBuildId(debug, ro, module.build_id);
    const s64 offset = static_cast<s64>(mod_offset) + header.dynamic_offset;
    if (offset >= 0 && static_cast<u64>(offset) <= UINT64_MAX - text.addr)
        ResolveModule(debug, text, ro, text.addr + offset, module, addresses);
}

} // namespace

const Module *Modules::Add(const MemoryInfo &memory) {
    for (const auto &module : Get())
        if (module.base == memory.addr) return &module;

    if (count_ == MaxModules) {
        incomplete_ = true;
        return nullptr;
    }
    auto &module = modules_[count_++];
    module.base = memory.addr;
    module.size = memory.size;
    return &module;
}

const Module *Modules::Find(Handle debug, u64 pc) {
    for (const auto &module : Get())
        if (pc >= module.base && pc - module.base < module.size) return &module;

    MemoryInfo memory{};
    if (!Query(debug, pc, memory) || (memory.perm & Perm_X) == 0) return nullptr;
    return Add(memory);
}

void Modules::Capture(Handle debug, bool is_64_bit, std::span<Address *> addresses) {
    // Mesosphere describes the region beyond the address space as reserved,
    // with an inclusive last byte of UINT64_MAX.
    u64 cursor = 0;
    for (unsigned i = 0; i < 1024; ++i) {
        MemoryInfo memory{};
        if (!Query(debug, cursor, memory)) {
            incomplete_ = true;
            break;
        }
        if ((memory.perm & Perm_X) != 0 && !Add(memory)) break;
        if (memory.size > UINT64_MAX - memory.addr) break;
        cursor = memory.addr + memory.size;
        if (i == 1023) incomplete_ = true;
    }

    // AArch32 may have the same header magic but uses a different ELF layout.
    if (!is_64_bit) return;
    for (size_t i = 0; i < count_; ++i) ReadModule(debug, modules_[i], addresses);
}

} // namespace creport
