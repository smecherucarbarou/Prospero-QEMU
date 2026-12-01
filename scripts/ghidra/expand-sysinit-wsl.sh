#!/usr/bin/env bash
set -euo pipefail
REPO_ROOT="${PS5LAB_REPO_WSL:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
. "$HOME/.local/opt/ps5-rea/env.sh"
source_project="$HOME/ps5-analysis/mpbs-projects"
destination="$HOME/ps5-analysis/entry-research-projects"
mkdir -p "$destination"
test ! -e "$destination/globe700.gpr"
cp -a "$source_project/globe700.gpr" "$source_project/globe700.rep" "$destination/"
exec taskset -c 0,1 env JAVA_TOOL_OPTIONS=-XX:ActiveProcessorCount=2 \
    "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" "$destination" globe700 \
    -process globe700-ptload-analysis.elf -noanalysis \
    -scriptPath ${REPO_ROOT}/scripts/ghidra -postScript ExpandSysinit.java \
    ${REPO_ROOT}/evidence/globe700-entry-research/expanded-functions.json -max-cpu 2
