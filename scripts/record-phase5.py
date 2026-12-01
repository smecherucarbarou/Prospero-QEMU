"""Archive synthetic graphics evidence, including independently observed SDL output."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,sha256,write_json

def main():
    output=ROOT/"evidence/phase5";output.mkdir(parents=True,exist_ok=True)
    qemu=ROOT/"build/qemu-display/qemu-system-x86_64.exe";binary_hash=sha256(qemu)
    selected={}
    def archive(label,directory):
        directory=Path(directory).resolve()
        if not directory.is_relative_to(ROOT/"runs"):raise SystemExit("Expected an owned experiment directory")
        report=json.loads((directory/"report.json").read_text())
        if report.get("software_origin","synthetic")!="synthetic" or report.get("sony_execution_verified",False):
            raise SystemExit("Only synthetic guests may enter this evidence archive")
        if "qemu_version" in report:
            launch=json.loads((directory/"launch.json").read_text())
            if launch["qemu_sha256"]!=binary_hash:raise SystemExit("Stale QEMU executable evidence")
        target=output/label;target.mkdir(parents=True,exist_ok=True)
        for source in directory.iterdir():
            if source.is_file() and source.suffix in (".json",".log",".png",".jpg"):
                shutil.copyfile(source,target/source.name)
        selected[label]={"source_run":str(directory),"files":{p.name:sha256(p) for p in target.iterdir() if p.is_file()}}
    log=(ROOT/"build/phase5-all.log").read_text(encoding="utf-8")
    match=re.search(r"Ran (\d+) tests in",log)
    if not match or "\nOK\n" not in log or "FAILED" in log or "skipped=" in log:
        raise SystemExit("Passing unskipped regression log missing")
    decoder=json.JSONDecoder();passive=None
    for offset in re.finditer(r"(?m)^\{",log):
        try:item=decoder.raw_decode(log[offset.start():])[0]
        except json.JSONDecodeError:continue
        if "run_dir" not in item:continue
        directory=Path(item["run_dir"])
        if any(key in item for key in ("result","results","device")):
            archive("regression/"+directory.name.split("Z-",1)[-1],directory)
        if item.get("physical_polled") is False and "xinput_binding" in item:passive=directory
    boot=json.loads((ROOT/"build/phase3-boot-suite.json").read_text())
    if not boot["passed"] or boot["sony_kernel_executed"]:raise SystemExit("Synthetic boot regression failure")
    for case in boot["cases"]:archive("boot/"+case["case"],case["run_dir"])
    archive("boot/repeat",boot["repeat_run"])
    graphics=json.loads((ROOT/"build/graphics-suite.json").read_text())
    if not graphics["passed"]:raise SystemExit("Graphics checks did not pass")
    for index,case in enumerate(graphics["cases"]):archive("graphics/case-"+str(index+1),case["run_dir"])
    window=json.loads((ROOT/"build/phase5-window-verification.log").read_text())
    run=Path(window["run_dir"])
    if not (window["window_visually_verified"] and window["guest_pixels_visible"]
            and sha256(run/"report.json")==window["automated_report_sha256"]
            and sha256(run/window["screenshot_file"])==window["screenshot_sha256"]):
        raise SystemExit("Independent window evidence does not match the observed run")
    archive("window",run)
    if passive is None:raise SystemExit("Passive Windows controller report missing")
    archive("controller-passive",passive)
    for source,name in (("build/graphics-suite.json","graphics-suite.json"),
        ("build/phase3-boot-suite.json","boot-suite.json"),
        ("build/reference-comparison.json","reference-comparison.json"),
        ("build/gpu/framebuffer-build.json","framebuffer-vulkan-build.json"),
        ("build/phase5-all.log","tests.log"),("build/phase5-before.log","initial-baseline.log"),
        ("build/phase5-display-build.log","display-build-initial.log"),
        ("build/phase5-display-resume.log","display-build-resumed.log"),
        ("build/phase5-display-dependencies.log","display-dependencies.log")):
        shutil.copyfile(ROOT/source,output/name)
    previous=json.loads((ROOT/"evidence/phase4/manifest.json").read_text())
    if sha256(ROOT/"build/qemu/qemu-system-x86_64.exe")!=previous["qemu_sha256"]:
        raise SystemExit("Previous headless binary changed")
    main_sha=subprocess.check_output(["git","rev-parse","main"],cwd=ROOT,text=True).strip()
    if not main_sha.startswith("613b0e8"):raise SystemExit("Stable main changed")
    suffixes={".py",".c",".h",".asm",".ps1",".sh",".json",".patch",".fragment"}
    sources=[p for folder in ("ps5lab","gpu","guest","qemu-overlay","configs","scripts","tests")
             for p in (ROOT/folder).rglob("*") if p.is_file() and p.suffix in suffixes]
    manifest={"base_commit":"08cb86fac1215263c59204670730f373b51bda6a","branch":"experimental/phase3-boot",
        "qemu_display_sha256":binary_hash,"headless_binary_preserved_sha256":previous["qemu_sha256"],"stable_main":main_sha,
        "regressions_passed":int(match[1]),"synthetic_boot_expectations_met":len(boot["cases"]),
        "graphics_cases_passed":len(graphics["cases"]),"window_visually_verified":True,
        "guest_pixels_visible":True,"vulkan_scope":"Final guest frames uploaded/read back; presentation is SDL/pixman",
        "new_controller_physical_poll":False,"ps5_graphics_compatibility_verified":False,
        "source_sha256":{p.relative_to(ROOT).as_posix():sha256(p) for p in sources},"selected_runs":selected,
        "pins":json.loads((ROOT/"tools.lock.json").read_text()),"executable_or_kernel_binaries_archived":False}
    write_json(output/"manifest.json",manifest)
    print(json.dumps({"evidence":str(output),"regressions":int(match[1]),"graphics_cases":len(graphics["cases"]),
        "window_visually_verified":True,"qemu_display_sha256":binary_hash},indent=2))

if __name__=="__main__":main()
