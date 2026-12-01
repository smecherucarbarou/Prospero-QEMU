#!/usr/bin/env bash
set -euo pipefail
REPO_ROOT="${PS5LAB_REPO_WSL:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
. "$HOME/.local/opt/ps5-rea/env.sh"
projects="$HOME/ps5-analysis/projects"
destination="$HOME/ps5-analysis/mpbs-projects"
mkdir -p "$destination"
if [[ "${1:-}" != --refine ]]; then
    test ! -e "$destination/globe700.gpr"
    cp -a "$projects/globe700.gpr" "$projects/globe700.rep" "$destination/"
fi
exec taskset -c 0,1 env JAVA_TOOL_OPTIONS=-XX:ActiveProcessorCount=2 \
    "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" "$destination" globe700 \
    -process globe700-ptload-analysis.elf -noanalysis \
    -scriptPath ${REPO_ROOT}/scripts/ghidra -postScript ExpandMpbs.java \
    ${REPO_ROOT}/evidence/globe700-mpbs/expanded-functions.json -max-cpu 2
