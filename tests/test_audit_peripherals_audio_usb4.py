#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Offline unit tests for tools/audit_peripherals_audio_usb4.py.

Tests:
  - Built-in offline synthetic Phoenix/Hawk Point fixture parsing (all 4 domains)
  - Finding generation (ACP unbound, HDEF layout-id mismatch, DCN HDAU unbound,
    USB4 NHI unbound, XHC1 companion asymmetry, >15 port controller alert)
  - PII scrubber coverage (UUIDs, MACs, emails, IPv4, Apple serials, private
    /Users/<name> paths while preserving /Users/Shared, sensitive dict keys)
  - Protected system path write refusal
  - JSON and Markdown CLI modes
"""
from __future__ import annotations

import contextlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import audit_peripherals_audio_usb4 as audit  # noqa: E402


class TestPIIScrubber(unittest.TestCase):
    def test_scrubs_uuid_mac_email_ip_serial(self) -> None:
        raw = (
            "IOPlatformUUID=12345678-9ABC-DEF0-1234-56789ABCDEF0 "
            "MAC=aa:bb:cc:dd:ee:ff alt=AA-BB-CC-DD-EE-11 "
            "user=alice@example.org ip=192.168.1.42 "
            "SerialNumber: C02XYZ123456"
        )
        scrubbed = audit.scrub_text(raw)
        self.assertNotIn("12345678-9ABC-DEF0-1234-56789ABCDEF0", scrubbed)
        self.assertNotIn("aa:bb:cc:dd:ee:ff", scrubbed)
        self.assertNotIn("AA-BB-CC-DD-EE-11", scrubbed)
        self.assertNotIn("alice@example.org", scrubbed)
        self.assertNotIn("192.168.1.42", scrubbed)
        self.assertNotIn("C02XYZ123456", scrubbed)
        self.assertIn("<REDACTED_UUID>", scrubbed)
        self.assertIn("<REDACTED_MAC>", scrubbed)
        self.assertIn("<REDACTED_EMAIL>", scrubbed)
        self.assertIn("<REDACTED_IP>", scrubbed)
        self.assertIn("<REDACTED_SERIAL>", scrubbed)

    def test_scrubs_private_user_paths_but_preserves_users_shared(self) -> None:
        raw = (
            "repo=/Users/alice/dev/nullarc "
            "home=/home/bob/work "
            "win=C:\\Users\\charlie\\Desktop "
            "shared=/Users/Shared/phx-v2/startup"
        )
        scrubbed = audit.scrub_text(raw)
        self.assertNotIn("alice", scrubbed)
        self.assertNotIn("bob", scrubbed)
        self.assertNotIn("charlie", scrubbed)
        self.assertIn("/Users/<REDACTED_USER>/dev/nullarc", scrubbed)
        self.assertIn("/home/<REDACTED_USER>/work", scrubbed)
        self.assertIn("C:\\Users\\<REDACTED_USER>\\Desktop", scrubbed)
        self.assertIn("/Users/Shared/phx-v2/startup", scrubbed)

    def test_scrub_obj_redacts_sensitive_keys_and_extra_tokens(self) -> None:
        payload = {
            "IOPlatformSerialNumber": "FVF123456789",
            "IOPlatformUUID": "ABCDEF01-2345-6789-ABCD-EF0123456789",
            "mac-address": "00:11:22:33:44:55",
            "kUSBSerialNumberString": "SN-999999",
            "safe_note": "running on secret-host-01 at /Users/jdoe/file.txt",
            "nested": [{"MLB": "C0299999999999999", "pci_id": "1022:15e2"}],
        }
        cleaned = audit.scrub_obj(payload, extra_tokens=["secret-host-01"])
        self.assertEqual(cleaned["IOPlatformSerialNumber"], "<REDACTED>")
        self.assertEqual(cleaned["IOPlatformUUID"], "<REDACTED>")
        self.assertEqual(cleaned["mac-address"], "<REDACTED>")
        self.assertEqual(cleaned["kUSBSerialNumberString"], "<REDACTED>")
        self.assertNotIn("secret-host-01", cleaned["safe_note"])
        self.assertNotIn("jdoe", cleaned["safe_note"])
        self.assertEqual(cleaned["nested"][0]["MLB"], "<REDACTED>")
        self.assertEqual(cleaned["nested"][0]["pci_id"], "1022:15e2")


class TestOfflineFixtureAudit(unittest.TestCase):
    def setUp(self) -> None:
        self.report = audit.run_offline_audit()

    def test_schema_and_mode(self) -> None:
        self.assertEqual(self.report["schema_version"], audit.SCHEMA_VERSION)
        self.assertEqual(self.report["mode"], "offline_builtin_fixture")

    def test_acp_pdm_domain(self) -> None:
        acp = self.report["domains"]["acp_pdm_mic"]
        self.assertTrue(acp["present"])
        self.assertFalse(acp["driver_attached"])
        self.assertEqual(acp["pci_device"]["pci_id"], "1022:15e2")
        self.assertEqual(acp["revision_hex"], "0x63")
        self.assertIn("ACP 6.3", acp["generation"])
        self.assertIn("acp63", acp["linux_driver"])
        child_names = [c["name"] for c in acp["acpi_children"]]
        self.assertEqual(child_names, ["HDA0", "I2SC", "SDWC", "SDWS", "USBS"])

    def test_analog_hda_applealc_domain(self) -> None:
        hda = self.report["domains"]["analog_hda_applealc"]
        self.assertTrue(hda["present"])
        self.assertTrue(hda["controller_attached"])
        self.assertEqual(hda["pci_device"]["pci_id"], "1022:15e3")
        self.assertEqual(hda["codec"]["vendor_product_id"], "0x10ec:0x0257")
        self.assertEqual(hda["codec"]["name"], "Realtek ALC257")
        self.assertEqual(hda["layout_id"], 7)
        self.assertEqual(hda["alc_layout_id"], 11)
        self.assertEqual(hda["hda_gfx"], "onboard-1")
        self.assertEqual(hda["active_profile"]["layout_id"], 7)
        self.assertEqual(hda["verb_nids"], ["0x12", "0x14", "0x19", "0x21"])
        dirs = sorted(e["direction"] for e in hda["engines"])
        self.assertEqual(dirs, ["input", "output"])

    def test_dcn_hdmi_dp_azalia_domain(self) -> None:
        az = self.report["domains"]["dcn_hdmi_dp_azalia"]
        self.assertTrue(az["present"])
        self.assertFalse(az["driver_attached"])
        self.assertEqual(az["pci_device"]["pci_id"], "1002:1640")
        self.assertEqual(az["layout_id"], 7)
        self.assertIsNone(az["hda_gfx"])
        self.assertEqual(az["igpu_pci_id"], "1002:1900")
        self.assertEqual(az["igpu_hda_gfx"], "onboard-1")
        self.assertEqual(az["phx_fb_count"], 1)

    def test_usb4_typec_domain(self) -> None:
        usb = self.report["domains"]["usb4_typec_topology"]
        self.assertTrue(usb["ucsi_ubtc_present"])
        self.assertEqual(usb["total_mapped_ports"], 13)
        self.assertEqual(len(usb["controllers"]), 4)
        self.assertEqual(len(usb["usb4_nhi"]), 1)
        self.assertEqual(usb["usb4_nhi"][0]["pci_id"], "1022:1669")
        self.assertFalse(usb["usb4_nhi"][0]["driver_attached"])
        self.assertEqual(len(usb["usb4_pcie_bridges"]), 1)
        self.assertEqual(usb["usb4_pcie_bridges"][0]["pci_id"], "1022:14ef")
        self.assertEqual(usb["usbx_power_properties"]["kUSBSleepPowerSupply"], 5100)
        self.assertEqual(usb["usbx_power_properties"]["kUSBSleepPortCurrentLimit"], 2100)
        self.assertEqual(usb["port_connector_counts"]["Type-C + Sw (Muxed)"], 4)

    def test_expected_findings_emitted(self) -> None:
        ids = {f["id"] for f in self.report["findings"]}
        self.assertIn("ACP_PDM_NO_DRIVER", ids)
        self.assertIn("HDEF_LAYOUT_ID_MISMATCH", ids)
        self.assertIn("TAHOE_APPLEHDA_RESTORATION_ACTIVE", ids)
        self.assertIn("DCN_AZALIA_HDAU_UNBOUND", ids)
        self.assertIn("USB4_NHI_UNBOUND", ids)
        self.assertIn("XHC1_COMPANION_CONNECTOR_ASYMMETRY", ids)


class TestEdgeCasesAndCLI(unittest.TestCase):
    def test_over_15_port_controller_triggers_finding(self) -> None:
        def u32(val: int) -> bytes:
            return val.to_bytes(4, "little")

        ports = [
            {
                "IORegistryEntryName": f"HS{i:02d}",
                "IOObjectClass": "AppleUSB20XHCIPort",
                "port": u32(i),
                "UsbConnector": 3,
            }
            for i in range(1, 17)
        ]
        tree = {
            "IORegistryEntryName": "Root",
            "IOObjectClass": "IORegistryEntry",
            "IORegistryEntryChildren": [
                {
                    "IORegistryEntryName": "XHC0",
                    "IOObjectClass": "IOPCIDevice",
                    "vendor-id": u32(0x1022),
                    "device-id": u32(0x15B9),
                    "class-code": u32(0x0C0330),
                    "revision-id": u32(0),
                    "IORegistryEntryChildren": [
                        {
                            "IORegistryEntryName": "XHC0",
                            "IOObjectClass": "AppleUSBXHCIPCI",
                            "port-count": u32(16),
                            "IORegistryEntryChildren": ports,
                        }
                    ],
                }
            ],
        }
        report = audit.parse_ioservice_tree(tree)
        ids = {f["id"] for f in report["findings"]}
        self.assertIn("USB_PORT_LIMIT_WARNING", ids)

    def test_refuses_protected_output_paths(self) -> None:
        for bad in ("/System/Library/report.json", "/Volumes/EFI/report.json", "/Users/Shared/phx-v2/startup/x.json"):
            with self.assertRaises(ValueError):
                audit._validate_output_path(bad)

    def test_cli_offline_json_and_markdown(self) -> None:
        buf_json = io.StringIO()
        with contextlib.redirect_stdout(buf_json):
            rc = audit.main(["--offline", "--json"])
        self.assertEqual(rc, 0)
        parsed = json.loads(buf_json.getvalue())
        self.assertEqual(parsed["schema_version"], audit.SCHEMA_VERSION)

        buf_md = io.StringIO()
        with contextlib.redirect_stdout(buf_md):
            rc = audit.main(["--offline", "--markdown"])
        self.assertEqual(rc, 0)
        md = buf_md.getvalue()
        self.assertIn("# NullArc Peripherals Audit Report (Sanitized)", md)
        self.assertIn("1022:15e2", md)
        self.assertIn("1002:1640", md)
        self.assertIn("1022:1669", md)

    def test_cli_custom_fixture_and_safe_output_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fixture_path = Path(td) / "fixture.json"
            out_path = Path(td) / "report.json"
            fixture_data = {
                "service_tree": {
                    "IORegistryEntryName": "Root",
                    "IOObjectClass": "IORegistryEntry",
                    "IORegistryEntryChildren": [
                        {
                            "IORegistryEntryName": "ACP",
                            "IOObjectClass": "IOPCIDevice",
                            "vendor-id": 0x1022,
                            "device-id": 0x15E2,
                            "class-code": 0x048000,
                            "revision-id": 0x60,
                            "acpi-path": "/Users/private_user/fake",
                            "IOPlatformUUID": "11111111-2222-3333-4444-555555555555",
                        }
                    ],
                },
                "loaded_kexts": ["as.vit9696.Lilu"],
                "os_info": {"product_version": "26.x"},
            }
            fixture_path.write_text(json.dumps(fixture_data), encoding="utf-8")
            rc = audit.main(["--fixture", str(fixture_path), "--json", "--output", str(out_path)])
            self.assertEqual(rc, 0)
            written = out_path.read_text(encoding="utf-8")
            self.assertNotIn("private_user", written)
            self.assertNotIn("11111111-2222-3333-4444-555555555555", written)
            parsed = json.loads(written)
            self.assertEqual(parsed["domains"]["acp_pdm_mic"]["revision_hex"], "0x60")
            self.assertIn("ACP 6.0", parsed["domains"]["acp_pdm_mic"]["generation"])


if __name__ == "__main__":
    unittest.main()
