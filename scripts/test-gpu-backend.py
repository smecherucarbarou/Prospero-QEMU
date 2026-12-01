"""Compile and test the real memory backend on the host GPU; no console packets."""
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, new_run, runtime_env, sha256, tool, write_json

headers = ROOT / "third_party/Vulkan-Headers"
head = subprocess.check_output(["git", "-C", str(headers), "rev-parse", "HEAD"], text=True).strip()
if head != "e3b1eec08173d6b825cd3ac88c885a63b621504a":
    raise SystemExit("Unexpected Vulkan-Headers revision")
output = ROOT / "build/gpu/backend-test.exe"
output.parent.mkdir(parents=True, exist_ok=True)
argv = [tool("gcc", []), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        "-I", str(headers / "include"), str(ROOT / "gpu/vulkan_backend.c"),
        str(ROOT / "gpu/backend_test.c"), "-o", str(output)]
if sys.platform != "win32":
    argv += ["-ldl"]
subprocess.run(argv, env=runtime_env(), check=True, timeout=60)
run = new_run("gpu-backend")
write_json(run / "build.json", {"argv": argv, "headers_commit": head,
    "source_hashes": {str(path.relative_to(ROOT)): sha256(path) for path in
        (ROOT / "gpu/backend.h", ROOT / "gpu/vk_dispatch.h", ROOT / "gpu/vulkan_backend.c", ROOT / "gpu/backend_test.c")},
    "binary_sha256": sha256(output)})
result = subprocess.run([str(output)], env=runtime_env(), capture_output=True, timeout=30)
(run / "stdout.log").write_bytes(result.stdout)
(run / "stderr.log").write_bytes(result.stderr)
report = {"passed": False, "exit_code": result.returncode}
if result.returncode == 0:
    report["results"] = json.loads(result.stdout)
    report["passed"] = report["results"]["verified"]
write_json(run / "report.json", report)
print(json.dumps({"passed": report["passed"], "run_dir": str(run), "results": report.get("results")}, indent=2))
sys.exit(0 if report["passed"] else 1)
