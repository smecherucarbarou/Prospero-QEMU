#!/usr/bin/env bash
set -euo pipefail
REPO_ROOT="${PS5LAB_REPO_WSL:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
. "$HOME/.local/opt/ps5-rea/env.sh"
exec taskset -c 0,1 env JAVA_TOOL_OPTIONS=-XX:ActiveProcessorCount=2 \
    "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" "$HOME/ps5-analysis/projects" globe700 \
    -process globe700-ptload-analysis.elf -noanalysis -readOnly \
    -scriptPath ${REPO_ROOT}/scripts/ghidra -postScript PrepareGlobe.java \
    "$HOME/ps5-analysis/input/700_t_manu_kernel.elf" \
    ${REPO_ROOT}/evidence/globe700-rea/representation.json \
    ${REPO_ROOT}/evidence/globe700-rea/ghidra-instructions.json -max-cpu 2
