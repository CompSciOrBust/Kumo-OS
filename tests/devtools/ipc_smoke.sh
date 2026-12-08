#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."
: "${OVMF:?set OVMF to the AArch64 UEFI firmware file}"
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
kips=${KIPS:-build/os/default/kips}
if [[ ! -f "$kips/launcher.kip" ]]; then
    echo "Build the default Kumo image with make os, or set KIPS to a built KIP directory." >&2
    exit 1
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/kumo-devtools.XXXXXX")
trap 'echo "Devtools smoke test artifacts: $work" >&2' EXIT
mkdir -p "$work"/{devtools,client,generated,stage,sd}
image=$work/kumo.img
release=out/nintendo_nx_arm64_armv8a/release
descriptor=sysmodules/tests/hello_program/hello_program.json
generated_id=0100000000001000
service_id=0100000000001103
client_id=0100000000001104

make -C sysmodules/devtools nx_release
make -C sysmodules/tests/devtools_test nx_release
for entry in 'devtools devtools devtools' 'tests/devtools_test devtools_test client'; do
    read -r module target directory <<< "$entry"
    cp "sysmodules/$module/$release/$target.nso" "$work/$directory/main"
    cp "sysmodules/$module/$release/$target.npdm" "$work/$directory/main.npdm"
done
cp -R sysmodules/devtools/romfs "$work/romfs"
printf '#define OUTSIDE_SDK 1\n' > "$work/romfs/sdk/outside_sdk.h"
python3 scripts/hznca.py program --id "0x$service_id" --code "$work/devtools" \
    --romfs "$work/romfs" --out "$work/boot-ncas"
python3 scripts/hznca.py program --id "0x$client_id" --code "$work/client" --out "$work/boot-ncas"

fixture=tests/devtools/libnx_program.c
cp "$fixture" "$work/sd/libnx_program.c"
cp "$descriptor" "$work/sd/program.json"
printf '#include "sdmc:/libnx_program.c"\n' > "$work/sd/invalid.c"
printf '#include "../../outside_sdk.h"\n' > "$work/sd/traversal.c"
reference_probe=${DEVTOOLS_LIBNX_PROBE:-0}
if [[ $reference_probe == 1 ]]; then
    if [[ -n ${DEVTOOLS_LIBNX_ELF:-} ]]; then
        cp "$DEVTOOLS_LIBNX_ELF" "$work/sd/reference.elf"
    else
        bash tests/devtools/link_libnx.sh "${DEVTOOLS_LIBNX_OBJECT:-$fixture}" "$work/sd/reference.elf"
    fi
else
    printf 'int other_entry(void) { return 0; }\n' > "$work/sd/no_main.c"
    {
        printf '#define DEVTOOLS_PROJECT_TEST 1\n'
        sed 's/\[kumo-libnx\]/[kumo-libnx-second]/g' "$fixture"
    } > "$work/sd/libnx_second.c"
    cp tests/devtools/project/{math.c,math.h,values.h} "$work/sd/"
    sed 's/0100000000001000/0100000000001001/g' "$descriptor" > "$work/sd/second.json"
fi
printf '%s\n' "$service_id" "$client_id" > "$work/stage/boot.lst"
KIPS="$kips" LAYOUT=SYSTEM:128M:fat,SDCARD:rest:fat \
    scripts/build-system-disk.sh "$image" 256M
python3 scripts/hznca.py install "$image" "$work/boot-ncas"
python3 scripts/hzdisk.py put "$image" SYSTEM "$work/stage" /
python3 scripts/hzdisk.py put "$image" SDCARD "$work/sd" /

NET=0 TIMEOUT= scripts/run-os.sh "$image" > "$work/kumo.log" 2>&1 &
qemu_pid=$!
trap 'kill "$qemu_pid" 2>/dev/null || true; echo "Devtools smoke test artifacts: $work" >&2' EXIT
deadline=$((SECONDS + ${TIMEOUT:-210}))
while kill -0 "$qemu_pid" 2>/dev/null && (( SECONDS < deadline )); do
    if rg -qF '[devtools-test] FAIL' "$work/kumo.log" ||
        { rg -qF '[devtools-test] PASS' "$work/kumo.log" &&
          rg -qF '[kumo-libnx] PASS' "$work/kumo.log" &&
          { [[ $reference_probe == 1 ]] || rg -qF '[kumo-libnx-second] PASS' "$work/kumo.log"; }; }; then
        break
    fi
    sleep 1
done
kill "$qemu_pid" 2>/dev/null || true
wait "$qemu_pid" 2>/dev/null || true
trap 'echo "Devtools smoke test artifacts: $work" >&2' EXIT
rg -F '[devtools-test] PASS' "$work/kumo.log"
rg -F '[kumo-libnx] PASS' "$work/kumo.log"
if [[ $reference_probe != 1 ]]; then
    rg -F '[kumo-libnx-second] PASS' "$work/kumo.log"
    test "$(rg -cF '[devtools-test] success/failure/success through LinkElf' "$work/kumo.log")" = 3
fi
python3 scripts/hzdisk.py ls "$image" SDCARD / > "$work/sd-after.log"
if rg -e '/\.devtools-' -e '/devtools-sdk(/|$)' "$work/sd-after.log"; then
    echo "Devtools left scratch artifacts after the client sessions closed." >&2
    exit 1
fi

for name in main main.npdm program.nca meta.nca; do
    python3 scripts/hzdisk.py get "$image" SDCARD "/$name" "$work/generated/$name"
done
if [[ $reference_probe == 1 ]]; then
    python3 scripts/hzdisk.py get "$image" SDCARD /tinycc-libnx.o "$work/tinycc-libnx.o"
fi
"$DEVKITPRO/tools/bin/npdmtool" "$descriptor" "$work/reference.npdm"
cmp "$work/reference.npdm" "$work/generated/main.npdm"
mv "$work/generated/program.nca" "$work/generated/meta.nca" "$work/"
python3 scripts/hznca.py program --id "0x$generated_id" --version 42 \
    --code "$work/generated" --out "$work/reference-ncas" > "$work/reference.log"
while read -r kind reference; do
    cmp "$work/$kind.nca" "$reference"
done < "$work/reference.log"
