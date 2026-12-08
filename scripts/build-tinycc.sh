#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
devkitpro=${DEVKITPRO:-/opt/devkitpro}
toolchain=${DEVKITA64:-"$devkitpro/devkitA64"}/bin/aarch64-none-elf-
source_dir=vendor/tinycc
port_dir=sysmodules/devtools/tinycc
output_dir=build/tinycc

if [[ ! -f "$source_dir/libtcc.c" ]]; then
    echo "Initialize TinyCC with: git submodule update --init vendor/tinycc" >&2
    exit 1
fi

# Read the superproject's gitlink and export committed files only.
revision=$(git rev-parse ":$source_dir")
mkdir -p "$output_dir"
work_dir=$(mktemp -d "$output_dir/work.XXXXXX")
cleanup() {
    if [[ ${KEEP_TCC_BUILD:-0} == 1 ]]; then
        echo "TinyCC build files: $work_dir" >&2
    else
        rm -rf -- "$work_dir"
    fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

git -C "$source_dir" archive "$revision" | tar -xf - -C "$work_dir"
for patch in "$port_dir"/patches/*.patch; do
    patch -d "$work_dir" -p1 --batch --forward < "$patch"
done
cp "$port_dir/config.h" "$work_dir/config.h"

"${HOSTCC:-cc}" -DC2STR "$work_dir/conftest.c" -o "$work_dir/c2str"
"$work_dir/c2str" "$work_dir/include/tccdefs.h" "$work_dir/tccdefs_.h"

"${toolchain}gcc" -D__SWITCH__ -march=armv8-a -fPIE -O2 \
    -ffunction-sections -fdata-sections -I"$devkitpro/libnx/include" \
    '-DTCC_KUMO_INCLUDE_ROOT="romfs:/sdk/include/"' \
    -c "$work_dir/libtcc.c" -o "$work_dir/libtcc.o"
"${toolchain}ar" rcs "$work_dir/libtcc.a" "$work_dir/libtcc.o"
mv -f -- "$work_dir/libtcc.a" "$output_dir/libtcc.a"
