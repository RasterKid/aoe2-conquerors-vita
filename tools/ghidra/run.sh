#!/bin/bash
# Headless Ghidra runner for the AoE project (WSL).
# usage: tools/ghidra/run.sh <Recon command>...
set -u
JAVA_HOME=${JAVA_HOME:-/home/herbert/tools/jdk-25.0.5.1+2}
export JAVA_HOME
export PATH="$JAVA_HOME/bin:$PATH"
REPO=/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3
/home/herbert/tools/ghidra_12.2_PUBLIC/support/analyzeHeadless \
    /home/herbert/ghidra_proj AoE -process empires.exe -noanalysis -readOnly \
    -scriptPath "$REPO/tools/ghidra" -postScript Recon.java "$@"
echo "HEADLESS_RC=$?"
