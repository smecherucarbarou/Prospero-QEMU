"""Archive only final synthetic/native tests; never include external guest payloads."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json


def main():
    output=ROOT/"evidence/phase4";output.mkdir(parents=True,exist_ok=True)
    binary_hash=sha256(ROOT/"build/qemu/qemu-system-x86_64.exe")
    selected={}
    def archive(label,directory):
        directory=Path(directory).resolve()
        if not directory.is_relative_to(ROOT/"runs"):raise SystemExit("Evidence must come from owned runs")
        report=json.loads((directory/"report.json").read_text())
        if report.get("software_origin","synthetic")!="synthetic" or report.get("sony_execution_verified",False):
            raise SystemExit("External software execution is outside this archive's scope")
        if "qemu_version" in report:
            launch=json.loads((directory/"launch.json").read_text())
            if launch["qemu_sha256"]!=binary_hash:raise SystemExit("Run used a different QEMU binary")
        target=output/label;target.mkdir(parents=True,exist_ok=True)
        for source in directory.iterdir():
            if source.is_file() and source.suffix in (".json",".log"):
                shutil.copyfile(source,target/source.name)
        selected[label]={"source_run":str(directory),"files":{p.name:sha256(p) for p in target.iterdir() if p.is_file()}}
    suite=json.loads((ROOT/"build/phase3-boot-suite.json").read_text())
    if not suite["passed"] or not suite["repeat_fault_fingerprint_equal"] or suite["sony_kernel_executed"]:
        raise SystemExit("Synthetic boot suite not passing")
    for case in suite["cases"]:archive("boot/"+case["case"],case["run_dir"])
    archive("boot/repeated-fault",suite["repeat_run"])
    shutil.copyfile(ROOT/"build/phase3-boot-suite.json",output/"boot-suite.json")
    log=(ROOT/"build/phase4-all.log").read_text(encoding="utf-8")
    match=re.search(r"Ran (\d+) tests in",log)
    if not match or "\nOK\n" not in log or "FAILED" in log or "skipped=" in log:
        raise SystemExit("Unskipped passing regression log missing")
    decoder=json.JSONDecoder()
    for offset in re.finditer(r"(?m)^\{",log):
        try:item=decoder.raw_decode(log[offset.start():])[0]
        except json.JSONDecodeError:continue
        if "run_dir" in item and any(key in item for key in ("result","results","device")):
            directory=Path(item["run_dir"])
            archive("regression/"+directory.name.split("Z-",1)[-1],directory)
    for name in ("phase4-before.log","phase4-all.log","phase4-qemu-build.log","phase4-synthetic-memory.log"):
        shutil.copyfile(ROOT/"build"/name,output/name)
    controller=output/"controller";controller.mkdir(exist_ok=True)
    shutil.copyfile(ROOT/"build/phase4/controller-evidence.json",controller/"assessment.json")
    for name in ("report.json","events.jsonl"):
        shutil.copyfile(ROOT/"evidence/iteration-002/controller-physical"/name,controller/name)
    stable=ROOT/"build/stable-613b0e8/qemu-system-x86_64.exe"
    stable_hash=sha256(stable)
    if stable_hash!="6f8766de606b8e6434cef2016753be1ffddbd5c24c82557cdd546dfc0b312e70":
        raise SystemExit("Preserved stable binary changed")
    main_hash=subprocess.check_output(["git","rev-parse","main"],cwd=ROOT,text=True).strip()
    if not main_hash.startswith("613b0e8"):raise SystemExit("Stable main changed")
    suffixes={".py",".c",".h",".asm",".ps1",".sh",".json",".patch",".fragment"}
    sources=[p for folder in ("ps5lab","gpu","guest","qemu-overlay","configs","scripts","tests")
             for p in (ROOT/folder).rglob("*") if p.is_file() and p.suffix in suffixes]
    manifest={"base_commit":"4b39b84e77ddfa95c6a3060099927ea989366278","branch":"experimental/phase3-boot",
        "scope":"Independently authored guests, synthetic pixels, offline saved input evidence",
        "unit_and_integration_tests_passed":int(match[1]),"boot_expectations_met":len(suite["cases"]),
        "repeat_fault_fingerprint_equal":suite["repeat_fault_fingerprint_equal"],"qemu_sha256":binary_hash,
        "stable_main":main_hash,"stable_qemu_sha256":stable_hash,
        "source_sha256":{p.relative_to(ROOT).as_posix():sha256(p) for p in sources},
        "pins":json.loads((ROOT/"tools.lock.json").read_text()),"selected_runs":selected,
        "current_suite_launches_proprietary_images":False,"new_physical_controller_poll":False,
        "binary_payloads_archived":False,"ps5_graphics_compatibility_verified":False}
    write_json(output/"manifest.json",manifest)
    print(json.dumps({"evidence":str(output),"regressions":int(match[1]),"synthetic_boot_cases":len(suite["cases"]),
                      "qemu_sha256":binary_hash},indent=2))


if __name__=="__main__":main()
