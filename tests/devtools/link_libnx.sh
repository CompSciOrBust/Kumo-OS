#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
toolchain=${DEVKITA64:-"$DEVKITPRO/devkitA64"}/bin/aarch64-none-elf-
object=${1:?expected path to a C source or compiled object}
output=${2:?expected output ELF path}
arch=(-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft)

make -C libkumo
"${toolchain}gcc" "${arch[@]}" -O2 -fPIE -ffunction-sections -fdata-sections \
    -D__SWITCH__ -Ilibkumo/include -I"$DEVKITPRO/libnx/include" \
    -specs="$DEVKITPRO/libnx/switch.specs" -Wl,-z,relro,-z,now \
    "$object" libkumo/build/libkumo.a -L"$DEVKITPRO/libnx/lib" -lnx -o "$output"
