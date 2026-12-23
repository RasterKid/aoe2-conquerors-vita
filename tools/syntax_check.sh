#!/bin/bash
# tools/syntax_check.sh -- compile-check the units this change touched, using
# the exact flags of the last real build (taken from build-vita/obj-*.cmd).
# -fsyntax-only: no object, no link, a few seconds per file.
set -u
export VITASDK="${VITASDK:-/usr/local/vitasdk}"
export PATH="$VITASDK/bin:$PATH"
cd /mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3 || exit 3

BASE=$(cat build-vita/obj-avi_player.cmd 2>/dev/null)
if [ -z "$BASE" ]; then echo "obj-avi_player.cmd absent"; exit 2; fi
# The .cmd starts with a bracketed compiler banner: "[arm-vita-eabi-g++ (...) 15.2.0 | ...] cmd ...".
case "$BASE" in "["*) BASE=${BASE#*] } ;; esac
FLAGS=${BASE%% -c *}

rc_all=0
for f in \
    src/runtime/midi_player.cpp \
    src/runtime/scripted_input.cpp \
    src/crashreport/cr_boot.cpp \
    src/runtime/gdi_text.cpp \
    src/runtime/avi_player.cpp \
    src/runtime/win32_shims_aoe.cpp \
    src/runtime/win32_shims_user32_d2.cpp \
    src/runtime/path_cache.cpp \
    src/runtime/kernel32_filemapping.cpp \
    tools/rt_boot.cpp \
    src/platform/vita_present.cpp \
    third_party/winx86/src/runtime/ddraw_emul.cpp \
    third_party/winx86/src/runtime/ds_emul.cpp \
    third_party/winx86/src/runtime/win32_shims_window.cpp \
    third_party/winx86/src/runtime/win32_shims_gdi32.cpp ; do
    echo "== $f"
    out=$($FLAGS -fsyntax-only "$f" 2>&1)
    rc=$?
    echo "$out" | head -25
    echo "rc=$rc"
    [ $rc -ne 0 ] && rc_all=1
done
echo "ALL_RC=$rc_all"
