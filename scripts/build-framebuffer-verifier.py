"""Compile the optional host Vulkan consumer of guest framebuffer snapshots."""
from pathlib import Path
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,tool,runtime_env,write_json,sha256
headers=ROOT/"third_party/Vulkan-Headers"
pin=subprocess.check_output(["git","-C",str(headers),"rev-parse","HEAD"],text=True).strip()
if pin!="e3b1eec08173d6b825cd3ac88c885a63b621504a":raise SystemExit("Vulkan header pin mismatch")
binary=ROOT/"build/gpu/framebuffer-verify.exe";binary.parent.mkdir(parents=True,exist_ok=True)
sources=[ROOT/"gpu/vulkan_backend.c",ROOT/"gpu/framebuffer_verify.c"]
argv=[tool("gcc",[]),"-std=c11","-Wall","-Wextra","-Werror","-O2","-I",str(headers/"include"),*(str(p) for p in sources),"-o",str(binary)]
if sys.platform!="win32":argv += ["-ldl"]
subprocess.run(argv,check=True,env=runtime_env(),timeout=60)
write_json(ROOT/"build/gpu/framebuffer-build.json",{"argv":argv,"headers_commit":pin,"binary_sha256":sha256(binary),
    "source_sha256":{str(p.relative_to(ROOT)):sha256(p) for p in sources}})
print(binary)
