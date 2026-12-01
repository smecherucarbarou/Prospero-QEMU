import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, new_run, runtime_env, sha256, tool, write_json

headers=ROOT/"third_party/Vulkan-Headers"
if subprocess.check_output(["git","-C",str(headers),"rev-parse","HEAD"],text=True).strip()!="e3b1eec08173d6b825cd3ac88c885a63b621504a":
    raise SystemExit("Unexpected headers revision")
binary=ROOT/"build/gpu/guest-bridge-test.exe"
sources=[ROOT/"gpu"/name for name in ("vulkan_backend.c","guest_bridge.c","guest_bridge_test.c")]
argv=[tool("gcc",[]),"-std=c11","-Wall","-Wextra","-Werror","-O2","-I",str(headers/"include"),
      *(str(p) for p in sources),"-o",str(binary)]
if sys.platform!="win32": argv += ["-ldl"]
subprocess.run(argv,check=True,env=runtime_env(),timeout=60)
run=new_run("gpu-guest-bridge")
write_json(run/"build.json",{"argv":argv,"source_sha256":{str(p.relative_to(ROOT)):sha256(p) for p in sources},"binary_sha256":sha256(binary)})
result=subprocess.run([str(binary)],capture_output=True,env=runtime_env(),timeout=30)
(run/"stdout.log").write_bytes(result.stdout);(run/"stderr.log").write_bytes(result.stderr)
report={"passed":False,"exit_code":result.returncode}
if not result.returncode:
    report["results"]=json.loads(result.stdout);report["passed"]=report["results"]["verified"]
write_json(run/"report.json",report)
print(json.dumps({"run_dir":str(run),**report},indent=2))
sys.exit(0 if report["passed"] else 1)
