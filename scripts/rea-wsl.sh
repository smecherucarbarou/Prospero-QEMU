#!/usr/bin/env bash
# Arguments are REA CLI arguments with absolute Linux target paths.
set -euo pipefail
. "$HOME/.local/opt/ps5-rea/env.sh"
unset REA_GHIDRA_MAX_CPU
if [[ "${GLOBE_REA_PROJECT:-0}" == 1 ]]; then
    export REA_GHIDRA_PROJECT_PATH="${GLOBE_REA_PROJECT_PATH:-$HOME/ps5-analysis/projects/globe700.gpr}"
    export REA_GHIDRA_PROGRAM_NAME=globe700-ptload-analysis.elf
fi
exec taskset -c 0,1 rea "$@"
