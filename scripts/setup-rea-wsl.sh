#!/usr/bin/env bash
# Pinned official distributions; never runs a downloaded installation script.
set -euo pipefail
task_base="$HOME/.local/opt/ps5-rea"
mkdir -p "$task_base/downloads" "$task_base/npm" "$HOME/ps5-analysis"
cd "$task_base/downloads"
node_version=v24.22.3
node_archive="node-$node_version-linux-x64.tar.xz"
curl --fail --location --retry 2 -o SHASUMS256.txt "https://nodejs.org/dist/$node_version/SHASUMS256.txt"
curl --fail --location --retry 2 -o "$node_archive" "https://nodejs.org/dist/$node_version/$node_archive"
awk -v file="$node_archive" '$2 == file' SHASUMS256.txt > node-selected.sha256
test "$(wc -l < node-selected.sha256)" = 1
sha256sum --check node-selected.sha256
test -d "$task_base/node-$node_version-linux-x64" || tar -xJf "$node_archive" -C "$task_base"
export PATH="$task_base/node-$node_version-linux-x64/bin:$task_base/npm/bin:$PATH"
ghidra_archive=ghidra_12.1.4_PUBLIC_20260921.zip
curl --fail --location --retry 2 -o "$ghidra_archive" "https://github.com/NationalSecurityAgency/ghidra/releases/download/Ghidra_12.1.4_build/$ghidra_archive"
echo "ddac49f903da9d5bac833e5cc79395098b9c33cfd3279be5f31bd00387d2d4db  $ghidra_archive" > ghidra-selected.sha256
sha256sum --check ghidra-selected.sha256
test -d "$task_base/ghidra_12.1.4_PUBLIC" || unzip -q "$ghidra_archive" -d "$task_base"
npm view rea-agents@6.9.0 name version engines repository dist --json > "$task_base/npm-source.json"
npm install --global --prefix "$task_base/npm" --ignore-scripts --no-audit --no-fund rea-agents@6.9.0
cat > "$task_base/env.sh" <<EOF
export PATH="$task_base/node-$node_version-linux-x64/bin:$task_base/npm/bin:\$PATH"
export GHIDRA_INSTALL_DIR="$task_base/ghidra_12.1.4_PUBLIC"
export JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64
export GHIDRA_HEADLESS_MAXMEM=1024M
export REA_GHIDRA_DECOMPILE_TIMEOUT_SECONDS=45
export REA_ANALYSIS_PROVIDER=ghidra
EOF
. "$task_base/env.sh"
node --version
rea --version
java -version
