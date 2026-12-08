#!/usr/bin/env bash
set -euo pipefail

# Run from the project root with the already configured and compiled GNU tree.
work=${1:?expected Binutils work directory}
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
toolchain=${DEVKITA64:-"$DEVKITPRO/devkitA64"}/bin/aarch64-none-elf-
port_dir=sysmodules/devtools/binutils
objects=($(cat "$port_dir/objects.txt"))
(
    cd "$work/build/ld"
    "${toolchain}ld" -r -o "$work/unwrapped.o" "${objects[@]}" --start-group \
        ../bfd/.libs/libbfd.a ../libctf/.libs/libctf.a ../libsframe/.libs/libsframe.a \
        ../libiberty/libiberty.a ../zlib/libz.a --end-group
)
# Rewrite undefined references only in the private GNU object. Libnx and libc
# keep their ordinary allocators and file APIs, even when called during a job.
"${toolchain}nm" -u "$work/unwrapped.o" | awk '
    $NF ~ /^(exit|malloc|calloc|realloc|free|strdup|strndup|fopen|fdopen|fclose|open|close)$/ {
        print $NF, "kumo_ld_" $NF
    }' > "$work/redirect"
if ! grep -qx 'exit kumo_ld_exit' "$work/redirect"; then
    echo "The private GNU linker object has no exit import to redirect." >&2
    exit 1
fi
"${toolchain}objcopy" --redefine-syms="$work/redirect" "$work/unwrapped.o" "$work/ld-core.o"
