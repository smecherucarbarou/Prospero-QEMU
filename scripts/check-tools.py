import json
from pathlib import Path
import platform
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, runtime_env, sha256, tool, write_json

definitions = {
    "git": ("git", [], ["--version"]),
    "python": (sys.executable, [], ["--version"]),
    "gcc": ("gcc", [], ["--version"]),
    "nasm": ("nasm", [], ["-v"]),
    "ninja": ("ninja", [], ["--version"]),
    "stock_qemu": ("qemu-system-x86_64", ["C:/Program Files/qemu/qemu-system-x86_64.exe"], ["--version"]),
}
report = {"platform": platform.platform(), "tools": {}}
for name, (command, candidates, args) in definitions.items():
    try:
        executable = tool(command, candidates)
        output = subprocess.check_output([executable, *args], env=runtime_env(), timeout=10).decode(errors="replace")
        report["tools"][name] = {"path": executable, "version": output.splitlines()[0], "sha256": sha256(executable)}
    except (OSError, subprocess.SubprocessError) as exc:
        report["tools"][name] = {"error": str(exc)}
(ROOT / "evidence").mkdir(exist_ok=True)
write_json(ROOT / "evidence/host-tools.json", report)
print(json.dumps(report, indent=2))
