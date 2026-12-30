# SPDX-License-Identifier: MIT
"""Exercise the actual decoder, software wave operations and SPIR-V compiler.

Run with python -B prospero/tests/test_gpu_rdna_coverage.py. Requires the
Windows QEMU compile database, GCC and spirv-val. RDNA_TEST_SRC selects an
isolated translator snapshot. No game files or GPU are used.
"""
import json
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
GPU = ROOT / 'prospero/qemu/tree/hw/i386/prospero'
SRC = Path(os.environ.get('RDNA_TEST_SRC', GPU)).resolve()
BUILD = ROOT / 'build/prospero-qemu/out'
END = 0xbf810000
FIRST = 0x7e080500  # v_readfirstlane_b32 s4, v0


def vop3(op, dst, a, b, d=0, policy=0):
    return [0xd4000000 | op << 16 | policy << 11 | dst, a | b << 9 | d << 18]


def ds(op, offsets, addr=0, data=4, data1=8, dst=12):
    return [0xd8000000 | op << 18 | offsets,
            addr | data << 8 | data1 << 16 | dst << 24]


def software_source():
    """Compile verbatim static functions without the emulator dependencies."""
    text = (GPU / 'gpu_shader.c').read_text()
    defs = text[text.index('#define WAVE_MAX'):text.index('typedef struct ShaderProgram')]
    wave = text[text.index('typedef struct Wave {'):text.index('} Wave;')+7]
    functions = []
    for name in ('rd_scalar', 'wr_scalar', 'rd_lane', 'exec_movrel', 'exec_lane',
                 'exec_permlane', 'lds_load', 'lds_store', 'exec_ds',
                 'rd_scalar64', 'wr_scalar64', 'rd_mask', 'wr_mask', 'rd_lane64',
                 'rd_f64', 'sdwa_select', 'sdwa_merge', 'exec_valux', 'exec_valu'):
        match = re.search(r'^static \w+ ' + name + r'\(.*?^\}', text, re.S | re.M)
        if not match:
            raise RuntimeError('Interpreter function missing ' + name)
        functions.append(match[0])
    return '\n'.join([defs, wave, *functions])


HARNESS = r"""
#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/bswap.h"
#include "rdna_spirv.h"
#include <io.h>
#include <fcntl.h>
typedef struct ShaderCtx {
    uint8_t *lds;
    uint32_t lds_size;
    char *err;
    size_t err_len;
} ShaderCtx;
INTERPRETER
#undef main
int main(int argc, char **argv)
{
    char err[512] = {0};
    uint32_t code[128];
    RdnaSpirvOptions opt = {0};
    RdnaSpirvModule mod = {0};
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    if (fread(&opt, sizeof(opt), 1, stdin) != 1) return 2;
    uint32_t n = fread(code, 4, G_N_ELEMENTS(code), stdin);
    if (argc == 2 && !strcmp(argv[1],"formats")) {
        for (unsigned fmt=1; fmt<=5; fmt+=4) {
            RdnaFormat f;
            if (!rdna_format_from_unified(fmt,&f)) return 6;
            for (unsigned b=0;b<256;b++) {
                uint8_t src=b;
                uint32_t val[4];
                rdna_format_unpack(&f,&src,val);
                fwrite(val,4,4,stdout);
            }
        }
        return 0;
    }
    if (argc == 1) {
        if (!rdna_spirv_compile(code,n,&opt,&mod,err,sizeof(err))) {
            fprintf(stderr,"%s",err);
            return 3;
        }
        fwrite(mod.words,4,mod.count,stdout);
        rdna_spirv_free(&mod);
        return 0;
    }
    uint8_t lds[16384] = {0};
    ShaderCtx ctx = {lds, sizeof(lds), err, sizeof(err)};
    Wave w = {.lanes=64, .exec=strtoull(argv[1],NULL,16), .all=UINT64_MAX};
    for (unsigned i=0; i<64; i++) {
        w.vgpr[0][i]=i;
        w.vgpr[1][i]=0xaaaaaaaa;
        w.vgpr[2][i]=0xfffffff0;
        for (unsigned j=4;j<=9;j++) w.vgpr[j][i]=j*1000+i;
    }
    w.sgpr[0]=0x01234567;
    w.sgpr[1]=0x89abcdef;
    for (uint32_t pc=0; pc<n;) {
        RdnaInsn x;
        if (!rdna_decode_insn(code,n,pc,&x,err,sizeof(err))) return 4;
        if (x.kind==RDNA_K_ENDPGM) break;
        if (x.kind==RDNA_K_LANE) exec_lane(&w,&x);
        else if (x.kind==RDNA_K_VALUX &&
                 (x.alu==RDNA_X_PERMLANE16 || x.alu==RDNA_X_PERMLANEX16))
            exec_permlane(&w,&x,x.alu==RDNA_X_PERMLANEX16);
        else if (x.kind==RDNA_K_VALU) {
            if (!exec_valu(&ctx,&w,&x)) return 7;
        } else if (x.kind!=RDNA_K_DS || !exec_ds(&ctx,&w,&x)) return 5;
        pc+=x.len;
    }
    fwrite(w.sgpr,4,128,stdout);
    fwrite(w.vgpr,4,16*64,stdout);
    fwrite(lds,1,sizeof(lds),stdout);
    return 0;
}
"""


