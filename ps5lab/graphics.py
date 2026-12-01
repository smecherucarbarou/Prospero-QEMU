"""Synthetic guest -> documented bochs-display -> QMP/SDL pixel verification."""
from dataclasses import asdict
import json
from pathlib import Path
import shutil
import subprocess
import time
from .boot import validate_profile, validate_images
from .graphics_contract import GraphicsMode, descriptor, bgrx_to_rgb, fnv1a, read_ppm, write_png, GLYPHS, BAR_COLORS
from .harness import ROOT, QemuSession, tool, runtime_env, new_run, sha256, write_json
from .trace import analyze_trace


def build_graphics(mode,output):
    output=Path(output).resolve();output.mkdir(parents=True,exist_ok=True)
    profile=validate_profile(json.loads((ROOT/"configs/boot/lab-dmap.json").read_text()))
    m=profile["memory"]
    constants={key.upper():int(value) for key,value in m.items()}
    constants.update(DMAP_PML4=(m["dmap_base"]>>39)&511,DMAP_PDPT=(m["dmap_base"]>>30)&511,
        KERNEL_BYTES=0,FB_WIDTH=mode.width,FB_HEIGHT=mode.height,FB_VIRTUAL_WIDTH=mode.virtual_width,
        FB_STRIDE=mode.stride,FB_BYTES=mode.frame_bytes)
    def include():
        (output/"layout.inc").write_text("".join(f"{k} equ {v:#x}\n" for k,v in constants.items()),encoding="utf-8")
    font=[value for code in range(32,96) for value in GLYPHS.get(chr(code),GLYPHS[" "])]
    label=f"{mode.width} X {mode.height} / BGRX8888 / STRIDE {mode.stride}"
    (output/"font.inc").write_text("font_data: db "+",".join(map(str,font))+f"\nmode_label: db '{label}',0\n",encoding="utf-8")
    include();commands=[]
    nasm=tool("nasm",[])
    for source,name in ((ROOT/"guest/graphics/framebuffer.asm","kernel"),(ROOT/"guest/boot/loader.asm","loader")):
        argv=[nasm,"-Werror","-f","bin","-I",output.as_posix()+"/",str(source),"-o",str(output/f"{name}.bin")]
        subprocess.run(argv,check=True);commands.append(argv)
        if name=="kernel":constants["KERNEL_BYTES"]=(output/"kernel.bin").stat().st_size;include()
    manifest={"contract":profile["contract"]}
    for name in ("loader","kernel"):
        path=output/f"{name}.bin"
        manifest[name]={"path":str(path),"bytes":path.stat().st_size,"sha256":sha256(path),
            "provenance":"independently authored ps5lab synthetic graphics source"}
    write_json(output/"images.json",manifest);validate_images(profile,output/"images.json")
    write_json(output/"build.json",{"commands":commands,"mode":asdict(mode),"source_sha256":{
        str(p.relative_to(ROOT)):sha256(p) for p in (ROOT/"guest/graphics/framebuffer.asm",ROOT/"guest/boot/loader.asm",
        ROOT/"ps5lab/graphics.py",ROOT/"ps5lab/graphics_contract.py")},"font_sha256":sha256(output/"font.inc")})
    return profile,manifest


