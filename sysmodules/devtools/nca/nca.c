#include "nca.h"

#include <stdbool.h>
#include <string.h>
#include <switch/crypto/sha256.h>

enum {
    SectorSize = 0x200,
    BodyOffset = 0xc00,
    FsHeaderOffset = 0x400,
    HashSize = 32,
    MinBlockSize = 0x1000,
    MaxHashTableSize = 0x8000,
};

typedef struct {
    const char *name;
    FILE *stream;
    const uint8_t *bytes;
    uint64_t size;
} Entry;

static void put_le(uint8_t *dst, uint64_t value, size_t size)
{
    for (size_t i = 0; i < size; ++i)
        dst[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t get_le(const uint8_t *src, size_t size)
{
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i)
        value |= (uint64_t)src[i] << (8 * i);
    return value;
}

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static size_t chunk_size(uint64_t remaining, size_t capacity)
{
    return remaining < capacity ? (size_t)remaining : capacity;
}

static bool read_at(FILE *file, uint64_t offset, void *dst, size_t size)
{
    return fseek(file, (long)offset, SEEK_SET) == 0 && fread(dst, 1, size, file) == size;
}

static bool file_size(FILE *file, uint64_t *size)
{
    if (fseek(file, 0, SEEK_END) != 0)
        return false;
    long end = ftell(file);
    if (end < 0)
        return false;
    *size = (uint64_t)end;
    return true;
}

static bool write_bytes(FILE *file, const void *bytes, size_t size)
{
    return fwrite(bytes, 1, size, file) == size;
}

static bool write_zeros(FILE *file, uint64_t size)
{
    static const uint8_t zero[SectorSize];
    while (size != 0) {
        size_t count = chunk_size(size, sizeof(zero));
        if (!write_bytes(file, zero, count))
            return false;
        size -= count;
    }
    return true;
}

static bool hash_file(FILE *file, uint64_t offset, uint64_t size, uint8_t hash[HashSize])
{
    uint8_t block[MinBlockSize];
    Sha256Context context;
    sha256ContextCreate(&context);
    if (fseek(file, (long)offset, SEEK_SET) != 0)
        return false;
    while (size != 0) {
        size_t count = chunk_size(size, sizeof(block));
        if (fread(block, 1, count, file) != count)
            return false;
        sha256ContextUpdate(&context, block, count);
        size -= count;
    }
    sha256ContextGetHash(&context, hash);
    return true;
}

static bool write_entry(FILE *output, const Entry *entry)
{
    if (entry->bytes)
        return write_bytes(output, entry->bytes, (size_t)entry->size);

    uint8_t block[MinBlockSize];
    if (fseek(entry->stream, 0, SEEK_SET) != 0)
        return false;
    for (uint64_t remaining = entry->size; remaining != 0;) {
        size_t count = chunk_size(remaining, sizeof(block));
        if (fread(block, 1, count, entry->stream) != count ||
            !write_bytes(output, block, count))
            return false;
        remaining -= count;
    }
    return true;
}

static size_t make_pfs_header(uint8_t header[0x80], const Entry *entries, size_t count)
{
    size_t names_start = 0x10 + count * 0x18;
    size_t name_offset = 0;
    uint64_t data_offset = 0;
    memcpy(header, "PFS0", 4);
    put_le(header + 4, count, 4);

    for (size_t i = 0; i < count; ++i) {
        uint8_t *record = header + 0x10 + i * 0x18;
        size_t name_size = strlen(entries[i].name) + 1;
        put_le(record, data_offset, 8);
        put_le(record + 8, entries[i].size, 8);
        put_le(record + 0x10, name_offset, 4);
        memcpy(header + names_start + name_offset, entries[i].name, name_size);
        data_offset += entries[i].size;
        name_offset += name_size;
    }
    size_t header_size = (size_t)align_up(names_start + name_offset, 0x20);
    put_le(header + 8, header_size - names_start, 4);
    return header_size;
}

static bool write_nca(FILE *output, uint8_t type, uint64_t id, const Entry *entries,
                      size_t count, uint64_t *archive_size)
{
    uint8_t pfs[0x80] = {0};
    size_t pfs_header_size = make_pfs_header(pfs, entries, count);
    uint64_t data_size = pfs_header_size;
    for (size_t i = 0; i < count; ++i)
        data_size += entries[i].size;

    uint64_t block_size = MinBlockSize;
    uint64_t table_size = align_up(data_size, block_size) / block_size * HashSize;
    while (table_size > block_size || table_size > MaxHashTableSize) {
        block_size *= 2;
        table_size = align_up(data_size, block_size) / block_size * HashSize;
    }

    uint64_t data_offset = BodyOffset + align_up(table_size, SectorSize);
    *archive_size = align_up(data_offset + data_size, SectorSize);
    if (fseek(output, 0, SEEK_SET) != 0 || !write_zeros(output, data_offset) ||
        !write_bytes(output, pfs, pfs_header_size))
        return false;
    for (size_t i = 0; i < count; ++i) {
        if (!write_entry(output, &entries[i]))
            return false;
    }
    if (!write_zeros(output, *archive_size - data_offset - data_size))
        return false;

    for (uint64_t i = 0; i < table_size / HashSize; ++i) {
        uint8_t hash[HashSize];
        uint64_t offset = i * block_size;
        size_t count_bytes = chunk_size(data_size - offset, (size_t)block_size);
        if (!hash_file(output, data_offset + offset, count_bytes, hash) ||
            fseek(output, BodyOffset + (long)(i * HashSize), SEEK_SET) != 0 ||
            !write_bytes(output, hash, sizeof(hash)))
            return false;
    }

    uint8_t header[BodyOffset] = {0};
    uint8_t *fs = header + FsHeaderOffset;
    put_le(fs, 2, 2);                /* FS header version */
    fs[2] = 1;                       /* PFS0 */
    fs[3] = 2;                       /* Hierarchical SHA-256 */
    fs[4] = 1;                       /* Plaintext */
    if (!hash_file(output, BodyOffset, table_size, fs + 8))
        return false;
    put_le(fs + 0x28, block_size, 4);
    put_le(fs + 0x2c, 2, 4);        /* Hash table and data */
    put_le(fs + 0x38, table_size, 8);
    put_le(fs + 0x40, data_offset - BodyOffset, 8);
    put_le(fs + 0x48, data_size, 8);

    memcpy(header + 0x200, "NCA3", 4);
    header[0x205] = type;
    put_le(header + 0x208, *archive_size, 8);
    put_le(header + 0x210, id, 8);
    put_le(header + 0x21c, 0x000c0000, 4);
    put_le(header + 0x240, BodyOffset / SectorSize, 4);
    put_le(header + 0x244, *archive_size / SectorSize, 4);
    sha256CalculateHash(header + 0x280, fs, SectorSize);

    return fseek(output, 0, SEEK_SET) == 0 && write_bytes(output, header, sizeof(header)) &&
           fflush(output) == 0;
}

DevtoolsNcaResult devtools_package_nca(FILE *nso, FILE *npdm, uint32_t version,
                                     FILE *program, FILE *meta)
{
    uint64_t nso_size, npdm_size;
    if (!file_size(nso, &nso_size) || !file_size(npdm, &npdm_size))
        return DEVTOOLS_NCA_IO_ERROR;

    uint8_t signature[4];
    uint8_t descriptor[0x80];
    if (nso_size < 0x100 || npdm_size < sizeof(descriptor) ||
        nso_size > UINT32_MAX || npdm_size > UINT32_MAX)
        return DEVTOOLS_NCA_INVALID_INPUT;
    if (!read_at(nso, 0, signature, sizeof(signature)) ||
        !read_at(npdm, 0, descriptor, sizeof(descriptor)))
        return DEVTOOLS_NCA_IO_ERROR;
    uint64_t aci_offset = get_le(descriptor + 0x70, 4);
    uint64_t aci_size = get_le(descriptor + 0x74, 4);
    uint8_t aci[0x18];
    if (memcmp(signature, "NSO0", 4) != 0 || memcmp(descriptor, "META", 4) != 0 ||
        aci_offset < sizeof(descriptor) || aci_offset > npdm_size ||
        aci_size < sizeof(aci) || aci_size > npdm_size - aci_offset)
        return DEVTOOLS_NCA_INVALID_INPUT;
    if (!read_at(npdm, aci_offset, aci, sizeof(aci)))
        return DEVTOOLS_NCA_IO_ERROR;
    uint64_t id = get_le(aci + 0x10, 8);
    if (memcmp(aci, "ACI0", 4) != 0 || id == 0)
        return DEVTOOLS_NCA_INVALID_INPUT;

    const Entry code[] = {{"main", nso, NULL, nso_size}, {"main.npdm", npdm, NULL, npdm_size}};
    uint64_t program_size;
    if (!write_nca(program, 0, id, code, 2, &program_size))
        return DEVTOOLS_NCA_IO_ERROR;

    uint8_t cnmt[0x78] = {0};
    put_le(cnmt, id, 8);
    put_le(cnmt + 8, version, 4);
    cnmt[0xc] = 1;                  /* SystemProgram */
    put_le(cnmt + 0x10, 1, 2);     /* One content record */
    if (!hash_file(program, 0, program_size, cnmt + 0x20))
        return DEVTOOLS_NCA_IO_ERROR;
    memcpy(cnmt + 0x40, cnmt + 0x20, 16);
    put_le(cnmt + 0x50, program_size, 5);
    cnmt[0x56] = 1;                 /* Program */
    sha256CalculateHash(cnmt + 0x58, cnmt, 0x58);

    char name[sizeof("SystemProgram_0000000000000000.cnmt")];
    snprintf(name, sizeof(name), "SystemProgram_%016llx.cnmt", (unsigned long long)id);
    const Entry metadata = {name, NULL, cnmt, sizeof(cnmt)};
    uint64_t meta_size;
    return write_nca(meta, 1, id, &metadata, 1, &meta_size)
               ? DEVTOOLS_NCA_OK : DEVTOOLS_NCA_IO_ERROR;
}
