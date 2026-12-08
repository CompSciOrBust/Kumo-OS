#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
devkitpro=${DEVKITPRO:-/opt/devkitpro}
toolchain=${DEVKITA64:-"$devkitpro/devkitA64"}/bin/aarch64-none-elf-
source_dir=vendor/switch-tools
tool=${1:-}
case "$tool" in
    elf2nso) keep_build=${KEEP_ELF2NSO_BUILD:-0} ;;
    npdmtool) keep_build=${KEEP_NPDMTOOL_BUILD:-0} ;;
    *) echo "Usage: $0 {elf2nso|npdmtool}" >&2; exit 1 ;;
esac
port_dir=sysmodules/devtools/$tool
lz4_dir=vendor/atmosphere/libraries/libstratosphere/source/util
output_dir=build/$tool

if [[ ! -f "$source_dir/src/$tool.c" ]]; then
    echo "Initialize switch-tools with: git submodule update --init vendor/switch-tools" >&2
    exit 1
fi
if [[ $tool == elf2nso && ! -f "$lz4_dir/lz4.c" ]]; then
    echo "Initialize LZ4 sources with: git submodule update --init vendor/atmosphere" >&2
    exit 1
fi

revision=$(git rev-parse ":$source_dir")
mkdir -p "$output_dir"
work_dir=$(mktemp -d "$output_dir/work.XXXXXX")
cleanup() {
    if [[ $keep_build == 1 ]]; then
        echo "$tool build files: $work_dir" >&2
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

flags=(-std=c11 -march=armv8-a -fPIE -O2 -ffunction-sections -fdata-sections)
"${toolchain}gcc" "${flags[@]}" -Wall -Wextra -Werror \
    -I"$port_dir/include" -I"$lz4_dir" -c "$work_dir/src/$tool.c" -o "$work_dir/$tool.o"
objects=("$work_dir/$tool.o")
case "$tool" in
    elf2nso)
        "${toolchain}gcc" "${flags[@]}" -c "$work_dir/src/sha256.c" -o "$work_dir/sha256.o"
        "${toolchain}gcc" "${flags[@]}" -DLZ4_HEAPMODE=1 \
            -c "$lz4_dir/lz4.c" -o "$work_dir/lz4.o"
        objects+=("$work_dir/sha256.o" "$work_dir/lz4.o")
        ;;
    npdmtool)
        "${toolchain}gcc" "${flags[@]}" -DCJSON_NESTING_LIMIT=32 \
            -c "$work_dir/src/cJSON.c" -o "$work_dir/cJSON.o"
        objects+=("$work_dir/cJSON.o")
        ;;
esac
archive=lib$tool.a
"${toolchain}ar" rcs "$work_dir/$archive" "${objects[@]}"
mv -f -- "$work_dir/$archive" "$output_dir/$archive"
