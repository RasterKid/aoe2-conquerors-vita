#!/usr/bin/env bash
# Rebuilds third_party/winx86/build-vita/libwinx86_vita.a with the updated dynarec sources.
set -uo pipefail
cd /mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3/third_party/winx86 || exit 90
export VITASDK="${VITASDK:-/usr/local/vitasdk}"
export PATH="$VITASDK/bin:$PATH"
mkdir -p build-vita
rm -f build-vita/lib-exit.json
start=$(date +%s)
TARGET=vita ./build.sh > build-vita/lib-build.log 2>&1
rc=$?
end=$(date +%s)
echo "=== lib build rc=$rc in $((end-start))s ==="
tail -n 25 build-vita/lib-build.log
printf '{"rc":%d,"secs":%d,"finished":"%s"}\n' "$rc" "$((end-start))" "$(date -Is)" > build-vita/lib-exit.json
exit "$rc"
