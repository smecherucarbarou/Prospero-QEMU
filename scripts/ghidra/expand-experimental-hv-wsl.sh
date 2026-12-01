#!/usr/bin/env bash
set -euo pipefail
REPO_ROOT="${PS5LAB_REPO_WSL:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
. "$HOME/.local/opt/ps5-rea/env.sh"
destination="$HOME/ps5-analysis/experimental-hv-projects"
mkdir -p "$destination"
test ! -e "$destination/globe700.gpr"
cp -a "$HOME/ps5-analysis/mpbs-projects/globe700.gpr" "$HOME/ps5-analysis/mpbs-projects/globe700.rep" "$destination/"
exec taskset -c 0,1 env JAVA_TOOL_OPTIONS=-XX:ActiveProcessorCount=2 \
    "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" "$destination" globe700 \
    -process globe700-ptload-analysis.elf -noanalysis \
    -scriptPath ${REPO_ROOT}/build/mpbs-runtime-lab/scripts/ghidra -postScript ExpandExperimentalHv.java \
    ${REPO_ROOT}/build/mpbs-runtime-lab/evidence/experimental-hv/rea/expanded-functions.json -max-cpu 2
