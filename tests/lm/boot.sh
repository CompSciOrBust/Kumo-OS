#!/bin/sh
# Run after scripts/build-os.py configs/lm-test.conf. Use a disposable image.
set -eu
cd "$(dirname "$0")/../.."
work=$(mktemp -d "${TMPDIR:-/tmp}/kumo-lm.XXXXXX")
trap 'rm -rf "$work"' EXIT
img="$work/disk.img"
boot() {
    NET=0 TIMEOUT=${TIMEOUT:-18} scripts/run-os.sh "$img" >"$work/console" 2>&1
    grep -Fq "${1:-2} started, 0 failed" "$work/console"
    grep -Fq 'name=hello ' "$work/console"
}
cp build/os/lm-test/disk.img "$img"
boot
grep -Fq 'SD card: PASS' "$work/console"
echo '{"programs":{"0x0100000000001000":{"destinations":["file"],"file":"system:/logs/only.log"}}}' >"$work/only.json"
python3 scripts/hzdisk.py put "$img" SYSTEM "$work/only.json" /lm/config.json
boot
grep -Fq "hello_program: logging before logInit" "$work/console"
grep -Fq "hello_program: LM reader PASS" "$work/console"
if grep -Fq '[hello_program]' "$work/console"; then exit 1; fi
python3 scripts/hzdisk.py get "$img" SYSTEM /logs/only.log "$work/only.log"
grep -Fq 'SD card: PASS' "$work/only.log"
if grep -Fq "logging before logInit" "$work/only.log"; then exit 1; fi
python3 scripts/hzdisk.py put "$img" SYSTEM tests/lm/config.json /lm/config.json
boot
python3 scripts/hzdisk.py get "$img" SYSTEM /logs/hello_program.log "$work/both.log"
grep -Fq 'SD card: PASS' "$work/console"
grep -Fq 'SD card: PASS' "$work/both.log"
# With networking absent, cloud-only output falls back without blocking lm:get.
cat >"$work/cloud.json" <<'EOF'
{
  "cloud": {"provider":"gcp","project":"test-project","log":"horizon/lm"},
  "default": {"destinations":["cloud"]}
}
EOF
python3 scripts/hzdisk.py put "$img" SYSTEM "$work/cloud.json" /lm/config.json
boot
grep -Fq 'LM reader PASS' "$work/console"
grep -Fq '[lm] cloud write failed for Google Cloud Logging: network or TLS service unavailable' "$work/console"
grep -Fq 'SD card: PASS' "$work/console"
cat >"$work/cloud.json" <<'EOF'
{
  "cloud": {"provider":"aws","region":"eu-west-2","log_group":"/horizon/lm","log_stream":"qemu"},
  "default": {"destinations":["cloud"]}
}
EOF
python3 scripts/hzdisk.py put "$img" SYSTEM "$work/cloud.json" /lm/config.json
boot
grep -Fq 'LM reader PASS' "$work/console"
grep -Fq '[lm] cloud write failed for CloudWatch Logs: network or TLS service unavailable' "$work/console"
grep -Fq 'SD card: PASS' "$work/console"
# Leave the program installed but never start LM. The client must still finish.
echo '0100000000001000' >"$work/boot.lst"
python3 scripts/hzdisk.py put "$img" SYSTEM "$work/boot.lst" /boot.lst
boot 1
grep -Fq 'SD card: PASS' "$work/console"
echo 'LM console fallback, file-only, dual routing, offline cloud fallback and absent service passed'
