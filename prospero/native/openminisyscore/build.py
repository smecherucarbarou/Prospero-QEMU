#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build OpenMiniSysCore as a native PS5 ET_SCE_DYNEXEC (0xFE10) ELF.

Compiles all modular C sources in prospero/native/openminisyscore/src/ into
a strict W^X, 16 KiB-aligned, 4-segment + PT_GNU_RELRO + PT_SCE_PROCPARAM +
SceLibcParam dynamic executable matching the 7.00 RTLD contract.
"""
import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TEXT_VA,  TEXT_OFF  = 0x0000,  0x4000
RO_VA,    RO_OFF    = 0x4000,  0x8000
RELRO_VA, RELRO_OFF = 0x8000,  0xc000
RW_VA,    RW_OFF    = 0xc000,  0x10000
DL_VA,    DL_OFF    = 0x10000, 0x14000

HERE = Path(__file__).resolve().parent
SRC_FILES = [
    "main.c",
    "sys.c",
    "log.c",
    "console.c",
    "storage.c",
    "fs.c",
    "regmgr.c",
    "evf.c",
    "proc.c",
]


def _resolve_tool(name: str) -> str:
    win_path = Path(r"C:\Program Files\LLVM\bin") / f"{name}.exe"
    if win_path.exists():
        return str(win_path)
    return name


def build_openminisyscore(out_elf: str, dynlib_dir: str | None = None,
                        src_dir: Path = HERE, experimental_nand: bool = False,
                        experimental_nsid1: bool = False,
                        experimental_avcontrol: bool = False,
                        experimental_budget: bool = False,
                        experimental_budget_builtin: bool = False,
                        source_files: list[str] | None = None,
                        module_name: str = "openminisyscore",
                        image_path: str = "/mini-syscore.elf",
                        dynlib_min_size: int = 0x4F0,
                        extra_cflags: list[str] | None = None) -> tuple[bytes, bytes]:
    if experimental_nsid1 and not experimental_nand:
        raise ValueError("NS1 startup requires the explicit NAND experiment")
    clang = _resolve_tool("clang")
    lld = _resolve_tool("ld.lld")
    objcopy = _resolve_tool("llvm-objcopy")
    inc_dir = src_dir / "include"

    with tempfile.TemporaryDirectory() as td:
        ld_script = os.path.join(td, "link.ld")
        with open(ld_script, "w") as f:
            f.write(f"""
