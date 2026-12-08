#include "job.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* These libiberty paths are unused by the static, no-plugin probe. */
int pipe(int fds[2]) { (void)fds; errno = ENOSYS; return -1; }
int execv(const char *path, char *const argv[]) {
    (void)path;
    (void)argv;
    errno = ENOSYS;
    return -1;
}
int execvp(const char *path, char *const argv[]) { return execv(path, argv); }

mode_t umask(mode_t mask)
{
    static mode_t previous = 022;
    mode_t old = previous;
    previous = mask & 0777;
    return old;
}

long sysconf(int name)
{
    switch (name) {
        case _SC_OPEN_MAX: return 32;
        case _SC_CLK_TCK: return 100;
        default: errno = EINVAL; return -1;
    }
}

#define SDK_INPUT(name) "ldsdk:/" name

typedef struct {
    const char *name;
    unsigned char *data;
    off_t size;
} SdkFile;

static SdkFile sdk[] = {
    {.name = "switch.ld"}, {.name = "crti.o"}, {.name = "crtbegin.o"},
    {.name = "libkumo.a"}, {.name = "libnx.a"}, {.name = "libgcc.a"},
    {.name = "libc.a"}, {.name = "libsysbase.a"}, {.name = "crtend.o"},
    {.name = "crtn.o"},
};

typedef struct {
    const SdkFile *file;
    off_t offset;
} SdkHandle;

static const SdkFile *sdk_find(struct _reent *r, const char *path)
{
    static const char prefix[] = SDK_INPUT("");
    if (strncmp(path, prefix, sizeof(prefix) - 1) == 0)
        path += sizeof(prefix) - 1;
    for (size_t i = 0; i < sizeof(sdk) / sizeof(sdk[0]); ++i)
        if (strcmp(path, sdk[i].name) == 0)
            return &sdk[i];
    r->_errno = ENOENT;
    return NULL;
}

static int sdk_open(struct _reent *r, void *handle, const char *path, int flags, int mode)
{
    (void)mode;
    if ((flags & O_ACCMODE) != O_RDONLY || flags & (O_CREAT | O_TRUNC)) {
        r->_errno = EROFS;
        return -1;
    }
    const SdkFile *file = sdk_find(r, path);
    if (!file)
        return -1;
    *(SdkHandle *)handle = (SdkHandle){.file = file};
    return 0;
}

static int sdk_close(struct _reent *r, void *handle)
{
    (void)r;
    (void)handle;
    return 0;
}

static ssize_t sdk_read(struct _reent *r, void *handle, char *out, size_t size)
{
    (void)r;
    SdkHandle *h = handle;
    if (h->offset >= h->file->size)
        return 0;
    size_t remaining = h->file->size - h->offset;
    if (size > remaining)
        size = remaining;
    memcpy(out, h->file->data + h->offset, size);
    h->offset += size;
    return size;
}

static off_t sdk_seek(struct _reent *r, void *handle, off_t offset, int whence)
{
    SdkHandle *h = handle;
    off_t base;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = h->offset; break;
        case SEEK_END: base = h->file->size; break;
        default: r->_errno = EINVAL; return -1;
    }
    off_t position;
    if (__builtin_add_overflow(base, offset, &position) || position < 0) {
        r->_errno = EINVAL;
        return -1;
    }
    return h->offset = position;
}

static int sdk_file_stat(const SdkFile *file, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = file->size;
    st->st_blksize = 4096;
    return 0;
}

static int sdk_fstat(struct _reent *r, void *handle, struct stat *st)
{
    (void)r;
    return sdk_file_stat(((SdkHandle *)handle)->file, st);
}

static int sdk_stat(struct _reent *r, const char *path, struct stat *st)
{
    const SdkFile *file = sdk_find(r, path);
    return file ? sdk_file_stat(file, st) : -1;
}

static bool sdk_load(SdkFile *entry)
{
    char path[64];
    snprintf(path, sizeof(path), "romfs:/sdk/%s", entry->name);
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;

    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    bool ok = size > 0 && fseek(file, 0, SEEK_SET) == 0;
    if (ok) {
        entry->data = malloc(size);
        ok = entry->data && fread(entry->data, 1, size, file) == (size_t)size;
    }
    fclose(file);
    if (ok)
        entry->size = size;
    return ok;
}

bool ld_prepare_sdk(void)
{
    static bool ready;
    if (ready)
        return true;

    static const devoptab_t device = {
        .name = "ldsdk", .structSize = sizeof(SdkHandle),
        .open_r = sdk_open, .close_r = sdk_close, .read_r = sdk_read,
        .seek_r = sdk_seek, .fstat_r = sdk_fstat, .stat_r = sdk_stat,
        .lstat_r = sdk_stat,
    };

    // BFD does many small, scattered reads. Populate a read-only mount from
    // RomFS once so these reads do not go through filesystem IPC.
    size_t count = sizeof(sdk) / sizeof(sdk[0]);
    for (size_t i = 0; i < count; ++i)
        if (!sdk_load(&sdk[i]))
            goto failed;
    ready = AddDevice(&device) >= 0;
    if (ready)
        return true;

failed:
    for (size_t i = 0; i < count; ++i) {
        free(sdk[i].data);
        sdk[i].data = NULL;
        sdk[i].size = 0;
    }
    return false;
}

LdJobResult ld_link_sdk(const char *const *inputs, size_t count, const char *output)
{
    char *const prefix[] = {
        "kumo-ld", "--sysroot=", "-maarch64elf", "-T", SDK_INPUT("switch.ld"),
        "-pie", "--no-dynamic-linker", "--spare-dynamic-tags=0", "--gc-sections",
        "-z", "text", "-z", "now", "-z", "nodynamic-undefined-weak",
        "-z", "pack-relative-relocs", "--build-id=sha1", "--nx-module-name",
        "-o", (char *)output, SDK_INPUT("crti.o"), SDK_INPUT("crtbegin.o"),
        "--require-defined=main",
    };
    char *const libraries[] = {
        SDK_INPUT("libkumo.a"), SDK_INPUT("libnx.a"), "--start-group",
        SDK_INPUT("libgcc.a"), SDK_INPUT("libc.a"), SDK_INPUT("libsysbase.a"),
        "--end-group", SDK_INPUT("crtend.o"), SDK_INPUT("crtn.o"),
    };
    char *arguments[48] = {0};
    size_t argc = sizeof(prefix) / sizeof(prefix[0]);
    for (size_t i = 0; i < argc; ++i)
        arguments[i] = prefix[i];
    const size_t library_count = sizeof(libraries) / sizeof(libraries[0]);
    if (count == 0 || count > sizeof(arguments) / sizeof(arguments[0]) - argc - library_count - 1)
        return (LdJobResult){.status = -1};
    for (size_t i = 0; i < count; ++i)
        arguments[argc++] = (char *)inputs[i];
    for (size_t i = 0; i < library_count; ++i)
        arguments[argc++] = libraries[i];
    return ld_run_job((int)argc, arguments);
}
