#!/bin/bash
# tools/ghidra/decomp.sh <0xADDR> ... -- decompile the functions holding these
# addresses from the user's analyzed project in WSL. Read-only. Output goes to
# stdout (the headless log).
set -u
export JAVA_HOME="$HOME/tools/jdk-25.0.5.1+2"
export PATH="$JAVA_HOME/bin:$PATH"
PROJ="$HOME/ghidra_proj"
GH="$HOME/tools/ghidra_12.2_PUBLIC/support/analyzeHeadless"
ROOT="/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3"
cd "$ROOT" || exit 1
"$GH" "$PROJ" AoE -process empires.exe -noanalysis -readOnly \
    -scriptPath tools/ghidra -postScript Decomp.java "$@" > /tmp/dec.log 2>&1
grep -n "Decomp.java>" /tmp/dec.log | sed 's/^/[:] /' | head -3 > /dev/null
sed -n '/Decomp.java>/,$p' /tmp/dec.log
