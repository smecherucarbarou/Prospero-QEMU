"""Launch explicitly supplied/reviewed local binaries, never upstream run.sh.

Hash arguments bind execution to the reviewed inputs. Does not apply patches.
No normal-boot success claim is inferred from a quiet log or elapsed timeout.
"""
import argparse
from pathlib import Path
import sys
import time
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import QemuSession, new_run, qemu_path, sha256, write_json
from ps5lab.kernel_launch import kernel_cpu_argument, snapshot_inputs, validate_input_record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--kernel-sha256", required=True)
    parser.add_argument("--loader", type=Path, required=True)
    parser.add_argument("--loader-sha256", required=True)
    parser.add_argument("--input-record", type=Path, required=True,
                        help="Artifact hashes, provenance, permitted_use and execution_authorized record")
    parser.add_argument("--qemu")
    parser.add_argument("--timeout", type=int, default=60)
    parser.add_argument("--gdb-port", type=int)
    parser.add_argument("--start-paused", action="store_true")
    parser.add_argument("--titania", action="store_true")
    args = parser.parse_args()
    if not 1 <= args.timeout <= 3600:
        parser.error("timeout must be 1..3600 seconds")
    if args.gdb_port is not None and not 1024 <= args.gdb_port <= 65535:
        parser.error("gdb-port must be 1024..65535")
    kernel = args.kernel.resolve(strict=True)
    loader = args.loader.resolve(strict=True)
    for path, digest in ((kernel, args.kernel_sha256), (loader, args.loader_sha256)):
        if sha256(path) != digest.lower():
            parser.error(f"SHA-256 mismatch: {path}")
    if kernel.stat().st_size != 65224704:
        parser.error("This profile requires the audited 65,224,704-byte kernel image")
    with loader.open("rb") as stream:
        header = stream.read(20)
    if header[:6] != b"\x7fELF\x01\x01" or header[18:20] != b"\x03\x00":
        parser.error("Reviewed trampoline must be little-endian ELF32, EM_386")
    try:
        permission = validate_input_record(args.input_record, {'kernel': kernel, 'loader': loader})
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
    run = new_run("kernel-research")
    hashes = {'kernel': args.kernel_sha256.lower(), 'loader': args.loader_sha256.lower()}
    snapshots = snapshot_inputs({'kernel': kernel, 'loader': loader}, hashes, run)
    write_json(run/'input-record.json', permission)
    argv = ["-machine", "pc-i440fx-11.0", "-accel", "tcg,thread=single", "-cpu", kernel_cpu_argument(),
            "-m", "2048", "-smp", "8", "-kernel", snapshots['loader'], "-initrd", snapshots['kernel'],
            "-display", "none", "-nic", "none", "-monitor", "none", "-serial", "file:serial.log",
            "-chardev", "file,id=dbg,path=debugcon.log", "-device", "isa-debugcon,iobase=0x402,chardev=dbg",
            "-d", "int,cpu_reset,guest_errors,unimp", "-D", "qemu-trace.log", "-no-reboot", "-S"]
    if args.titania:
        argv += ["-chardev", "file,id=tx,path=titania.log", "-device", "ps5-titania-uart,chardev=tx"]
    if args.gdb_port:
        argv += ["-gdb", f"tcp:127.0.0.1:{args.gdb_port}"]
    report = {"full_boot_verified": False, "kernel_sha256": args.kernel_sha256,
              "loader_sha256": args.loader_sha256, "halt_reason": None,
              "input_record_sha256": sha256(args.input_record), "private_snapshots": snapshots,
              "cpu_policy": kernel_cpu_argument(), "permitted_use_recorded": True}
    start = time.monotonic()
    try:
        with QemuSession(qemu_path(args.qemu), run, argv) as session:
            if not args.start_paused:
                session.qmp("cont")
            while session.proc.poll() is None:
                elapsed = time.monotonic() - start
                trace = run / "qemu-trace.log"
                if elapsed > args.timeout:
                    report["halt_reason"] = "wall-clock limit"
                    break
                if trace.exists() and trace.stat().st_size > 32 * 1024 * 1024:
                    report["halt_reason"] = "32 MiB trace limit"
                    break
                time.sleep(0.1)
            if session.proc.poll() is None:
                session.qmp("stop")
                report["last_status"] = session.qmp("query-status")
                report["registers"] = session.qmp("human-monitor-command", {"command-line": "info registers -a"})
                report["lapic"] = session.qmp("human-monitor-command", {"command-line": "info lapic"})
            else:
                report["halt_reason"] = "qemu exited"
                report["exit_code"] = session.proc.returncode
    except Exception as exc:
        report["error"] = str(exc)
    finally:
        report["elapsed_wall_seconds"] = round(time.monotonic() - start, 3)
        write_json(run / "report.json", report)
    print(run)
    return 1 if "error" in report else 0


if __name__ == "__main__":
    sys.exit(main())
