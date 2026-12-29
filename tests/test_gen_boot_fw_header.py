import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).parents[1] / "tools/firmware/gen_boot_fw_header.py"
FILES = (("psp_13_0_4_toc.bin",2560),("gc_11_0_1_pfp.bin",263424),("gc_11_0_1_me.bin",263424),("gc_11_0_1_mec.bin",268160),("sdma_6_0_1.bin",34560),("gc_11_0_1_mes_2.bin",266976),("gc_11_0_1_mes1.bin",235600),("gc_11_0_1_imu.bin",132352),("gc_11_0_1_rlc.bin",157040))

class Generator(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(); self.root = Path(self.temp.name); self.fw = self.root / "fw"; self.fw.mkdir()
        for index, (name, size) in enumerate(FILES): (self.fw / name).write_bytes(bytes([index + 1]) * size)
        self.out = self.root / "out.h"; self.manifest = self.root / "manifest.json"
    def tearDown(self): self.temp.cleanup()
    def run_tool(self, *args):
        return subprocess.run([sys.executable, str(TOOL), "--fw-dir", str(self.fw), "--output", str(self.out), *map(str,args)], capture_output=True)
    def test_deterministic_manifest_and_header(self):
        self.assertEqual(self.run_tool("--emit-manifest", self.manifest).returncode, 0)
        self.assertEqual(self.run_tool("--manifest", self.manifest).returncode, 0)
        output = self.out.read_bytes(); self.assertIn(b"PHX_BOOT_FW_EMBEDDED_PRESENT 1", output)
        self.assertIn(b"PHX_BOOT_FW_SLICE_COUNT 18u", output); self.assertNotIn(b"PHX_VCN_FW_EMBEDDED", output)
        descriptors = output.split(b"kPhxBootFwSlices[PHX_BOOT_FW_SLICE_COUNT] = {", 1)[1].split(b"};", 1)[0]
        self.assertEqual(descriptors.count(b"    {"), 18)
        self.assertEqual(output, self.out.read_bytes())
        self.assertEqual(len(json.loads(self.manifest.read_text())), 9)
    def test_missing_and_wrong_sizes_leave_no_output(self):
        first = self.fw / FILES[0][0]; original = first.read_bytes(); first.unlink()
        self.assertNotEqual(self.run_tool().returncode, 0); self.assertFalse(self.out.exists())
        first.write_bytes(original[:-1]); self.assertNotEqual(self.run_tool().returncode, 0); self.assertFalse(self.out.exists())
        first.write_bytes(original + b"x"); self.assertNotEqual(self.run_tool().returncode, 0); self.assertFalse(self.out.exists())
    def test_manifest_mismatch_and_symlink(self):
        manifest = {name: hashlib.sha256((self.fw / name).read_bytes()).hexdigest() for name, _ in FILES}
        manifest[FILES[0][0]] = "0" * 64; self.manifest.write_text(json.dumps(manifest))
        self.assertNotEqual(self.run_tool("--manifest", self.manifest).returncode, 0); self.assertFalse(self.out.exists())
        outside = self.root / "outside.bin"; outside.write_bytes((self.fw / FILES[0][0]).read_bytes())
        (self.fw / FILES[0][0]).unlink(); (self.fw / FILES[0][0]).symlink_to(outside)
        self.assertNotEqual(self.run_tool().returncode, 0); self.assertFalse(self.out.exists())

if __name__ == "__main__": unittest.main()
