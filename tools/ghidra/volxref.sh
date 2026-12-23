#!/bin/bash
# tools/ghidra/volxref.sh -- run VolumeXref.java (read-only) against the user's
# analyzed Age of Empires project in WSL. Output goes to stdout.
set -u
export JAVA_HOME="$HOME/tools/jdk-25.0.5.1+2"
export PATH="$JAVA_HOME/bin:$PATH"
PROJ="$HOME/ghidra_proj"
GH="$HOME/tools/ghidra_12.2_PUBLIC/support/analyzeHeadless"
ROOT="/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3"
cd "$ROOT" || exit 1
"$GH" "$PROJ" AoE -process empires.exe -noanalysis -readOnly \
    -scriptPath tools/ghidra -postScript VolumeXref.java > /tmp/volxref.log 2>&1
sed -n '/VolumeXref.java>/,$p' /tmp/volxref.log
