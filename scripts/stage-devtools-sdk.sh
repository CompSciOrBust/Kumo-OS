#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
toolchain=${DEVKITA64:-"$DEVKITPRO/devkitA64"}/bin/aarch64-none-elf-
destination=sysmodules/devtools/romfs/sdk
stage=$(mktemp -d sysmodules/devtools/build/sdk.XXXXXX)
trap 'rm -rf "$stage"' EXIT

cp "$DEVKITPRO/libnx/switch.ld" "$stage/"
for archive in "$DEVKITPRO/libnx/lib/libnx.a" libkumo/build/libkumo.a; do
    "${toolchain}strip" --strip-debug -o "$stage/${archive##*/}" "$archive"
done
for item in crti.o crtbegin.o crtend.o crtn.o libgcc.a libc.a libsysbase.a; do
    path=$("${toolchain}gcc" -fPIE -print-file-name="$item")
    if [[ $item == *.a ]]; then
        "${toolchain}strip" --strip-debug -o "$stage/$item" "$path"
    else
        cp "$path" "$stage/$item"
    fi
done

newlib=$(dirname "$("${toolchain}gcc" -print-file-name=libc.a)")/../include
mkdir -p "$stage/include"/{tcc,libnx,libkumo,newlib}
revision=$(git rev-parse :vendor/tinycc)
git -C vendor/tinycc archive "$revision" include |
    tar -xf - -C "$stage/include/tcc" --strip-components 1
cp sysmodules/devtools/tinycc/include/arm_acle.h "$stage/include/tcc/"
cp -RL "$DEVKITPRO/libnx/include/." "$stage/include/libnx/"
cp -RL libkumo/include/. "$stage/include/libkumo/"
for entry in "$newlib/"*; do
    [[ ${entry##*/} == c++ ]] && continue
    cp -RL "$entry" "$stage/include/newlib/"
done

find "$stage/include" -name .DS_Store -type f -delete

mkdir -p "$destination"
rm -rf "$destination/include"
for file in "$stage/"*; do
    mv -f "$file" "$destination/"
done
