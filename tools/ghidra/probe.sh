#!/bin/bash
# tools/ghidra/probe.sh -- run the read-only Ghidra probe against the user's
# analyzed Age of Empires project in WSL. Nothing is written to the project
# (-readOnly); only /tmp/aoe_probe.txt is produced.
#
# Use (from Git Bash):  wsl bash /mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3/tools/ghidra/probe.sh
set -u

export JAVA_HOME="$HOME/tools/jdk-25.0.5.1+2"
export PATH="$JAVA_HOME/bin:$PATH"
PROJ="$HOME/ghidra_proj"
GH="$HOME/tools/ghidra_12.2_PUBLIC/support/analyzeHeadless"
ROOT="/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3"
OUT="/tmp/aoe_probe.txt"

ls -l "$PROJ"
echo "== index names"
grep -a -o -E '[A-Za-z0-9_.-]+[.](EXE|exe)' "$PROJ/AoE.rep/idata/~index.dat" 2>/dev/null | sort -u | head -10
echo "== db names"
grep -a -o -E 'EMPIRES[A-Za-z0-9_.-]*' "$PROJ/AoE.rep/idata/00/~00000000.db" 2>/dev/null | sort -u | head -10

# Program name in the project: try the likely spellings, stop at the first
# one Ghidra accepts. A wrong name only costs one short JVM start.
for NAME in "EMPIRES2.EXE" "empires.exe" "EMPIRES" "AoE" ; do
    echo "== trying program: $NAME"
    if ( cd "$ROOT" && "$GH" "$PROJ" AoE -process "$NAME" -noanalysis -readOnly \
            -scriptPath tools/ghidra -postScript AoeProbe.java "$OUT" ) > /tmp/hl.log 2>&1 ; then
        echo "OK program=$NAME"
        break
    fi
    tail -3 /tmp/hl.log
done

echo "== headless tail"
tail -6 /tmp/hl.log
echo "== probe"
wc -l "$OUT" 2>/dev/null
sed -n '1,140p' "$OUT" 2>/dev/null
