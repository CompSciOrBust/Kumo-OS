#include "job.h"

#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern unsigned char __kumo_ld_state_begin[], __kumo_ld_state_end[];
extern int kumo_ld_main(int argc, char **argv);

typedef struct Allocation {
    void *address;
    struct Allocation *next;
} Allocation;

enum { BucketCount = 256, FileLimit = 64 };
static Allocation *allocations[BucketCount];
static FILE *streams[FileLimit];
static int descriptors[FileLimit];
static size_t stream_count, descriptor_count;
static unsigned char *snapshot;
static jmp_buf boundary;
static bool active;
static int exit_status;

static Allocation **find_allocation(void *address)
{
    Allocation **item = &allocations[((uintptr_t)address >> 4) % BucketCount];
    while (*item && (*item)->address != address)
        item = &(*item)->next;
    return item;
}

static void *track_allocation(void *address)
{
    if (!active || !address)
        return address;
    Allocation **item = find_allocation(address);
    if (*item)
        return address;
    Allocation *record = malloc(sizeof(*record));
    if (!record) {
        free(address);
        errno = ENOMEM;
        return NULL;
    }
    *record = (Allocation){address, *item};
    *item = record;
    return address;
}

void *kumo_ld_malloc(size_t size) { return track_allocation(malloc(size)); }
void *kumo_ld_calloc(size_t count, size_t size) { return track_allocation(calloc(count, size)); }
char *kumo_ld_strdup(const char *text) { return track_allocation(strdup(text)); }
char *kumo_ld_strndup(const char *text, size_t size) { return track_allocation(strndup(text, size)); }

void kumo_ld_free(void *address)
{
    if (active && address) {
        Allocation **item = find_allocation(address);
        if (*item) {
            Allocation *record = *item;
            *item = record->next;
            free(record);
        }
    }
    free(address);
}

void *kumo_ld_realloc(void *address, size_t size)
{
    if (!active || !address)
        return track_allocation(realloc(address, size));
    // Make ownership on a zero-size request independent of libc's convention.
    if (size == 0) {
        kumo_ld_free(address);
        return NULL;
    }
    Allocation **item = find_allocation(address);
    Allocation *record = *item;
    const bool tracked = record != NULL;
    if (!tracked) {
        record = malloc(sizeof(*record));
        if (!record) {
            errno = ENOMEM;
            return NULL;
        }
    }
    void *replacement = realloc(address, size);
    if (!replacement) {
        if (!tracked)
            free(record);
        return NULL;
    }
    if (tracked)
        *item = record->next;
    item = find_allocation(replacement);
    record->address = replacement;
    record->next = *item;
    *item = record;
    return replacement;
}

static void forget_descriptor(int fd)
{
    for (size_t i = 0; i < descriptor_count; ++i)
        if (descriptors[i] == fd) {
            descriptors[i] = descriptors[--descriptor_count];
            return;
        }
}

int kumo_ld_open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    if (active && descriptor_count == FileLimit) {
        errno = EMFILE;
        return -1;
    }
    int fd = open(path, flags, mode);
    if (active && fd >= 0)
        descriptors[descriptor_count++] = fd;
    return fd;
}

int kumo_ld_close(int fd)
{
    if (active)
        forget_descriptor(fd);
    return close(fd);
}

static bool can_open_stream(void)
{
    if (!active || stream_count < FileLimit)
        return true;
    errno = EMFILE;
    return false;
}

FILE *kumo_ld_fopen(const char *path, const char *mode)
{
    if (!can_open_stream())
        return NULL;
    FILE *file = fopen(path, mode);
    if (active && file) {
        forget_descriptor(fileno(file));
        streams[stream_count++] = file;
    }
    return file;
}

FILE *kumo_ld_fdopen(int fd, const char *mode)
{
    if (!can_open_stream())
        return NULL;
    FILE *file = fdopen(fd, mode);
    if (active && file) {
        forget_descriptor(fd);
        streams[stream_count++] = file;
    }
    return file;
}

int kumo_ld_fclose(FILE *file)
{
    if (active)
        for (size_t i = 0; i < stream_count; ++i)
            if (streams[i] == file) {
                streams[i] = streams[--stream_count];
                break;
            }
    return fclose(file);
}

void kumo_ld_exit(int status)
{
    if (!active)
        exit(status);
    // libiberty's xexit invokes the linker cleanup handlers before exit.
    exit_status = status;
    longjmp(boundary, 1);
}

LdJobResult ld_run_job(int argc, char **argv)
{
    const size_t state_size = (uintptr_t)__kumo_ld_state_end - (uintptr_t)__kumo_ld_state_begin;
    if (active || !state_size)
        return (LdJobResult){.status = -1};
    if (!snapshot) {
        snapshot = malloc(state_size);
        if (!snapshot)
            return (LdJobResult){.status = -1};
        memcpy(snapshot, __kumo_ld_state_begin, state_size);
    }

    // Keep the caller's libc option state separate from the linker job.
    const int saved_errno = errno;
    const int saved_optind = optind, saved_opterr = opterr, saved_optopt = optopt;
    char *const saved_optarg = optarg;
    optind = 0;
    active = true;
    if (setjmp(boundary) == 0)
        exit_status = kumo_ld_main(argc, argv);
    active = false;

    LdJobResult result = {exit_status, 0, stream_count, descriptor_count};
    while (stream_count)
        fclose(streams[--stream_count]);
    while (descriptor_count)
        close(descriptors[--descriptor_count]);
    for (size_t i = 0; i < BucketCount; ++i)
        while (allocations[i]) {
            Allocation *item = allocations[i];
            allocations[i] = item->next;
            free(item->address);
            free(item);
            ++result.allocations_reclaimed;
        }

    memcpy(__kumo_ld_state_begin, snapshot, state_size);
    optind = saved_optind;
    opterr = saved_opterr;
    optopt = saved_optopt;
    optarg = saved_optarg;
    errno = saved_errno;
    return result;
}
