"""Bounded QEMU processes with loopback-only QMP/qtest and evidence files."""
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import time
from .artifacts import copy_stream, gzip_stream, stream_tail, atomic_output

ROOT = Path(__file__).resolve().parents[1]


def sha256(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write_json(path, value):
    with atomic_output(path, 'w', encoding='utf-8') as (stream, _):
        json.dump(value,stream,indent=2)
        stream.write("\n")


def tool(name, candidates=()):
    found = shutil.which(name)
    if found:
        return str(Path(found).resolve())
    for directory in filter(None, os.environ.get('PS5LAB_TOOL_DIRS', '').split(os.pathsep)):
        for suffix in ('', '.exe'):
            hit = Path(directory) / (name + suffix)
            if hit.is_file():
                return str(hit.resolve())
    for candidate in candidates:
        if Path(candidate).is_file():
            return str(Path(candidate).resolve())
    raise FileNotFoundError(f"Missing {name}; install the documented prerequisites")


def qemu_path(explicit=None):
    if explicit:
        if not Path(explicit).is_file():
            raise FileNotFoundError(explicit)
        return str(Path(explicit).resolve())
    return tool("qemu-system-x86_64", [
        ROOT / "build/qemu/qemu-system-x86_64.exe",
        ROOT / "build/qemu/qemu-system-x86_64",
        Path("C:/Program Files/qemu/qemu-system-x86_64.exe"),
    ])


def runtime_env():
    env = os.environ.copy()
    if os.name == "nt":
        env["PATH"] = os.environ.get('MSYS2_ROOT', 'C:/msys64').replace('/', '\\') + '\\ucrt64\\bin;' + env.get("PATH", "")
    return env


def firmware_path(explicit=None):
    candidates = [explicit] if explicit else [
        "C:/Program Files/qemu/share", "/usr/share/qemu", "/usr/share/seabios",
        ROOT / "third_party/qemu/pc-bios",
    ]
    for candidate in candidates:
        if candidate and (Path(candidate) / "bios-256k.bin").is_file():
            return str(Path(candidate).resolve())
    raise FileNotFoundError("Pass --firmware-dir containing bios-256k.bin")


def new_run(label):
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    path = ROOT / "runs" / (stamp + "-" + label)
    path.mkdir(parents=True)
    return path


class QmpEvents:
    """Keep every QMP message in order without retaining the event backlog."""

    def __init__(self, path):
        self.path = Path(path)
        self.stream = None
        self.count = 0
        self.closed = False

    def append(self, item):
        if self.closed:
            raise RuntimeError('QMP event journal is closed')
        if self.stream is None:
            self.stream = self.path.open('x', encoding='utf-8')
        self.stream.write(json.dumps(item, separators=(',', ':')) + '\n')
        self.count += 1

    def __len__(self):
        return self.count

    def __iter__(self):
        if self.stream is not None:
            self.stream.flush()
        if self.count:
            with self.path.open(encoding='utf-8') as source:
                for _ in range(self.count):
                    yield json.loads(next(source))

    def write_json(self, path):
        if self.stream is not None:
            self.stream.close()
            self.stream = None
        self.closed = True
        with atomic_output(path, 'w', encoding='utf-8') as (output, _):
            output.write('[\n' if self.count else '[]\n')
            for index, item in enumerate(self):
                if index:
                    output.write(',\n')
                output.write('\n'.join('  ' + line for line in json.dumps(item, indent=2).splitlines()))
            if self.count:
                output.write('\n]\n')


class QemuSession:
    """Own only the child we create; close it even on failed assertions."""

    def __init__(self, qemu, run_dir, args, qtest=False, firmware=None):
        self.run_dir = Path(run_dir)
        self.run_dir.mkdir(parents=True, exist_ok=True)
        self.events = QmpEvents(self.run_dir / 'qmp-events.jsonl')
        self.listeners = {}
        self.sockets = {}
        self.streams = {}
        self.transcript = []
        self.proc = None
        self.files = []
        self.argv = [qemu, "-L", firmware_path(firmware), *args]
        for name in (["qmp", "qtest"] if qtest else ["qmp"]):
            listener = socket.socket()
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            listener.settimeout(0.2)
            port = listener.getsockname()[1]
            self.listeners[name] = listener
            self.argv += ["-" + name, f"tcp:127.0.0.1:{port}"]

    def __enter__(self):
        write_json(self.run_dir / "launch.json", {
            "argv": self.argv, "qemu_sha256": sha256(self.argv[0]),
            "firmware_sha256": sha256(Path(self.argv[2]) / "bios-256k.bin"),
        })
        try:
            for name in ("stdout.log", "stderr.log"):
                self.files.append((self.run_dir / name).open("wb"))
            self.proc = subprocess.Popen(self.argv, cwd=self.run_dir, env=runtime_env(),
                                         stdout=self.files[0], stderr=self.files[1])
            for name, listener in self.listeners.items():
                deadline = time.monotonic() + 15
                while True:
                    try:
                        conn, _ = listener.accept()
                        break
                    except socket.timeout:
                        if self.proc.poll() is not None:
                            raise RuntimeError(f"QEMU exited during {name} startup: {self.proc.returncode}; see stderr.log")
                        if time.monotonic() > deadline:
                            raise TimeoutError(f"QEMU {name} connection exceeded 15s")
                conn.settimeout(10)
                self.sockets[name] = conn
                self.streams[name] = conn.makefile("rb")
            self.greeting = self._qmp_read()
            self.qmp("qmp_capabilities")
            return self
        except BaseException:
            self.close()
            raise

    def _qmp_read(self):
        line = self.streams["qmp"].readline()
        if not line:
            raise RuntimeError("QMP disconnected")
        item = json.loads(line)
        self.events.append(item)
        return item

    def qmp(self, command, arguments=None):
        payload = {"execute": command}
        if arguments is not None:
            payload["arguments"] = arguments
        self.sockets["qmp"].sendall(json.dumps(payload).encode() + b"\n")
        while True:
            item = self._qmp_read()
            if "error" in item:
                raise RuntimeError(f"QMP {command}: {item['error']}")
            if "return" in item:
                return item["return"]

    def qtest(self, command):
        self.transcript.append("> " + command)
        self.sockets["qtest"].sendall(command.encode() + b"\n")
        while True:
            line = self.streams["qtest"].readline().decode().strip()
            if not line:
                raise RuntimeError("qtest disconnected")
            self.transcript.append("< " + line)
            if line.startswith("IRQ "):
                continue
            if not (line == "OK" or line.startswith("OK ")):
                raise RuntimeError(f"qtest {command}: {line}")
            return line[2:].strip()

    def close(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        for stream in self.streams.values():
            stream.close()
        for conn in self.sockets.values():
            conn.close()
        for listener in self.listeners.values():
            listener.close()
        for output in self.files:
            output.close()
        self.events.write_json(self.run_dir / "qmp.json")
        (self.run_dir / "qtest.log").write_text("\n".join(self.transcript) + "\n", encoding="utf-8")

    def __exit__(self, *exc):
        self.close()


def build_guest(titania=False, ioapic=False):
    nasm = tool("nasm", [])
    output = ROOT / "build/guest" / ("ioapic.bin" if ioapic else "titania.bin" if titania else "baseline.bin")
    output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([nasm, "-Werror", "-f", "bin", f"-DTITANIA={int(titania)}", f"-DIOAPIC_TEST={int(ioapic)}",
                    str(ROOT / "guest/probe.asm"), "-o", str(output)], check=True)
    return output


def run_guest(qemu=None, titania=False, timeout=30, firmware=None, attach_device=True,
              ioapic=False, attach_irq_device=True):
    qemu = qemu_path(qemu)
    guest = build_guest(titania, ioapic)
    config = json.loads((ROOT / "configs/synthetic.json").read_text())
    negative_control = titania and not attach_device
    irq_negative = ioapic and not attach_irq_device
    run = new_run("ioapic-negative-control" if irq_negative else "ioapic" if ioapic else
                  "negative-control" if negative_control else "titania" if titania else "baseline")
    args = ["-machine", config["machine"], "-accel", config["accel"],
            "-cpu", config["cpu"], "-m", str(config["memory_mib"]),
            "-smp", str(config["cpus"]), "-icount", config["icount"],
            "-nodefaults", "-nic", "none", "-display", "none", "-monitor", "none",
            "-serial", "file:serial.log", "-chardev", "file,id=dbg,path=debugcon.log",
            "-device", "isa-debugcon,iobase=0x402,chardev=dbg",
            "-device", "isa-debug-exit,iobase=0xf4,iosize=4",
            "-d", "int,cpu_reset,guest_errors,unimp", "-D", "qemu-trace.log",
            "-no-reboot", "-kernel", str(guest), "-S"]
    if titania and attach_device:
        args += ["-chardev", "file,id=tx,path=titania.log", "-device", "ps5-titania-uart,chardev=tx"]
    if ioapic and attach_irq_device:
        args += ["-device", "ps5lab-irq-timer,irq=10"]
    report = {"profile": config, "titania_guest": titania,
              "device_attached": titania and attach_device, "ioapic_guest": ioapic,
              "irq_device_attached": ioapic and attach_irq_device,
              "guest_sha256": sha256(guest), "passed": False,
              "evidence_scope": "synthetic guest only; no Sony kernel executed"}
    report["source_hashes"] = {str(path.relative_to(ROOT)): sha256(path) for path in (
        ROOT / "guest/probe.asm", ROOT / "configs/synthetic.json",
        ROOT / "ps5lab/harness.py", ROOT / "qemu-overlay/hw/char/ps5-titania-uart.c",
        ROOT / "qemu-overlay/hw/misc/ps5lab-irq-timer.c")}
    start = time.monotonic()
    try:
        with QemuSession(qemu, run, args, firmware=firmware) as session:
            report["qemu_version"] = session.greeting
            report["cpus"] = session.qmp("query-cpus-fast")
            report["memory"] = session.qmp("query-memory-size-summary")
            report["mtree"] = session.qmp("human-monitor-command", {"command-line": "info mtree"})
            session.qmp("cont")
            while session.proc.poll() is None:
                if time.monotonic() - start > timeout:
                    raise TimeoutError(f"Guest exceeded {timeout}s wall-clock limit")
                trace = run / "qemu-trace.log"
                if trace.exists() and trace.stat().st_size > 16 * 1024 * 1024:
                    raise RuntimeError("Trace exceeded 16 MiB limit")
                time.sleep(0.02)
            report["exit_code"] = session.proc.returncode
        debug = (run / "debugcon.log").read_text(errors="replace")
        serial = (run / "serial.log").read_text(errors="replace")
        milestones = ["multiboot32", "long-mode64", "ram-ok", "lapic-mmio-ok",
                      "ioapic-mmio-ok", "hpet-advancing", "lapic-irq-delivered", "PASS"]
        if titania:
            milestones.insert(-1, "titania-mmio-ok")
        if ioapic:
            milestones[-1:-1] = ["ioapic-mask-pending-ok", "ioapic-level-irq-delivered", "ioapic-eoi-rearm-ok"]
        report["milestones"] = {name: f"LAB:{name}\n" in debug for name in milestones}
        # SeaBIOS also writes to 0x402. Compare only our guest's output.
        guest_debug = debug[debug.find("LAB:multiboot32\n"):]
        report["serial_matches"] = serial == guest_debug
        tx_ok = not titania or (run / "titania.log").is_file() and (run / "titania.log").read_bytes() == b"LAB:titania-mmio-ok\n"
        report["tx_matches"] = tx_ok
        trace_text = (run / "qemu-trace.log").read_text(errors="replace")
        from .trace import analyze_trace
        report["diagnostics"] = analyze_trace(trace_text)
        report["cpuid"] = dict(line[4:].split("=", 1) for line in guest_debug.splitlines()
                              if line.startswith("LAB:cpuid-") and "=" in line)
        report["lapic_vector_40_observed"] = "Servicing hardware INT=0x40" in trace_text
        report["ioapic_vector_41_count"] = report["diagnostics"]["hardware_interrupt_vectors"].get("41", 0)
        report["passed"] = (report["exit_code"] == 33 and all(report["milestones"].values())
                            and report["serial_matches"] and tx_ok
                            and report["lapic_vector_40_observed"]
                            and not report["diagnostics"]["triple_fault"]
                            and report["diagnostics"]["exception_transition_count"] == 0
                            and report["diagnostics"]["device_diagnostic_count"] == 0
                            and (not ioapic or report["ioapic_vector_41_count"] == 2))
        if negative_control:
            report["expected_failure_verified"] = (
                report["exit_code"] == 35 and "LAB:FAIL:64\n" in guest_debug
                and report["milestones"]["lapic-irq-delivered"]
                and not report["milestones"]["titania-mmio-ok"]
                and report["serial_matches"]
                and not report["diagnostics"]["triple_fault"])
        if irq_negative:
            report["expected_failure_verified"] = (
                report["exit_code"] == 35 and "LAB:FAIL:64\n" in guest_debug
                and report["milestones"]["lapic-irq-delivered"]
                and not report["milestones"]["ioapic-level-irq-delivered"]
                and report["ioapic_vector_41_count"] == 0
                and report["serial_matches"] and not report["diagnostics"]["triple_fault"])
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
    finally:
        report["elapsed_wall_seconds"] = round(time.monotonic() - start, 6)
        report["artifacts"] = {p.name: {"bytes": p.stat().st_size, "sha256": sha256(p)}
                               for p in run.iterdir() if p.is_file()}
        write_json(run / "report.json", report)
    print(json.dumps({"result": "expected-failure" if report.get("expected_failure_verified") else
                      "pass" if report["passed"] else "fail", "passed": report["passed"],
                      "run_dir": str(run), "error": report.get("error")}, indent=2))
    return report, run
