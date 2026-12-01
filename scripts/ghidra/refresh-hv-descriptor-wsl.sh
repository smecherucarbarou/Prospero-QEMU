#!/usr/bin/env bash
# Reapply only our bounded annotations in the separate descriptor project.
set -euo pipefail
REPO_ROOT="${PS5LAB_REPO_WSL:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
. "$HOME/.local/opt/ps5-rea/env.sh"
exec taskset -c 0,1 env JAVA_TOOL_OPTIONS=-XX:ActiveProcessorCount=2 \
    "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" "$HOME/ps5-analysis/hv-descriptor-projects" globe700 \
    -process globe700-ptload-analysis.elf -noanalysis \
    -scriptPath ${REPO_ROOT}/build/mpbs-runtime-lab/scripts/ghidra -postScript ExpandHvDescriptor.java -max-cpu 2
