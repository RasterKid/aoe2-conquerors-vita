#!/bin/bash
# tools/build_vita.sh -- build the Vita engine and the VPK from WSL.
#
# A non-interactive `wsl bash -c` shell does not read ~/.bashrc, so VITASDK is
# unset and every arm-vita-eabi-* call fails with rc=127. This wrapper finds the
# SDK, exports it, then runs the two documented steps.
#
# Use (from Git Bash):
#   MSYS2_ARG_CONV_EXCL='*' wsl bash /mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3/tools/build_vita.sh
set -u

for d in "${VITASDK:-}" /usr/local/vitasdk "$HOME/vitasdk" /opt/vitasdk "$HOME/tools/vitasdk"; do
    [ -n "$d" ] && [ -x "$d/bin/arm-vita-eabi-gcc" ] && export VITASDK="$d" && break
done
if [ -z "${VITASDK:-}" ]; then
    echo "VITASDK introuvable (cherche /usr/local/vitasdk, ~/vitasdk, /opt/vitasdk)"
    grep -h -i vitasdk "$HOME/.bashrc" "$HOME/.profile" 2>/dev/null | head -5
    exit 2
fi
export PATH="$VITASDK/bin:$PATH"
echo "VITASDK=$VITASDK"
command -v arm-vita-eabi-gcc

cd "$(cd "$(dirname "$0")/.." && pwd)" || exit 3
mkdir -p build-vita
# The banner (crash.log's first line) carries __DATE__/__TIME__ from the units
# that write it. An incremental build leaves that stamp at the moment of their
# LAST compile, so a log pulled off the console could carry a time EARLIER than
# the VPK just made -- the "build Dec 9 15:50:56" that did not match the run.
# These two are the only banner writers and are small: touch them so the stamp
# always belongs to this package.
touch tools/rt_boot.cpp src/platform/d2_boot_config.cpp
# Logs live in the project, not /tmp: a WSL restart clears /tmp and took the
# previous run's logs with it.
echo "== engine"
TARGET=vita bash third_party/winx86/build.sh > build-vita/b1.log 2>&1
echo "eng_rc=$?"
grep -E "ECHEC|FATAL|error:" build-vita/b1.log | head -20
tail -3 build-vita/b1.log

echo "== vpk"
bash tools/build_rt_boot_vpk.sh > build-vita/b2.log 2>&1
echo "vpk_rc=$?"
grep -E "ECHEC|FATAL|error:" build-vita/b2.log | head -20
tail -6 build-vita/b2.log
# Shipped package name (kept in step with tools/build_rt_boot_vpk.sh: aoe2.conq.vpk
# for The Conquerors, TITLE AOE200002; VPKOUT overrides it).
VPK="${VPKOUT:-aoe2.conq.vpk}"
ls -l "build-vita/$VPK" 2>/dev/null
echo "== preuves du paquet"
date '+construit: %Y-%m-%d %H:%M:%S'
md5sum "build-vita/$VPK" 2>/dev/null
ls -l --time-style=+%Y-%m-%d_%H:%M build-vita/eboot.bin 2>/dev/null
# The id the VPK script actually injected (read from its own output, so it is
# the packaged value and not a second guess at it).
echo "build id du paquet: $(grep -o '0\.2\.3+[0-9a-f]*' build-vita/b2.log | tail -1)"