class TestRdnaCoverage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import shutil
        if not (BUILD / 'compile_commands.json').is_file():
            raise unittest.SkipTest('QEMU build compile_commands.json not present')
        if not shutil.which('gcc') or not shutil.which('spirv-val'):
            raise unittest.SkipTest('gcc and spirv-val are required for RDNA coverage')
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        folder = Path(temp.name)
        harness = folder / 'synthetic.c'
        harness.write_text(HARNESS.replace('INTERPRETER', software_source()))
        cls.exe = folder / 'synthetic.exe'
        db = json.loads((BUILD / 'compile_commands.json').read_text())
        flags = shlex.split(next(c['command'] for c in db
                                 if c['file'].endswith('/prospero/rdna_spirv.c')))[1:]
        subprocess.run(['gcc', *flags[:flags.index('-MD')], '-O0', '-g0',
                        '-I', SRC, '-I', GPU, harness, SRC/'rdna_ir.c',
                        SRC/'rdna_spirv.c', '-lglib-2.0', '-Wl,--stack,16777216',
                        '-o', cls.exe], cwd=BUILD, check=True)

    def shader(self, code, waves=1, threads=None, lds=0, reject=None, mask=None, users=0):
        opts = bytearray(176)
        struct.pack_into('<5I', opts, 0, 0, threads or waves*64, 1, 1, (lds << 15) | (users << 1))
        opts[26] = waves
        data = bytes(opts) + struct.pack(f'<{len(code)+1}I', *code, END)
        result = subprocess.run([self.exe], input=data, capture_output=True, timeout=10)
        if reject:
            self.assertEqual(result.returncode, 3)
            self.assertIn(reject, result.stderr.decode())
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', '-'],
                       input=result.stdout, check=True, timeout=10)
        if mask is None:
            return result.stdout
        raw = subprocess.check_output([self.exe, f'{mask:x}'], input=data, timeout=10)
        s = struct.unpack_from('<128I', raw)
        v = [struct.unpack_from('<64I', raw, 512+r*256) for r in range(16)]
        return s, v, raw[4608:]

    def test_reads_and_unmasked_write(self):
        for mask in (0, 1 << 42, (1 << 63) | 4):
            code = [FIRST] + vop3(0x361, 0, 170, 191) + vop3(0x360, 5, 256, 191)
            s, v, _ = self.shader(code, mask=mask)
            self.assertEqual(s[4], (mask & -mask).bit_length()-1 if mask else 0)
            self.assertEqual(s[5], 42)
            self.assertEqual(v[0], (*range(63), 42))
        self.shader([FIRST], waves=4)

    def test_partial_wave(self):
        """One wave64 with fewer lanes than it has room for."""
        for threads, mask in ((63, 1 << 42), (60, 1 << 59 | 1 << 35), (33, 1 << 32), (5, 4)):
            s, _, _ = self.shader([FIRST], threads=threads, mask=mask)
            self.assertEqual(s[4], (mask & -mask).bit_length()-1)

    def test_masked_count(self):
        mask = 0xdeadbeefc001f00d
        for op in (0x365, 0x366):
            _, v, _ = self.shader(vop3(op, 3, 257, 258), mask=mask)
            for i, word in enumerate(v[3]):
                bits = ((1 << i)-1) >> (32 if op == 0x366 else 0)
                count = (bits & 0xaaaaaaaa).bit_count()
                self.assertEqual(word, (count-16) & 0xffffffff if mask >> i & 1 else 0)

    def test_permutation_alias(self):
        mask = 0x5555aaaaf0f0cc33
        for op in (0x377, 0x378):
            for policy in range(4):
                _, v, _ = self.shader(vop3(op, 0, 256, 0, 1, policy), mask=mask)
                for i, word in enumerate(v[0]):
                    src = i ^ 7 ^ (16 if op == 0x378 else 0)
                    expected = i
                    if mask >> i & 1:
                        if policy & 1 or mask >> src & 1:
                            expected = src
                        elif policy & 2:
                            expected = 0
                    self.assertEqual(word, expected)

    def test_fallback(self):
        self.shader([FIRST], waves=0, threads=32, reject='lane operation')
        self.shader(vop3(0x360, 3, 256, 257), reject='non-scalar')
        self.shader(vop3(0x361, 3, 256, 128), reject='non-scalar')
        self.shader([FIRST, 0xbf8a0000], reject='unproven workgroup barrier')
        self.shader([FIRST, 0xbf84fffe], waves=2, reject='lane operation')

    def test_dpp(self):
        for ctrl, position in ((0x1b, lambda x: x ^ 3), (0x123, lambda x: (x-3) & 15),
                               (0x140, lambda x: 15-x), (0x141, lambda x: x ^ 7),
                               (0x15a, lambda x: 10), (0x16b, lambda x: x ^ 11),
                               (0x103, lambda x: x+3), (0x115, lambda x: x-5)):
            for policy in (0, 2):
                insn = [0x7e0002fa, 0xff000000 | (policy << 18) | (ctrl << 8)]
                _, v, _ = self.shader(insn, mask=(1 << 64)-1)
                for i, word in enumerate(v[0]):
                    col = position(i & 15)
                    expected = ((i & ~15) + col if 0 <= col < 16
                                else (0 if policy else i))
                    self.assertEqual(word, expected, (ctrl, policy, i))
        _, v, _ = self.shader([0x380000fa, 0xff011100], mask=(1 << 64)-1)
        self.assertEqual(v[0], tuple(i if i % 16 == 0 else i | (i-1) for i in range(64)))
        self.shader([0x7e0002fa, 0xff014200], reject='unsupported wave DPP permutation')
        self.shader([0x380000fa, 0xff011100], waves=2)

    def test_mtbuf(self):
        # Evaluate the integer normalization slice from the emitted SPIR-V.
        # Constants and dataflow are decoded from the binary. The byte is the
        # only input to this slice. Compare every value to rdna_format_unpack.
        formats = subprocess.check_output([self.exe, 'formats'], input=bytes(176))
        for fmt in (1, 5):
            binary = self.shader([0xe8001000 | fmt << 19, 0x80000400], users=4)
            words = struct.unpack(f'<{len(binary)//4}I', binary)
            insns = []
            at = 5
            while at < len(words):
                n, op = words[at] >> 16, words[at] & 65535
                self.assertGreater(n, 0)
                insns.append((op, words[at+1:at+n]))
                at += n
            constants = {args[1]: args[2] for op, args in insns if op == 43}
            start = next(i for i, (op, args) in enumerate(insns)
                         if op == 199 and constants.get(args[3]) == 255)
            for x in range(256):
                values = dict(constants)
                values[insns[start][1][1]] = x
                # Evaluate only ops whose sources are in the normalization slice.
                raw = x
                for op, args in insns[start+1:]:
                    if op == 12 and args[3] == 75 and args[4] in values:
                        raw = values[args[4]].bit_length()-1
                    elif op == 169 and args[2] in values:
                        raw = values[args[3] if values[args[2]] else args[4]]
                    elif op in (128, 130, 171, 194, 196, 197, 199) and all(
                            i in values for i in args[2:4]):
                        a, b = [values[i] for i in args[2:4]]
                        raw = {128: lambda: a+b, 130: lambda: a-b,
                               171: lambda: int(a != b), 194: lambda: a >> b,
                               196: lambda: a << b, 197: lambda: a | b,
                               199: lambda: a & b}[op]() & 0xffffffff
                    else:
                        continue
                    values[args[1]] = raw
                offset = 16 * (x + (256 if fmt == 5 else 0))
                expected = struct.unpack_from('<4I', formats, offset)
                self.assertEqual(raw, expected[0], (fmt, x))
                self.assertEqual(expected[1:], (0, 0, 1 if fmt == 5 else 0x3f800000))
        self.shader([0xe8001000 | 2 << 19, 0x80000400], users=4, reject='formatted buffer')

    def test_lds_atomics(self):
        for op, result in enumerate((12000, 4000, -4000, 0, 4000, 4000, 8000, 4000,
                                     8000, 8000 & 4000, 8000 | 4000, 8000 ^ 4000)):
            code = ds(13, 0, data=8, data1=0, dst=0) + ds(op+32, 0, data=4, data1=0)
            _, v, lds = self.shader(code, lds=1, mask=1)
            self.assertEqual(struct.unpack_from('<I', lds)[0], result & 0xffffffff)
            self.assertEqual(v[12][0], 8000)
        for compare in (4, 5):
            code = ds(13, 0, data1=0, dst=0) + ds(48, 0, data=compare, dst=8)
            _, v, lds = self.shader(code, lds=1, mask=1)
            self.assertEqual(struct.unpack_from('<I', lds)[0], 8000 if compare == 4 else 4000)
            self.assertEqual(v[8][0], 4000)
        # DS_MIN/MAX_F32: small positive floats compare like their bits.
        for op, result in ((18, 4000), (19, 8000)):
            _, v, lds = self.shader(ds(13, 0, data=8) + ds(op, 0, data=4), lds=1, mask=1)
            self.assertEqual(struct.unpack_from('<I', lds)[0], result)
            self.assertEqual(self.shader(ds(op, 0, data=4), lds=1)[:4], bytes.fromhex('03022307'))

    def test_lds_subword(self):
        code = ds(30, 1, data=1, data1=0, dst=0) + ds(31, 2, data=2, data1=0, dst=0)
        for i in range(4):
            code += ds(57+i, 1+i//2, data=0, data1=0, dst=12+i)
        _, v, lds = self.shader(code, lds=1, mask=1)
        self.assertEqual(lds[:4], bytes.fromhex('00 aa f0 ff'))
        self.assertEqual([r[0] for r in v[12:]], [0xffffffaa, 0xaa, 0xfffffff0, 0xfff0])
        self.assertEqual([r[1] for r in v[12:]], [0]*4)

    def test_ds(self):
        for store, load, scale in ((78, 119, 8), (79, 120, 512)):
            code = ds(store, 0x0702, dst=0) + ds(load, 0x0702, data=0, data1=0)
            _, v, lds = self.shader(code, lds=8, mask=1)
            self.assertEqual(struct.unpack_from('<2I', lds, 2*scale), (4000, 5000))
            self.assertEqual(struct.unpack_from('<2I', lds, 7*scale), (8000, 9000))
            self.assertEqual([r[0] for r in v[12:]], [4000, 5000, 8000, 9000])
        code = ds(222, 0x104, data1=0, dst=0) + ds(254, 0x104, data=0, data1=0)
        _, v, lds = self.shader(code, lds=1, mask=1)
        self.assertEqual(struct.unpack_from('<4I', lds, 0x104), (4000, 5000, 6000, 0))
        self.assertEqual([r[0] for r in v[12:]], [4000, 5000, 6000, 0])


if __name__ == '__main__':
    unittest.main()
