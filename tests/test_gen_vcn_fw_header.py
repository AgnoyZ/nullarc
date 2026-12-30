#!/usr/bin/env python3
import hashlib
import importlib.util
import pathlib
import subprocess
import tempfile
import unittest
import zlib

SCRIPT = pathlib.Path(__file__).resolve().parents[1] / "tools/firmware/gen_vcn_fw_header.py"
spec = importlib.util.spec_from_file_location("gen_vcn_fw_header", SCRIPT)
generator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(generator)


class GeneratorTests(unittest.TestCase):
    def test_stub_header_is_explicitly_unembedded(self):
        header = generator.render_header(None).decode()
        self.assertIn("PHX_VCN_FW_EMBEDDED 0", header)
        self.assertIn("kPhxVcnFwRawSize = 403856", header)

    def test_verified_payload_metadata_and_zlib_round_trip(self):
        payload = bytes(range(256)) * (generator.RAW_SIZE // 256) + bytes(range(generator.RAW_SIZE % 256))
        original_digest = generator.RAW_SHA256
        generator.RAW_SHA256 = hashlib.sha256(payload).digest()
        try:
            header = generator.render_header(payload).decode()
        finally:
            generator.RAW_SHA256 = original_digest
        compressed = zlib.compress(payload, level=9)
        self.assertIn("PHX_VCN_FW_EMBEDDED 1", header)
        self.assertIn(f"kPhxVcnFwCompressedSize = {len(compressed)}", header)
        self.assertEqual(zlib.decompress(compressed), payload)
        self.assertIn("kPhxVcnFwSha256[32]", header)

    def test_cli_rejects_wrong_firmware_digest(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source = root / "bad.bin"
            output = root / "out.h"
            source.write_bytes(b"x" * generator.RAW_SIZE)
            result = subprocess.run(["python3", str(SCRIPT), "--input", str(source),
                                     "--output", str(output)], capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(output.exists())

    def test_cli_rejects_tracked_source_output(self):
        result = subprocess.run(["python3", str(SCRIPT), "--emit-stub", "--output",
                                 str(SCRIPT.parents[2] / "src/forbidden.h")], capture_output=True)
        self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
