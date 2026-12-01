"""Build command submission tests against the real preserved Vulkan backend."""
import json
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, tool, runtime_env, new_run, write_json, sha256
headers=ROOT/"third_party/Vulkan-Headers"
pin=subprocess.check_output(["git","-C",str(headers),"rev-parse","HEAD"],text=True).strip()
if pin!="e3b1eec08173d6b825cd3ac88c885a63b621504a":raise SystemExit("Header pin mismatch")
binary=ROOT/"build/gpu/queue-test.exe";binary.parent.mkdir(parents=True,exist_ok=True)
sources=[ROOT/"gpu"/name for name in ("vulkan_backend.c","guest_bridge.c","command_queue.c","command_queue_test.c")]
argv=[tool("gcc",[]),"-std=c11","-Wall","-Wextra","-Werror","-O2","-I",str(headers/"include"),*(str(p) for p in sources),"-o",str(binary)]
if sys.platform!="win32":argv += ["-ldl"]
subprocess.run(argv,check=True,env=runtime_env(),timeout=60)
run=new_run("gpu-command-queue")
write_json(run/"build.json",{"argv":argv,"headers_commit":pin,"source_sha256":{p.relative_to(ROOT).as_posix():sha256(p) for p in sources},"binary_sha256":sha256(binary)})
result=subprocess.run([str(binary)],capture_output=True,env=runtime_env(),timeout=30)
(run/"stdout.log").write_bytes(result.stdout);(run/"stderr.log").write_bytes(result.stderr)
report={"passed":False,"exit_code":result.returncode}
if not result.returncode:report.update(results=json.loads(result.stdout));report["passed"]=report["results"]["verified"]
write_json(run/"report.json",report); print(json.dumps({"run_dir":str(run),**report},indent=2))
sys.exit(0 if report["passed"] else 1)
