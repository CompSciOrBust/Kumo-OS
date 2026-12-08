#ifndef KUMO_ELF2NSO_H
#define KUMO_ELF2NSO_H

#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ELF2NSO_OK,
    ELF2NSO_INVALID_ELF,
    ELF2NSO_SEGMENT_TOO_LARGE,
    ELF2NSO_OUT_OF_MEMORY,
    ELF2NSO_IO_ERROR,
} Elf2NsoResult;

/* Convert a linked, little-endian AArch64 ELF into an NSO. Both streams must
 * be distinct and seekable. Open output as a new empty binary file. The
 * caller owns both streams and must discard output on failure.
 * max_segment_size bounds the file-backed bytes buffered for each segment.
 * Peak allocation is roughly twice that limit plus LZ4 workspace. */
Elf2NsoResult elf2nso_convert(FILE *input, FILE *output, size_t max_segment_size);

#ifdef __cplusplus
}
#endif

#endif