def verify_frame(raw,mode,stage):
    rgb=bgrx_to_rgb(raw,mode)
    def pixel(x,y):return tuple(rgb[(y*mode.width+x)*3:(y*mode.width+x+1)*3])
    for index,color in enumerate(BAR_COLORS):
        actual=pixel(32+index*((mode.width-64)//8)+(mode.width-64)//16,mode.height-52)
        if actual!=((color>>16)&255,(color>>8)&255,color&255):raise ValueError("Primary color/pixel channel contract failed")
    for index,y in enumerate((144,200,256),1):
        expected=(0x3d,0xdd,0x99) if index<=stage else (0x4b,0x5b,0x70)
        if pixel(55,y+20)!=expected:raise ValueError("Initialization progress pixels differ from published stage")
    if mode.virtual_width>mode.width:
        sentinel=b"\xff\x00\xff\x00"*(mode.virtual_width-mode.width)
        if any(raw[y*mode.stride+mode.width*4:(y+1)*mode.stride]!=sentinel for y in range(mode.height)):
            raise ValueError("Stride padding was overwritten")
    return rgb


def run_graphics(mode=GraphicsMode(),display="none",qemu=None,attach=True,hold_seconds=0,vulkan=True):
    if display not in ("none","sdl") or not 0<=hold_seconds<=600:raise ValueError("Invalid display/hold bounds")
    qemu=Path(qemu or ROOT/"build/qemu-display/qemu-system-x86_64.exe").resolve(strict=True)
    output=ROOT/f"build/graphics/{mode.width}x{mode.height}-{mode.virtual_width}"
    profile,manifest=build_graphics(mode,output)
    run=new_run(f"graphics-{mode.width}x{mode.height}-{display}"+ ("" if attach else "-no-device"))
    for name in ("loader","kernel"):
        shutil.copyfile(manifest[name]["path"],run/f"{name}.bin")
        if sha256(run/f"{name}.bin")!=manifest[name]["sha256"]:raise ValueError("Private graphics snapshot hash mismatch")
    for name in ("images.json","build.json","layout.inc","font.inc"):shutil.copyfile(output/name,run/name)
    write_json(run/"mode.json",asdict(mode))
    argv=["-name","PS5LAB Framebuffer","-machine","pc-i440fx-11.0","-accel","tcg,thread=single",
        "-cpu","EPYC,x-ps5lab-tsc-msr=on,x-ps5lab-strict-msr=on","-m","768","-smp","1",
        "-nodefaults","-nic","none","-display","none" if display=="none" else "sdl,gl=off",
        "-serial","file:serial.log","-monitor","none","-chardev","file,id=dbg,path=debugcon.log",
        "-device","isa-debugcon,iobase=0x402,chardev=dbg","-device","isa-debug-exit,iobase=0xf4,iosize=4",
        "-kernel",str(run/"loader.bin"),"-initrd",str(run/"kernel.bin"),"-no-reboot",
        "-d","int,cpu_reset,guest_errors,unimp","-D","qemu-trace.log","-S"]
    if attach:argv += ["-device","bochs-display,id=graphics,vgamem=16M,romfile="]
    address=profile["memory"]["info_phys"]+0x100
    report={"passed":False,"software_origin":"synthetic","display_backend":display,"frames":[],
        "window_visually_verified":False,"vulkan_presentation":False,"ps5_graphics_compatible":False}
    def read(session,addr,size):
        return bytes.fromhex(session.qtest(f"read 0x{addr:x} {size}").removeprefix("0x"))
    try:
        with QemuSession(str(qemu),run,argv,qtest=True) as session:
            report["qemu_version"]=session.greeting;report["pid"]=session.proc.pid
            report["pci"]=session.qmp("query-pci")
            session.qmp("cont")
            for stage in (1,2,3):
                deadline=time.monotonic()+20
                while True:
                    if session.proc.poll() is not None:break
                    try: data=read(session,address,64)
                    except (RuntimeError,OSError):
                        session.proc.wait(timeout=1);break
                    if data[:8]==b"P5GFX001" and int.from_bytes(data[12:16],"little")==stage:break
                    if time.monotonic()>deadline:raise TimeoutError(f"Guest did not publish frame {stage}")
                    time.sleep(.01)
                if session.proc.poll() is not None:
                    if not attach:break
                    raise RuntimeError("Guest exited before frame completion")
                session.qmp("stop")
                d=descriptor(read(session,address,64))
                if (d["width"],d["height"],d["stride"],d["bpp"],d["format"],d["frame_bytes"],d["error"])!=(
                    mode.width,mode.height,mode.stride,32,1,mode.frame_bytes,0):raise ValueError("Mailbox mode/format contract differs")
                if not d["framebuffer_phys"] or d["framebuffer_phys"]+d["frame_bytes"]>2**32:raise ValueError("Framebuffer physical bounds")
                raw_path=run/f"stage-{stage}.bgrx"
                session.qmp("pmemsave",{"val":d["framebuffer_phys"],"size":mode.frame_bytes,"filename":str(raw_path)})
                raw=raw_path.read_bytes();rgb=verify_frame(raw,mode,stage)
                if fnv1a(raw)!=d["checksum"]:raise ValueError("Guest checksum differs from physical framebuffer")
                ppm=run/f"stage-{stage}.ppm"
                session.qmp("screendump",{"filename":str(ppm)})
                w,h,pixels=read_ppm(ppm)
                if (w,h,pixels)!=(mode.width,mode.height,rgb):raise ValueError("QEMU scanout differs from guest framebuffer pixels")
                write_png(run/f"stage-{stage}.png",w,h,pixels)
                # The guest must retain the published frame while ACK is withheld.
                session.qmp("cont");time.sleep(.04);session.qmp("stop")
                stable=descriptor(read(session,address,64))
                if stable["sequence"]!=stage or stable["checksum"]!=d["checksum"]:raise ValueError("Frame changed before host acknowledgement")
                report["frames"].append({"stage":stage,"descriptor":d,"framebuffer_sha256":sha256(raw_path),
                    "scanout_sha256":sha256(ppm),"png_sha256":sha256(run/f"stage-{stage}.png"),
                    "raw_scanout_pixels_equal":True,"guest_checksum_equal":True,"held_until_ack":True})
                if stage==3 and vulkan:
                    verify=ROOT/"build/gpu/framebuffer-verify.exe"
                    result=subprocess.run([str(verify),str(raw_path),str(mode.width),str(mode.height),str(mode.stride),str(run/"vulkan-readback.rgba")],
                        capture_output=True,env=runtime_env(),timeout=30)
                    (run/"vulkan-stdout.log").write_bytes(result.stdout);(run/"vulkan-stderr.log").write_bytes(result.stderr)
                    if result.returncode:raise RuntimeError("Vulkan framebuffer transfer verification failed")
                    report["vulkan_guest_frame"]=json.loads(result.stdout)
                    rgba=(run/"vulkan-readback.rgba").read_bytes()
                    expected=bytearray(w*h*4);expected[0::4]=rgb[0::3];expected[1::4]=rgb[1::3];expected[2::4]=rgb[2::3];expected[3::4]=b"\xff"*(w*h)
                    if rgba!=expected:raise ValueError("Vulkan RGBA readback differs from guest visible pixels")
                session.qtest(f"writel 0x{address+16:x} {stage}")
                session.qmp("cont")
            if attach:
                deadline=time.monotonic()+3
                while "GFX:COMPLETE synthetic-only" not in (run/"debugcon.log").read_text(errors="replace"):
                    if time.monotonic()>deadline:raise TimeoutError("Guest did not acknowledge final presentation")
                    time.sleep(.01)
                report["registers"]=session.qmp("human-monitor-command",{"command-line":"info registers"})
                print(json.dumps({"run_dir":str(run),"frames_ready":3,"pid":session.proc.pid,"display":display}),flush=True)
                until=time.monotonic()+hold_seconds
                while time.monotonic()<until and session.proc.poll() is None and not (run/"stop-request").exists():time.sleep(.1)
            report["exit_code_before_cleanup"]=session.proc.poll()
    except Exception as exc:report["error"]=f"{type(exc).__name__}: {exc}"
    debug=(run/"debugcon.log").read_text(errors="replace") if (run/"debugcon.log").exists() else ""
    serial=(run/"serial.log").read_text(errors="replace") if (run/"serial.log").exists() else ""
    trace=(run/"qemu-trace.log").read_text(errors="replace") if (run/"qemu-trace.log").exists() else ""
    report["diagnostics"]=analyze_trace(trace)
    report["serial_matches_guest_debug"]=serial==debug[debug.find("GFX:entry64\n"):]
    if attach:
        report["passed"]=(not report.get("error") and len(report["frames"])==3 and report["serial_matches_guest_debug"]
            and "GFX:COMPLETE synthetic-only" in debug and "HLT=1" in report.get("registers","")
            and len({f["framebuffer_sha256"] for f in report["frames"]})==3
            and not report["diagnostics"]["triple_fault"] and not report["diagnostics"]["exception_transition_count"])
    else:
        report["expected_missing_device_failure_verified"]=(report.get("exit_code_before_cleanup")==35 and not report["frames"]
            and "GFX:FAIL reason=pci-display-missing" in debug and report["serial_matches_guest_debug"])
        report["passed"]=report["expected_missing_device_failure_verified"] and not report.get("error")
    report["artifact_sha256"]={p.name:sha256(p) for p in run.iterdir() if p.is_file()}
    write_json(run/"report.json",report)
    print(json.dumps({"run_dir":str(run),"passed":report["passed"],"error":report.get("error")},indent=2),flush=True)
    return report,run
