"""Build from source against pinned official headers; capture real GPU evidence."""
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, new_run, runtime_env, sha256, tool, write_json


def main():
    headers = ROOT / "third_party/Vulkan-Headers"
    expected = "e3b1eec08173d6b825cd3ac88c885a63b621504a"
    head = subprocess.check_output(["git", "-C", str(headers), "rev-parse", "HEAD"], text=True).strip()
    if head != expected:
        raise SystemExit("Unexpected Vulkan-Headers revision")
    compiler = tool("gcc", [])
    output = ROOT / "build/gpu/vulkan-probe.exe"
    output.parent.mkdir(parents=True, exist_ok=True)
    argv = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
            "-I", str(headers / "include"), str(ROOT / "gpu/vulkan_probe.c"), "-o", str(output)]
    if sys.platform != "win32":
        argv += ["-ldl"]
    subprocess.run(argv, check=True, env=runtime_env(), timeout=60)
    run = new_run("vulkan")
    write_json(run / "build.json", {"argv": argv, "headers_commit": head,
               "source_sha256": sha256(ROOT / "gpu/vulkan_probe.c"), "binary_sha256": sha256(output)})
    result = subprocess.run([str(output)], cwd=run, env=runtime_env(), capture_output=True, timeout=20)
    (run / "stdout.log").write_bytes(result.stdout)
    (run / "stderr.log").write_bytes(result.stderr)
    report = {"exit_code": result.returncode, "passed": False}
    if result.returncode == 0:
        report["capabilities"] = json.loads(result.stdout)
        report["passed"] = report["capabilities"]["verified"]
    write_json(run / "report.json", report)
    print(json.dumps({"passed": report["passed"], "run_dir": str(run),
          "device": report.get("capabilities", {}).get("device")}, indent=2))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
