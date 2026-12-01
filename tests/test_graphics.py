import base64
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import zlib
from ps5lab.harness import ROOT
from ps5lab.graphics_contract import GraphicsMode,descriptor,bgrx_to_rgb,read_ppm,write_png

def script(name):
    spec=importlib.util.spec_from_file_location(name,ROOT/f"scripts/{name}.py")
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module);return module

class GraphicsContractTests(unittest.TestCase):
    def test_unsupported_format_and_unsafe_resolution_pitch_rejected(self):
        for values in ((640,480,656,16),(640,480,639,32),(640,480,1024,32),(511,480,656,32),(640.,480,656,32)):
            with self.subTest(values=values),self.assertRaises(ValueError):GraphicsMode(*values)
        with self.assertRaises(ValueError):descriptor(bytes(64))

    def test_stride_padding_and_bgrx_channel_order_are_explicit(self):
        mode=GraphicsMode(512,384,520)
        raw=bytearray(b"\x00\x00\xff\x11"*(mode.frame_bytes//4))
        raw[mode.stride:mode.stride+4]=b"\xff\x00\x00\xaa"
        rgb=bgrx_to_rgb(raw,mode)
        self.assertEqual(rgb[:3],b"\xff\x00\x00")
        self.assertEqual(rgb[512*3:512*3+3],b"\x00\x00\xff")
        self.assertEqual(len(rgb),512*384*3)
        with self.assertRaises(ValueError):bgrx_to_rgb(raw[:-1],mode)

    def test_capture_codec_preserves_whitespace_pixels_and_png_crc(self):
        pixels=b"\x09\x0a\x20\xff\x00\x7f"
        with tempfile.TemporaryDirectory() as directory:
            ppm=Path(directory)/"frame.ppm";png=Path(directory)/"frame.png"
            ppm.write_bytes(b"P6\n# actual pixel bytes can look like whitespace\n2 1\n255\n"+pixels)
            self.assertEqual(read_ppm(ppm),(2,1,pixels));write_png(png,2,1,pixels)
            data=png.read_bytes();self.assertEqual(data[:8],b"\x89PNG\r\n\x1a\n")
            cursor=8;compressed=b""
            while cursor<len(data):
                length=struct.unpack_from(">I",data,cursor)[0];kind=data[cursor+4:cursor+8]
                payload=data[cursor+8:cursor+8+length];crc=struct.unpack_from(">I",data,cursor+8+length)[0]
                self.assertEqual(crc,zlib.crc32(kind+payload)&0xFFFFFFFF)
                if kind==b"IDAT":compressed+=payload
                cursor+=12+length
            self.assertEqual(zlib.decompress(compressed),b"\x00"+pixels)

    def test_passive_diagnostics_bind_driver_without_polling_controller(self):
        module=script("controller-diagnostics")
        class Driver:
            dll_name="injected-offline-library"
            def read(self,_):raise AssertionError("No physical poll authorized")
        with patch.object(module,"bluetooth_xbox_metadata",return_value=[]),patch.object(module,"raw_gamepad_metadata",return_value=[]):
            result=module.collect_report(backend_factory=Driver)
        self.assertFalse(result["physical_polled"]);self.assertIsNone(result["xinput_slots"])
        self.assertTrue(result["xinput_binding"]["bound"])

    def test_reference_audit_uses_committed_sources_and_preserves_dirty_work(self):
        module=script("compare-reference")
        with tempfile.TemporaryDirectory() as directory:
            repo=Path(directory)
            def git(*args):return subprocess.check_output(["git","-C",str(repo),*args],stderr=subprocess.STDOUT,text=True).strip()
            git("init","-q");git("config","user.name","Offline Fixture");git("config","user.email","fixture@invalid.local")
            original="PATCH_COUNT equ 1\n dd 0x00000000 ; fixture\n dd 1\n db 1\n db 0\n"
            files={"wp3_boot/patches.inc":original,"wp3_boot/trampoline.asm":"; source, never executed\n",
                "ps5_wp1/wp1_2_msr.json":json.dumps({"verified_sites":[],"aggregate":[]}),
                "build_kernel.py":"KSIZE = 16\nPATCH_B64 = "+repr(base64.b64encode(zlib.compress(repr([(0,b'x')]).encode())).decode())+"\n"}
            for name,text in files.items():
                path=repo/name;path.parent.mkdir(parents=True,exist_ok=True);path.write_text(text,encoding="utf-8",newline="\n")
            git("add",".");git("-c","core.hooksPath=","commit","-qm","fixture")
            pin=git("rev-parse","HEAD");modified=repo/"wp3_boot/patches.inc";modified.write_text("local work that must not be parsed or reset")
            result=module.main(repo,pin,repo/"result.json")
            self.assertEqual(result["runtime_records"],1)
            self.assertEqual(result["source_sha256"][str(Path("wp3_boot/patches.inc"))],hashlib.sha256(original.encode()).hexdigest())
            self.assertEqual(modified.read_text(),"local work that must not be parsed or reset")
