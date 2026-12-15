#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Regression tests for tools/display/gen_display_override.py (Item #81, Part 2).

CPU only: constructs temporary override roots and works on the captured 128-byte EDID
fixture; never reads or writes the live /Library, /System/Library or ColorSync paths.
"""
from __future__ import annotations

import json
import math
import plistlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "display" / "gen_display_override.py"
sys.path.insert(0, str(TOOL.parent))
import gen_display_override as gdo  # noqa: E402

CSOT_EDID_HEX = (
    "00ffffffffffff000e6f151600000000001f0104b522167803be60a3544c99260f5156"
    "00000001010101010101010101010101010101ff6b00a0a0405e603020360058d710"
    "000018fdd700a0a0405e603020360058d710000018000000fd003078cccc38010a20"
    "2020202020000000fe004d4e473030374441312d4a0a20006a"
)
CSOT_EDID = bytes.fromhex(CSOT_EDID_HEX)


def fix_edid_checksum(data: bytearray) -> bytes:
    data[127] = (-sum(data[:127])) & 0xFF
    return bytes(data)


class EdidInspectTests(unittest.TestCase):
    def test_real_csot_edid(self):
        info = gdo.inspect_edid(CSOT_EDID)
        self.assertEqual(len(CSOT_EDID), 128)
        self.assertEqual(info["vendor_id"], 0x0E6F)
        self.assertEqual(info["vendor_id"], 3695)
        self.assertEqual(info["vendor_pnp"], "CSO")
        self.assertEqual(info["product_id"], 0x1615)
        self.assertEqual(info["product_id"], 5653)
        self.assertEqual(info["width_mm"], 344)
        self.assertEqual(info["height_mm"], 215)
        diagonal_inches = math.hypot(info["width_mm"], info["height_mm"]) / 25.4
        self.assertAlmostEqual(diagonal_inches, 15.97, places=2)
        self.assertEqual(info["dtd_count"], 2)
        self.assertEqual([d["pixel_clock_khz"] for d in info["dtds"]], [276470, 552930])
        for dtd in info["dtds"]:
            self.assertEqual((dtd["h_active"], dtd["v_active"]), (2560, 1600))
            self.assertEqual((dtd["width_mm"], dtd["height_mm"]), (344, 215))
        self.assertEqual(info["panel_models"], ["MNG007DA1-J"])
        self.assertEqual(info["monitor_names"], [])
        self.assertEqual(len(info["range_limits"]), 1)
        rng = info["range_limits"][0]
        self.assertEqual((rng["min_vertical_hz"], rng["max_vertical_hz"]), (48, 120))
        self.assertEqual((rng["min_horizontal_khz"], rng["max_horizontal_khz"]), (204, 204))
        self.assertEqual(rng["max_pixel_clock_mhz"], 560)
        self.assertEqual(info["extension_count"], 0)
        self.assertEqual(info["base_checksum"], 0x6A)
        self.assertTrue(info["checksum_ok"])

    def test_rejects_bad_header_checksum_length(self):
        bad = bytearray(CSOT_EDID)
        bad[0] = 0x01
        with self.assertRaises(gdo.EdidError):
            gdo.inspect_edid(fix_edid_checksum(bad))
        bad = bytearray(CSOT_EDID)
        bad[127] ^= 0x01
        with self.assertRaises(gdo.EdidError):
            gdo.inspect_edid(bytes(bad))
        with self.assertRaises(gdo.EdidError):
            gdo.inspect_edid(CSOT_EDID[:127])
        ext = bytearray(CSOT_EDID)
        ext[126] = 1
        ext = bytearray(fix_edid_checksum(ext))
        with self.assertRaises(gdo.EdidError):
            gdo.inspect_edid(bytes(ext))


class OverrideTests(unittest.TestCase):
    def test_override_schema_path_and_plutil(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = gdo.write_override(root, 0x0E6F, 0x1615, 344, 215,
                                      "Built-in Retina Display")
            self.assertEqual(path.relative_to(root).as_posix(),
                             "DisplayVendorID-e6f/DisplayProductID-1615")
            raw = plistlib.loads(path.read_bytes())
            self.assertEqual(raw, {
                "DisplayHorizontalImageSize": 344,
                "DisplayProductID": 5653,
                "DisplayProductName": "Built-in Retina Display",
                "DisplayVendorID": 3695,
                "DisplayVerticalImageSize": 215,
            })
            report = gdo.verify_override_file(path, lint=True)
            self.assertTrue(report["ok"])
            self.assertTrue(report.get("plutil_lint_ok", False))

    def test_configurable_name_and_cli_edid_defaults(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            edid_path = tmp_path / "panel.edid"
            edid_path.write_bytes(CSOT_EDID)
            dest = tmp_path / "Overrides"
            proc = subprocess.run(
                [sys.executable, str(TOOL), "override", "--dest", str(dest),
                 "--edid", str(edid_path), "--product-name", "Color LCD", "--lint"],
                capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            report = json.loads(proc.stdout)
            self.assertTrue(report["ok"])
            path = dest / "DisplayVendorID-e6f" / "DisplayProductID-1615"
            self.assertTrue(path.exists())
            data = plistlib.loads(path.read_bytes())
            self.assertEqual(data["DisplayVendorID"], 3695)
            self.assertEqual(data["DisplayProductID"], 5653)
            self.assertEqual(data["DisplayHorizontalImageSize"], 344)
            self.assertEqual(data["DisplayVerticalImageSize"], 215)
            self.assertEqual(data["DisplayProductName"], "Color LCD")
            proc2 = subprocess.run(
                [sys.executable, str(TOOL), "verify-override", "--path", str(path), "--lint"],
                capture_output=True, text=True, check=False)
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            self.assertTrue(json.loads(proc2.stdout)["ok"])

    def test_invalid_override_inputs(self):
        with self.assertRaises(ValueError):
            gdo.build_override_dict(0, 1, 344, 215, "X")
        with self.assertRaises(ValueError):
            gdo.build_override_dict(0x0E6F, 0x1615, 0, 215, "X")
        with self.assertRaises(ValueError):
            gdo.build_override_dict(0x0E6F, 0x1615, 344, 215, "   ")
        with self.assertRaises(ValueError):
            gdo.build_override_dict(0x0E6F, 0x1615, 344, 215, "Bad\nName")

    def test_verify_override_rejects_mismatches(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = gdo.write_override(root, 0x0E6F, 0x1615, 344, 215, "Built-in Retina Display")
            data = plistlib.loads(path.read_bytes())
            data["DisplayProductName"] = "Color LCD"
            path.write_bytes(plistlib.dumps(data))
            # Filename still matches IDs; the changed name is still schema-valid.
            self.assertTrue(gdo.verify_override_file(path)["ok"])
            data["DisplayProductID"] = 0x1616
            path.write_bytes(plistlib.dumps(data))
            with self.assertRaises(ValueError):
                gdo.verify_override_file(path)   # filename no longer matches product ID
            data["DisplayProductID"] = 0x1615
            data["UnexpectedKey"] = 1
            path.write_bytes(plistlib.dumps(data))
            with self.assertRaises(ValueError):
                gdo.verify_override_file(path)


class EdidPatchTests(unittest.TestCase):
    def test_patch_real_csot_fe_to_fc_preserves_everything_else(self):
        patched, report = gdo.patch_edid_monitor_name(CSOT_EDID)
        self.assertEqual(report["action"], "converted-0xfe-to-0xfc")
        self.assertEqual(report["slot"], 3)
        self.assertEqual(len(patched), 128)
        self.assertNotEqual(patched, CSOT_EDID)
        self.assertEqual((sum(patched) & 0xFF), 0)
        # Only descriptor slot 3 and the base-block checksum changed.
        changed = [i for i in range(128) if patched[i] != CSOT_EDID[i]]
        self.assertEqual(changed, [108 + 3, 127])
        self.assertEqual(patched[108 + 3], 0xFC)
        self.assertEqual(patched[:108], CSOT_EDID[:108])
        self.assertEqual(patched[112:127], CSOT_EDID[112:127])   # payload preserved
        info = gdo.inspect_edid(patched)
        self.assertEqual(info["monitor_names"], ["MNG007DA1-J"])
        self.assertEqual(info["panel_models"], [])
        # DTDs, range limits, physical size and chromaticity are bit-for-bit identical.
        self.assertEqual(info["dtds"], gdo.inspect_edid(CSOT_EDID)["dtds"])
        self.assertEqual(info["range_limits"], gdo.inspect_edid(CSOT_EDID)["range_limits"])
        self.assertEqual((info["width_mm"], info["height_mm"]), (344, 215))
        self.assertEqual(info["chromaticity_hex"], gdo.inspect_edid(CSOT_EDID)["chromaticity_hex"])
        self.assertEqual(info["extension_count"], 0)
        self.assertTrue(report["verification"]["ok"])
        self.assertEqual(report["verification"]["changed_slots"], [3])
        self.assertTrue(all(report["verification"]["invariants"].values()))

    def test_patch_custom_short_name_and_padding(self):
        patched, report = gdo.patch_edid_monitor_name(CSOT_EDID, "Panel16")
        self.assertEqual(report["action"], "converted-0xfe-to-0xfc")
        self.assertEqual(gdo.inspect_edid(patched)["monitor_names"], ["Panel16"])
        slot = patched[108:126]
        self.assertEqual(slot[3], 0xFC)
        payload = slot[5:18]
        self.assertEqual(payload[:7], b"Panel16")
        self.assertEqual(payload[7], 0x0A)
        self.assertEqual(payload[8:], b" " * 5)
        self.assertTrue(report["verification"]["ok"])

    def test_patch_rejects_bad_names(self):
        with self.assertRaises(gdo.EdidError):
            gdo.patch_edid_monitor_name(CSOT_EDID, "This name is too long")
        with self.assertRaises(gdo.EdidError):
            gdo.patch_edid_monitor_name(CSOT_EDID, "Ünicode")

    def test_dummy_slot_and_existing_fc_and_refusals(self):
        # Replace the 0xFE descriptor with an unused 0x10 dummy descriptor.
        dummy = bytearray(CSOT_EDID)
        dummy[108:126] = bytes([0x00, 0x00, 0x00, 0x10, 0x00]) + bytes(13)
        dummy = bytearray(fix_edid_checksum(dummy))
        info = gdo.inspect_edid(bytes(dummy))
        self.assertEqual(info["panel_models"], [])
        self.assertEqual(info["monitor_names"], [])
        patched, report = gdo.patch_edid_monitor_name(bytes(dummy), "Color LCD")
        self.assertEqual(report["action"], "added-0xfc-in-dummy-slot")
        self.assertEqual(report["slot"], 3)
        self.assertEqual(gdo.inspect_edid(patched)["monitor_names"], ["Color LCD"])
        self.assertTrue(report["verification"]["ok"])
        with self.assertRaises(gdo.EdidError):
            gdo.patch_edid_monitor_name(bytes(dummy))   # no name supplied for a dummy slot

        # Existing 0xFC: no-name patch is a verified no-op; a supplied name rewrites it.
        existing, first = gdo.patch_edid_monitor_name(CSOT_EDID)
        noop, report2 = gdo.patch_edid_monitor_name(existing)
        self.assertFalse(report2["changed"])
        self.assertEqual(report2["action"], "already-monitor-name")
        self.assertEqual(noop, existing)
        self.assertTrue(report2["verification"]["ok"])
        renamed, report3 = gdo.patch_edid_monitor_name(existing, "Renamed")
        self.assertEqual(report3["action"], "rewrote-existing-0xfc")
        self.assertEqual(gdo.inspect_edid(renamed)["monitor_names"], ["Renamed"])
        self.assertTrue(first["verification"]["ok"])
        self.assertTrue(report3["verification"]["ok"])

        # No name slot at all: all four descriptors are DTDs (duplicate first two).
        no_slot = bytearray(CSOT_EDID)
        no_slot[90:126] = CSOT_EDID[54:90]
        no_slot = bytearray(fix_edid_checksum(no_slot))
        with self.assertRaises(gdo.EdidError):
            gdo.patch_edid_monitor_name(bytes(no_slot), "Name")

    def test_verify_edid_patch_detects_invariants_and_checksum_tampering(self):
        patched, _ = gdo.patch_edid_monitor_name(CSOT_EDID)
        self.assertTrue(gdo.verify_edid_patch(CSOT_EDID, patched)["ok"])

        def mutate(offset, value):
            b = bytearray(patched)
            b[offset] = value
            return fix_edid_checksum(b)

        # DTD changed -> invariant false.
        r = gdo.verify_edid_patch(CSOT_EDID, mutate(54 + 12, patched[54 + 12] ^ 1))
        self.assertFalse(r["ok"])
        self.assertFalse(r["invariants"]["dtds"])
        # Range-limits descriptor changed -> invariant false.
        r = gdo.verify_edid_patch(CSOT_EDID, mutate(90 + 5, patched[90 + 5] ^ 1))
        self.assertFalse(r["ok"])
        self.assertFalse(r["invariants"]["range_limits"])
        # Physical size byte changed -> invariant false.
        r = gdo.verify_edid_patch(CSOT_EDID, mutate(21, patched[21] ^ 1))
        self.assertFalse(r["ok"])
        self.assertFalse(r["invariants"]["physical_size"])
        # Chromaticity changed -> invariant false.
        r = gdo.verify_edid_patch(CSOT_EDID, mutate(25, patched[25] ^ 1))
        self.assertFalse(r["ok"])
        self.assertFalse(r["invariants"]["chromaticity"])
        # Header/IDs/extension count changed -> invariant false.
        r = gdo.verify_edid_patch(CSOT_EDID, mutate(8, patched[8] ^ 1))
        self.assertFalse(r["invariants"]["ids_and_serial"])
        r = gdo.verify_edid_patch(CSOT_EDID, mutate(126, 1))
        self.assertFalse(r["invariants"]["extension_count"])
        # Checksum byte left stale after a descriptor change -> rejected.
        bad_cksum = bytearray(patched)
        bad_cksum[127] ^= 0x01
        r = gdo.verify_edid_patch(CSOT_EDID, bytes(bad_cksum))
        self.assertFalse(r["ok"])
        self.assertFalse(r["checksum_recomputed"])
        # Changing a second descriptor slot is not a valid single-slot name patch.
        two_slots = bytearray(patched)
        two_slots[54] ^= 1
        r = gdo.verify_edid_patch(CSOT_EDID, fix_edid_checksum(two_slots))
        self.assertFalse(r["ok"])
        self.assertFalse(r["valid_change"])
        # Extension block changed when the original carries one is rejected too.
        ext_before = bytearray(CSOT_EDID) + bytes(128)
        ext_before[126] = 1
        ext_before = bytearray(fix_edid_checksum(ext_before))
        ext_after, _ = gdo.patch_edid_monitor_name(bytes(ext_before))
        self.assertEqual(ext_after[128:], bytes(128))
        ext_tampered = bytearray(ext_after)
        ext_tampered[128] = 0x02
        r = gdo.verify_edid_patch(bytes(ext_before), bytes(ext_tampered))
        self.assertFalse(r["invariants"]["extensions"])

    def test_patch_cli_and_inspect_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            src = tmp_path / "in.edid"
            dst = tmp_path / "out.edid"
            src.write_bytes(CSOT_EDID)
            proc = subprocess.run(
                [sys.executable, str(TOOL), "inspect-edid", "--edid", str(src)],
                capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(json.loads(proc.stdout)["vendor_id"], 0x0E6F)
            proc = subprocess.run(
                [sys.executable, str(TOOL), "patch-edid", "--in", str(src),
                 "--out", str(dst)],
                capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            report = json.loads(proc.stdout)
            self.assertTrue(report["ok"])
            self.assertEqual(dst.read_bytes(), gdo.patch_edid_monitor_name(CSOT_EDID)[0])
            # Invalid input fails with a nonzero status and no output file.
            bad = tmp_path / "bad.edid"
            bad.write_bytes(CSOT_EDID[:-1])
            proc = subprocess.run(
                [sys.executable, str(TOOL), "patch-edid", "--in", str(bad),
                 "--out", str(tmp_path / "bad-out.edid")],
                capture_output=True, text=True, check=False)
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("error:", proc.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
