#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
root=$PWD
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
toolchain=${DEVKITA64:-"$DEVKITPRO/devkitA64"}/bin/aarch64-none-elf-
vendor=vendor/binutils
output=${1:-"$root/build/devtools/gnu-ld"}
mkdir -p "$output"
output=$(cd "$output" && pwd)
if [[ ! -f "$vendor/ld/ldmain.c" ]]; then
    echo "Initialize Binutils with: git submodule update --init vendor/binutils" >&2
    exit 1
fi
revision=$(git rev-parse ":$vendor")
work=$(mktemp -d "$output/work.XXXXXX")
cleanup() {
    if [[ ${KEEP_BINUTILS_BUILD:-0} == 1 ]]; then
        echo "Binutils probe build files: $work" >&2
    else
        rm -rf -- "$work"
    fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir "$work/source" "$work/build"
git -C "$vendor" archive "$revision" | tar -xf - -C "$work/source"
for delta in sysmodules/devtools/binutils/patches/*.patch; do
    patch -d "$work/source" -p1 --batch --forward < "$delta"
done

# Use libnx's soft thread-pointer ABI for any TLS selected by configure.
cd "$work/build"
ac_cv_tls=none CC="${toolchain}gcc" AR="${toolchain}ar" RANLIB="${toolchain}ranlib" \
    CFLAGS="-O2 -fPIE -mtp=soft -ffunction-sections -fdata-sections" \
    "$work/source/configure" --build="$("$work/source/config.guess")" \
    --host=aarch64-none-elf --target=aarch64-none-elf \
    --disable-nls --disable-werror --disable-gdb --disable-gprof --disable-gprofng \
    --disable-gas --disable-binutils --disable-sim --disable-gold --disable-shared \
    --disable-plugins --without-zstd --without-debuginfod > "$output/configure.log" 2>&1 ||
    { tail -30 "$output/configure.log" >&2; exit 1; }

make -j"${BINUTILS_JOBS:-8}" MAKEINFO=true all-bfd all-libctf configure-ld > "$output/build.log" 2>&1 ||
    { tail -40 "$output/build.log" >&2; exit 1; }
# A Git checkout does not include the generated parser header. Directly
# requesting ld-new skips Automake's usual built-sources sequencing.
make -C ld ldgram.h ldemul-list.h >> "$output/build.log" 2>&1 ||
    { tail -40 "$output/build.log" >&2; exit 1; }
# ld-new's Automake target races the generated parser header if it is
# requested directly. Compile the same input objects after the headers above.
objects=($(cat "$root/sysmodules/devtools/binutils/objects.txt"))
make -C ld -j"${BINUTILS_JOBS:-8}" "${objects[@]}" >> "$output/build.log" 2>&1 ||
    { tail -40 "$output/build.log" >&2; exit 1; }
cd "$root"
bash sysmodules/devtools/binutils/link-core.sh "$work" >> "$output/build.log" 2>&1 ||
    { tail -40 "$output/build.log" >&2; exit 1; }
mv -f "$work/ld-core.o" "$output/ld-core.o"