SECTIONS {{
  . = {hex(TEXT_VA + 0x10)};
  .text : {{ *(.text.start) *(.text*) }}
  . = {hex(RO_VA)};
  .rodata : {{ *(.rodata*) }}
  . = {hex(RELRO_VA)};
  .relro : {{ *(.got_slot) }}
  . = {hex(RW_VA)};
  .data : {{ *(.data*) *(.bss*) *(COMMON) }}
  /DISCARD/ : {{ *(.eh_frame*) *(.comment*) *(.note*) *(.rela*) *(.got*) }}
}}
""")
        objs = []
        for fname in (SRC_FILES if source_files is None else source_files):
            c_path = src_dir / "src" / fname
            obj_path = os.path.join(td, f"{Path(fname).name}.o")
            subprocess.check_call([
                clang, "--target=x86_64-elf", "-O2", "-fPIC", "-ffreestanding",
                "-fno-stack-protector", "-fno-asynchronous-unwind-tables",
                "-mcmodel=small", "-DOMSC_EXPERIMENTAL_NAND=%d" % experimental_nand,
                "-DOMSC_EXPERIMENTAL_NSID1=%d" % experimental_nsid1,
                "-DOMSC_EXPERIMENTAL_AVCONTROL=%d" % experimental_avcontrol,
                "-DOMSC_EXPERIMENTAL_BUDGET=%d" % experimental_budget,
                "-DOMSC_BUDGET_BUILTIN=%d" % experimental_budget_builtin,
                *(extra_cflags or []),
                "-I", str(inc_dir), "-c", str(c_path), "-o", obj_path
            ])
            objs.append(obj_path)

        raw_elf = os.path.join(td, "raw.elf")
        text_bin = os.path.join(td, "text.bin")
        ro_bin = os.path.join(td, "ro.bin")
        relro_bin = os.path.join(td, "relro.bin")
        rw_bin = os.path.join(td, "rw.bin")

        subprocess.check_call([
            lld, "-m", "elf_x86_64", "-nostdlib", "--image-base=0x0",
            "-T", ld_script, *objs, "-o", raw_elf
        ])
        subprocess.check_call([objcopy, "-O", "binary", "-j", ".text", raw_elf, text_bin])
        subprocess.check_call([objcopy, "-O", "binary", "-j", ".rodata", raw_elf, ro_bin])
        subprocess.check_call([objcopy, "-O", "binary", "-j", ".relro", raw_elf, relro_bin])
        subprocess.check_call([objcopy, "-O", "binary", "-j", ".data", raw_elf, rw_bin])

        text = Path(text_bin).read_bytes()
        ro = Path(ro_bin).read_bytes()
        relro = Path(relro_bin).read_bytes()
        rw = Path(rw_bin).read_bytes()
        assert 0 < len(text) <= 0x3FF0, f"text size {len(text)} exceeds 0x3ff0"
        assert 0 < len(ro) <= 0x4000, f"ro size {len(ro)} exceeds 0x4000"
        assert 0 < len(relro) <= 0x4000, f"relro size {len(relro)} exceeds 0x4000"
        assert 0 < len(rw) <= 0x4000, f"rw size {len(rw)} exceeds 0x4000"

    strtab = bytearray(b"\x00")
    def add_str(s: str) -> int:
        off = len(strtab)
        strtab.extend(s.encode("ascii") + b"\x00")
        return off

    s_libkernel_prx = add_str("libkernel.prx")
    s_libkernel = add_str("libkernel")
    s_modname = add_str(module_name)
    s_orig = add_str(image_path)
    s_getpid_nid = add_str("HoLVWNanBBc#B#B")
    s_error_nid = add_str("9BcDykPmo1I#B#B")

    def align8(b: bytearray):
        while len(b) & 7:
            b.append(0)

    dl = bytearray()
    strtab_va = DL_VA + len(dl)
    strtab_sz = len(strtab)
    dl.extend(strtab)
    align8(dl)

    symtab_va = DL_VA + len(dl)
    sym0 = struct.pack("<IBBHQQ", 0, 0, 0, 0, 0, 0)
    sym1 = struct.pack("<IBBHQQ", s_getpid_nid, (1 << 4) | 2, 0, 0, 0, 0)
    sym2 = struct.pack("<IBBHQQ", s_error_nid, (1 << 4) | 2, 0, 0, 0, 0)
    dl.extend(sym0 + sym1 + sym2)
    symtab_sz = 72

    R_X86_64_GLOB_DAT = 6
    R_X86_64_JUMP_SLOT = 7
    R_X86_64_RELATIVE = 8
    jmprel_va = DL_VA + len(dl)
    dl.extend(struct.pack("<QQq", RELRO_VA + 0x118, (1 << 32) | R_X86_64_JUMP_SLOT, 0))
    jmprel_sz = 24

    rela_va = DL_VA + len(dl)
    rela0 = struct.pack("<QQq", RELRO_VA + 0x238, R_X86_64_RELATIVE, RELRO_VA + 0x260)
    rela1 = struct.pack("<QQq", RELRO_VA + 0x0, (1 << 32) | R_X86_64_GLOB_DAT, 0)
    rela2 = struct.pack("<QQq", RELRO_VA + 0x8, (2 << 32) | R_X86_64_GLOB_DAT, 0)
    dl.extend(rela0 + rela1 + rela2)
    rela_sz = 72

    hash_va = DL_VA + len(dl)
    hash_tbl = struct.pack("<IIIIII", 1, 3, 0, 0, 0, 0)
    dl.extend(hash_tbl)
    hash_sz = len(hash_tbl)
    align8(dl)

    note_rel_off = len(dl)
    note_va = DL_VA + note_rel_off
    note_data = struct.pack("<III", 4, 20, 3) + b"GNU\x00" + bytes(range(20))
    dl.extend(note_data)
    note_sz = len(note_data)
    align8(dl)

    dyn_rel_off = len(dl)
    dyn_va = DL_VA + dyn_rel_off
    ret_va = TEXT_VA + 0x3FF0
    dyn_entries = [
        (0x1,        s_libkernel_prx),
        (0x61000045, (1 << 48) | (1 << 40) | (1 << 32) | s_libkernel),
        (0x61000049, (1 << 48) | (1 << 32) | s_libkernel),
        (0x61000019, (1 << 48) | 0x9),
        (0x61000043, (1 << 40) | (1 << 32) | s_modname),
        (0x61000041, s_orig),
        (0x15,       0),
        (0x5,        strtab_va),
        (0xa,        strtab_sz),
        (0x6,        symtab_va),
        (0xb,        24),
        (0x6100003f, symtab_sz),
        (0x4,        hash_va),
        (0x6100003d, hash_sz),
        (0x7,        rela_va),
        (0x8,        rela_sz),
        (0x9,        24),
        (0x6ffffff9, 1),
        (0x3,        RELRO_VA + 0x100),
        (0x17,       jmprel_va),
        (0x2,        jmprel_sz),
        (0x14,       7),
        (0x20,       0),
        (0x21,       0),
        (0x19,       0),
        (0x1b,       0),
        (0x1a,       0),
        (0x1c,       0),
        (0xc,        ret_va),
        (0xd,        ret_va),
        (0x0,        0),
    ]
    for tag, val in dyn_entries:
        dl.extend(struct.pack("<QQ", tag, val))
    dyn_sz = len(dyn_entries) * 16

    # Distinct dynlib-data size (0x4f0) for AuthMgr HLE lookup
    while len(dl) < dynlib_min_size:
        dl.append(0)
    dl_sz = len(dl)

    text_page = bytearray(0x4000)
    text_page[0:0x10] = b"\x90" * 0x10
    text_page[0x10 : 0x10 + len(text)] = text
    text_page[0x3FF0] = 0xC3
    text_out = bytes(text_page)

    relro_buf = bytearray(max(len(relro), 0x308))
    relro_buf[0 : len(relro)] = relro
    proc_param = bytearray(0x60)
    struct.pack_into("<QIIQ", proc_param, 0x00, 0x60, 0x4942524F, 5, 0x0700007010790001)
    relro_buf[0x200 : 0x260] = proc_param
    libc_param = bytearray(0xA8)
    struct.pack_into("<QII", libc_param, 0x00, 0xA8, 0xE, 0)
    relro_buf[0x260 : 0x308] = libc_param
    relro_out = bytes(relro_buf)

    EHDR, PH, NPH = 64, 56, 9
    PT_LOAD, PT_DYNAMIC, PT_NOTE = 1, 2, 4
    PT_GNU_RELRO = 0x6474E552
    PT_SCE_PROCPARAM = 0x61000001
    PF_X, PF_W, PF_R = 1, 2, 4

    phdrs = [
        struct.pack("<IIQQQQQQ", PT_LOAD, PF_X,        TEXT_OFF,  TEXT_VA,  TEXT_VA,  len(text_out),  len(text_out),  0x4000),
        struct.pack("<IIQQQQQQ", PT_LOAD, PF_R,        RO_OFF,    RO_VA,    RO_VA,    len(ro),        len(ro),        0x4000),
        struct.pack("<IIQQQQQQ", PT_LOAD, PF_R | PF_W, RELRO_OFF, RELRO_VA, RELRO_VA, len(relro_out), len(relro_out), 0x4000),
        struct.pack("<IIQQQQQQ", PT_GNU_RELRO, PF_R,   RELRO_OFF, RELRO_VA, RELRO_VA, len(relro_out), 0x4000,         0x4000),
        struct.pack("<IIQQQQQQ", PT_LOAD, PF_R | PF_W, RW_OFF,    RW_VA,    RW_VA,    len(rw),        0x4000,         0x4000),
        struct.pack("<IIQQQQQQ", PT_LOAD, 0,           DL_OFF,    DL_VA,    DL_VA,    dl_sz,          dl_sz,          0x4000),
        struct.pack("<IIQQQQQQ", PT_NOTE, 0,           DL_OFF + note_rel_off, note_va, note_va, note_sz, note_sz, 4),
        struct.pack("<IIQQQQQQ", PT_DYNAMIC, PF_R | PF_W, DL_OFF + dyn_rel_off, dyn_va, dyn_va, dyn_sz, dyn_sz, 8),
        struct.pack("<IIQQQQQQ", PT_SCE_PROCPARAM, PF_R, RELRO_OFF + 0x200, RELRO_VA + 0x200, RELRO_VA + 0x200, 0x60, 0x60, 8),
    ]
    if experimental_nand:
        # PT_NULL is ignored by native ELF mapping. Its opaque payload binds
        # the staged header to this authored build's loadable bytes. The HLE
        # additionally pins the complete final ELF SHA-256 and supplies its
        # segment bytes from that verified reference, preventing substitution.
        identity = hashlib.sha256(text_out + ro + relro_out + rw + dl).digest()
        phdrs.append(struct.pack('<II', 0, 0) + b'OMSC-NAND-v1'.ljust(16, b'\0') + identity)
        NPH = len(phdrs)

    ehdr = b"\x7fELF" + bytes([2, 1, 1, 9, 2]) + b"\x00" * 7
    ehdr += struct.pack("<HHIQQQIHHHHHH", 0xFE10, 62, 1, TEXT_VA + 0x10, EHDR, 0, 0,
                        EHDR, PH, NPH, 0, 0, 0)

    total = DL_OFF + dl_sz
    blob = bytearray(total)
    blob[0:EHDR] = ehdr
    for i, ph in enumerate(phdrs):
        blob[EHDR + i * PH : EHDR + (i + 1) * PH] = ph
    blob[TEXT_OFF  : TEXT_OFF  + len(text_out)]  = text_out
    blob[RO_OFF    : RO_OFF    + len(ro)]        = ro
    blob[RELRO_OFF : RELRO_OFF + len(relro_out)] = relro_out
    blob[RW_OFF    : RW_OFF    + len(rw)]        = rw
    blob[DL_OFF    : DL_OFF    + dl_sz]          = dl

    elf_bytes = bytes(blob)
    dl_bytes = bytes(dl)

    Path(out_elf).parent.mkdir(parents=True, exist_ok=True)
    Path(out_elf).write_bytes(elf_bytes)
    print(f"wrote {out_elf} ({len(elf_bytes)} bytes, text={len(text)}, ro={len(ro)}, relro={len(relro_out)}, rw={len(rw)}, dl=0x{dl_sz:x})")

    if dynlib_dir:
        Path(dynlib_dir).mkdir(parents=True, exist_ok=True)
        out_dl = Path(dynlib_dir) / f"{dl_sz:x}.bin"
        out_dl.write_bytes(dl_bytes)
        print(f"wrote dynlib-data {out_dl} ({len(dl_bytes)} bytes)")

    return elf_bytes, dl_bytes


def main():
    ap = argparse.ArgumentParser(description="Build OpenMiniSysCore ET_SCE_DYNEXEC ELF")
    ap.add_argument("out_elf", help="Output ELF path")
    ap.add_argument("--dynlib-dir", default=None, help="Directory to write <dl_sz>.bin")
    ap.add_argument("--experimental-nand", action="store_true",
                    help="build the isolated NAND initializer; needs explicit simulated AuthMgr policy")
    ap.add_argument("--experimental-nsid1", action="store_true",
                    help="perform recovered NS1 device setup after A53IO enable")
    ap.add_argument("--experimental-avcontrol", action="store_true",
                    help="launch the optional guest AV provider before original SysCore")
    ap.add_argument("--experimental-budget", action="store_true",
                    help="enable native process-budget initialization")
    ap.add_argument("--budget-builtin", action="store_true",
                    help="create ptype-2/3 budgets, install builtinbudget[0/1], and assign PID 1")
    ap.add_argument("--system-ex", action="store_true",
                    help="mount the read-only /system_ex medium from /dev/da2")
    ap.add_argument("--user-tmpfs", action="store_true",
                    help="mount the volatile tmpfs on /user (md0 needs a user mount point) so "
                         "original SysCore mounts /data from /user/data itself")
    args = ap.parse_args()
    cflags = (["-DOMSC_SYSTEM_EX=1"] if args.system_ex else []) + \
             (["-DOMSC_USER_TMPFS=1"] if args.user_tmpfs else [])
    build_openminisyscore(args.out_elf, args.dynlib_dir, experimental_nand=args.experimental_nand,
                         experimental_nsid1=args.experimental_nsid1,
                         experimental_avcontrol=args.experimental_avcontrol,
                         experimental_budget=args.experimental_budget,
                         experimental_budget_builtin=args.budget_builtin,
                         extra_cflags=cflags or None)


if __name__ == "__main__":
    main()
