#!/usr/bin/env bash
# Runs the full rt_boot VPK rebuild (compile -> link -> velf -> fself -> sfo -> vpk)
# and records the exit status so it can be polled from outside WSL.
set -uo pipefail
cd /mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3 || exit 90
export VITASDK="${VITASDK:-/usr/local/vitasdk}"
export PATH="$VITASDK/bin:$PATH"

mkdir -p build-vita
rm -f build-vita/exit.json

echo "=== toolchain: $VITASDK ==="
ls -1 "$VITASDK/bin" 2>/dev/null | grep -E '^(arm-vita-eabi-gcc|vita-elf-create|vita-make-fself|vita-mksfoex|vita-pack-vpk)$' || {
  echo "FATAL: toolchain incomplete at $VITASDK"; printf '{"rc":91}\n' > build-vita/exit.json; exit 91; }

start=$(date +%s)
bash tools/build_rt_boot_vpk.sh --rebuild > build-vita/build.log 2>&1
rc=$?
end=$(date +%s)
echo "=== build rc=$rc in $((end-start))s ==="
tail -n 25 build-vita/build.log
printf '{"rc":%d,"secs":%d,"finished":"%s"}\n' "$rc" "$((end-start))" "$(date -Is)" > build-vita/exit.json
exit "$rc"
