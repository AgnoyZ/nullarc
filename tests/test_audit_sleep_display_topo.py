#!/usr/bin/env python3
"""Offline unit tests for tools/audit_sleep_display_topo.py.

Uses 100% synthetic fixtures (no live ioreg/pmset/sysctl execution required) to
verify all parsers, FADT decoding, readiness classification, Markdown/JSON
rendering, and strict PII scrubbing.
"""

from __future__ import annotations

import json
import os
import plistlib
import sys
import unittest
from pathlib import Path
from typing import Dict, Sequence, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))

import audit_sleep_display_topo as audit  # noqa: E402


def _make_fadt(flags: int, rev: int = 6) -> bytes:
    buf = bytearray(276)
    buf[0:4] = b"FACP"
    buf[8] = rev
    buf[112:116] = int(flags).to_bytes(4, "little")
    return bytes(buf)


def _plist_bytes(obj: object) -> bytes:
    return plistlib.dumps(obj, fmt=plistlib.FMT_XML)


class TestPiiScrubber(unittest.TestCase):
    def test_scrubs_uuids_macs_home_paths_serials_and_literals(self) -> None:
        raw = (
            "User=/Users/alice_dev/src/nullarc "
            "UUID=92C855E5-9A46-4994-AD33-27376A0CA4CE "
            "MAC=aa:bb:cc:dd:ee:ff "
            "SerialNumber: C02XYZ123456 "
            "Host=alice-laptop.local"
        )
        lits = audit.build_extra_redactions(username="alice_dev", hostname="alice-laptop.local")
        scrubbed = audit.scrub_text(raw, lits)

        self.assertNotIn("alice_dev", scrubbed)
        self.assertNotIn("alice-laptop", scrubbed)
        self.assertNotIn("92C855E5-9A46-4994-AD33-27376A0CA4CE", scrubbed)
        self.assertNotIn("aa:bb:cc:dd:ee:ff", scrubbed)
        self.assertNotIn("C02XYZ123456", scrubbed)
        self.assertIn("/Users/<redacted>/src/nullarc", scrubbed)
        self.assertIn("<redacted-uuid>", scrubbed)
        self.assertIn("<redacted-mac>", scrubbed)

    def test_sanitize_obj_drops_sensitive_keys_and_scrubs_nested_values(self) -> None:
        payload = {
            "IOPlatformSerialNumber": "C02FAKE99999",
            "IOPlatformUUID": "11111111-2222-3333-4444-555555555555",
            "board-serial": "MLB1234567890",
            "mac-address": "01:23:45:67:89:ab",
            "safe_node": {
                "path": "/Users/secretuser/Desktop/dump.log",
                "nested_uuid": "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee",
                "raw_blob": b"\xde\xad\xbe\xef",
                "count": 42,
            },
        }
        cleaned = audit.sanitize_obj(payload, ["secretuser"])
        self.assertNotIn("IOPlatformSerialNumber", cleaned)
        self.assertNotIn("IOPlatformUUID", cleaned)
        self.assertNotIn("board-serial", cleaned)
        self.assertNotIn("mac-address", cleaned)
        self.assertNotIn("nested_uuid", cleaned["safe_node"])
        self.assertEqual(cleaned["safe_node"]["path"], "/Users/<redacted>/Desktop/dump.log")
        self.assertEqual(cleaned["safe_node"]["raw_blob"], "<4B>")
        self.assertEqual(cleaned["safe_node"]["count"], 42)


class TestParsers(unittest.TestCase):
    def test_parse_fadt_flags_s0ix_set(self) -> None:
        flags = (1 << 21) | (1 << 16) | (1 << 10) | (1 << 4)
        decoded = audit.parse_fadt_flags(_make_fadt(flags))
        self.assertTrue(decoded["available"])
        self.assertEqual(decoded["revision"], 6)
        self.assertTrue(decoded["low_power_s0_idle_capable"])
        self.assertFalse(decoded["hw_reduced_acpi"])
        self.assertTrue(decoded["s4_rtc_sts_valid"])
        self.assertTrue(decoded["reset_reg_sup"])
        self.assertTrue(decoded["pwr_button_control_method"])
        self.assertFalse(decoded["slp_button_control_method"])

    def test_parse_fadt_truncated_fails_closed(self) -> None:
        decoded = audit.parse_fadt_flags(b"FACPshort")
        self.assertFalse(decoded["available"])

    def test_parse_pmset_settings_capabilities_assertions(self) -> None:
        pmset_g = """
System-wide power settings:
 SleepDisabled\t\t0
Currently in use:
 standby              0
 hibernatefile        /var/vm/sleepimage
 sleep                0 (sleep prevented by caffeinate, UURemote)
 hibernatemode        0
 displaysleep         10
"""
        parsed_g = audit.parse_pmset_settings(pmset_g)
        self.assertEqual(parsed_g["settings"]["SleepDisabled"], 0)
        self.assertEqual(parsed_g["settings"]["hibernatemode"], 0)
        self.assertEqual(parsed_g["settings"]["sleep"], 0)
        self.assertEqual(parsed_g["settings"]["displaysleep"], 10)
        self.assertEqual(parsed_g["sleep_preventers"], ["caffeinate", "UURemote"])

        pmset_cap = """
Capabilities for AC Power:
 displaysleep
 sleep
 hibernatemode
 standby
"""
        self.assertEqual(
            audit.parse_pmset_capabilities(pmset_cap),
            ["displaysleep", "hibernatemode", "sleep", "standby"],
        )

        pmset_assert = """
Assertion status system-wide:
   PreventSystemSleep             1
   UserIsActive                   1
Listed by owning process:
   pid 42(caffeinate): [0x1] 00:10:00 PreventSystemSleep named: "test"
Kernel Assertions: 0x4=USB
   id=501  level=255 0x4=USB creat=2026/12/18 14:28 description=com.apple.usb.externaldevice.60300000 owner=Mouse
Idle sleep preventers: IODisplayWrangler
"""
        parsed_a = audit.parse_pmset_assertions(pmset_assert)
        self.assertEqual(parsed_a["system_wide"]["PreventSystemSleep"], 1)
        self.assertEqual(parsed_a["process_assertions"][0]["process"], "caffeinate")
        self.assertEqual(parsed_a["kernel_assertions"], ["com.apple.usb.externaldevice.60300000"])
        self.assertEqual(parsed_a["idle_sleep_preventers"], ["IODisplayWrangler"])

    def test_parse_acpi_platform_expert_with_exposed_tables(self) -> None:
        dsdt = b"DSDT_HEADER__S0__S4__S5_XS3__PRW_AMDI0030_ATIF_AFN7_PRW"
        plist = _plist_bytes(
            [
                {
                    "IOObjectClass": "AppleACPIPlatformExpert",
                    "ACPI Statistics": {"MethodCount": 1234, "SciCount": 56, "GpeCount": 56},
                    "ACPI Tables": {
                        "FACP": _make_fadt((1 << 21) | (1 << 16)),
                        "DSDT": dsdt,
                    },
                }
            ]
        )
        res = audit.parse_acpi_platform_expert(plist)
        self.assertTrue(res["acpi_tables_exposed_unprivileged"])
        self.assertTrue(res["fadt"]["low_power_s0_idle_capable"])
        self.assertEqual(res["dsdt_markers"]["XS3_"], 1)
        self.assertEqual(res["dsdt_markers"]["_PRW"], 2)
        self.assertNotIn("_S3_", res["dsdt_markers"])
        self.assertEqual(res["acpi_statistics"]["MethodCount"], 1234)

    def test_parse_acpi_plane_and_pci_topology(self) -> None:
        acpi_plane = _plist_bytes(
            [
                {
                    "IORegistryEntryName": "Root",
                    "IORegistryEntryChildren": [
                        {
                            "IORegistryEntryName": "_SB",
                            "IORegistryEntryChildren": [
                                {
                                    "IORegistryEntryName": "GPIO",
                                    "name": b"AMDI0030\x00",
                                    "compatible": b"AMDI0030\x00",
                                    "_STA": 15,
                                },
                                {
                                    "IORegistryEntryName": "PPKG",
                                    "name": b"AMDI0052\x00",
                                    "_STA": 15,
                                },
                                {
                                    "IORegistryEntryName": "LID0",
                                    "name": b"PNP0C0D\x00",
                                    "_STA": 15,
                                },
                                {
                                    "IORegistryEntryName": "UBTC",
                                    "name": b"USBC000\x00",
                                    "compatible": b"PNP0CA0\x00",
                                    "_STA": 15,
                                    "IORegistryEntryChildren": [
                                        {"IORegistryEntryName": "CR01"},
                                        {"IORegistryEntryName": "CR02"},
                                    ],
                                },
                                {
                                    "IORegistryEntryName": "GP19",
                                    "IORegistryEntryChildren": [
                                        {
                                            "IORegistryEntryName": "NHI1",
                                            "acpi-wake-gpe": 26,
                                            "_STA": 15,
                                        }
                                    ],
                                },
                                {
                                    "IORegistryEntryName": "VGA",
                                    "_ADR": 0,
                                    "_STA": 15,
                                    "IORegistryEntryChildren": [
                                        {"IORegistryEntryName": "LCD", "_ADR": 0x110, "_STA": -1}
                                    ],
                                },
                            ],
                        }
                    ],
                }
            ]
        )
        parsed = audit.parse_acpi_plane(acpi_plane)
        self.assertIsNotNone(parsed["gpio_controller"])
        self.assertEqual(parsed["gpio_controller"]["hid"], "AMDI0030")
        self.assertEqual(len(parsed["wake_sources"]), 1)
        self.assertEqual(parsed["wake_sources"][0]["gpe"], 26)
        self.assertEqual(parsed["typec_ucsi_node"]["connectors"], ["CR01", "CR02"])
        self.assertEqual(len(parsed["vga_acpi_children"]), 2)

        pci_plist = _plist_bytes(
            [
                {
                    "IOObjectClass": "IOPCIDevice",
                    "IORegistryEntryName": "GP17",
                    "vendor-id": (0x1022).to_bytes(4, "little"),
                    "device-id": (0x14EB).to_bytes(4, "little"),
                    "class-code": (0x060400).to_bytes(4, "little"),
                    "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001",
                    "IORegistryEntryChildren": [
                        {
                            "IOObjectClass": "IOPCI2PCIBridge",
                            "IORegistryEntryChildren": [
                                {
                                    "IOObjectClass": "IOPCIDevice",
                                    "IORegistryEntryName": "VGA",
                                    "vendor-id": (0x1002).to_bytes(4, "little"),
                                    "device-id": (0x1900).to_bytes(4, "little"),
                                    "class-code": (0x030000).to_bytes(4, "little"),
                                    "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001/VGA@0",
                                    "IORegistryEntryChildren": [
                                        {"IOObjectClass": "PhxBringup"},
                                        {"IOObjectClass": "PhxAMDFB"},
                                    ],
                                }
                            ],
                        }
                    ],
                }
            ]
        )
        devs = audit.parse_pci_gpu_usb4_branch(pci_plist)
        self.assertEqual(len(devs), 2)
        self.assertEqual(devs[1]["name"], "VGA")
        self.assertEqual(devs[1]["vendor_id"], "0x1002")
        self.assertEqual(devs[1]["device_id"], "0x1900")
        self.assertEqual(devs[1]["attached_drivers"], ["PhxAMDFB", "PhxBringup"])


class TestEndToEndSyntheticCollection(unittest.TestCase):
    def test_collect_host_report_and_render_markdown_zero_pii_leak(self) -> None:
        responses: Dict[Tuple[str, ...], bytes] = {
            ("pmset", "-g"): b"System-wide power settings:\n SleepDisabled 0\nCurrently in use:\n standby 0\n hibernatemode 0\n sleep 0 (sleep prevented by caffeinate)\n displaysleep 0\n",
            ("pmset", "-g", "cap"): b"Capabilities for AC Power:\n displaysleep\n sleep\n hibernatemode\n",
            ("pmset", "-g", "assertions"): b"Assertion status system-wide:\n PreventSystemSleep 1\nIdle sleep preventers: IODisplayWrangler\n",
            ("ioreg", "-a", "-l", "-r", "-c", "IOPMrootDomain", "-d", "1"): _plist_bytes(
                [
                    {
                        "IOObjectClass": "IOPMrootDomain",
                        "IOSleepSupported": True,
                        "SleepDisabled": False,
                        "AppleClamshellCausesSleep": True,
                        "Hibernate Mode": 0,
                        "Standby Enabled": False,
                        "Standby Delay": 10800,
                        "Wake Type": "UserActivity Assertion",
                        "IOPlatformSerialNumber": "SECRET_SERIAL_9999",
                        "Supported Features": {"DeepSleep": 1, "Hibernation": 1},
                    }
                ]
            ),
            ("ioreg", "-a", "-l", "-r", "-n", "AppleACPIPlatformExpert", "-d", "1"): _plist_bytes(
                [
                    {
                        "IOObjectClass": "AppleACPIPlatformExpert",
                        "ACPI Statistics": {"MethodCount": 5000, "SciCount": 120, "GpeCount": 120},
                    }
                ]
            ),
            ("ioreg", "-a", "-l", "-p", "IOACPIPlane"): _plist_bytes(
                [
                    {
                        "IORegistryEntryName": "GPIO",
                        "name": b"AMDI0030\x00",
                        "compatible": b"AMDI0030\x00",
                        "_STA": 15,
                    },
                    {
                        "IORegistryEntryName": "UBTC",
                        "name": b"USBC000\x00",
                        "compatible": b"PNP0CA0\x00",
                        "_STA": 15,
                        "IORegistryEntryChildren": [{"IORegistryEntryName": "CR01"}],
                    },
                ]
            ),
            ("ioreg", "-a", "-l", "-p", "IOService", "-n", "GP19", "-r"): _plist_bytes(
                [
                    {
                        "IOObjectClass": "IOPCIDevice",
                        "IORegistryEntryName": "NHI1",
                        "vendor-id": (0x1022).to_bytes(4, "little"),
                        "device-id": (0x1669).to_bytes(4, "little"),
                        "class-code": (0x0C0340).to_bytes(4, "little"),
                        "IORegistryEntryChildren": [],
                    }
                ]
            ),
            ("ioreg", "-a", "-l", "-r", "-c", "PhxAMDFB", "-d", "1"): _plist_bytes(
                [
                    {
                        "IOObjectClass": "PhxAMDFB",
                        "IORegistryEntryName": "PhxAMDFB",
                        "IOFBDependentIndex": 0,
                        "built-in": b"",
                        "PhxFBWidth": 2560,
                        "PhxFBHeight": 1600,
                        "PhxFBRefreshMilliHz": 120000,
                        "PhxFBEstimatedPixelClock": 552921600,
                        "PhxFBDrrSupported": 1,
                        "PhxFBBacklightDiag": "user=512 active=512 pwr=1",
                    }
                ]
            ),
            ("ioreg", "-a", "-l", "-r", "-c", "PhxBringup", "-d", "1"): _plist_bytes(
                [
                    {
                        "IOObjectClass": "PhxBringup",
                        "phx-build": 36,
                        "phx-stage": "V2",
                        "phx-fb-size": 4294967296,
                        "phx-fb-aper-len": 268435456,
                    }
                ]
            ),
        }

        def fake_runner(argv: Sequence[str]) -> Tuple[int, bytes, bytes]:
            key = tuple(argv)
            if key in responses:
                return 0, responses[key], b""
            if argv and argv[0] == "sysctl":
                return (
                    0,
                    (
                        "machdep.cpu.brand_string: AMD Ryzen 7 8845H w/ Radeon 780M Graphics\n"
                        "kern.osproductversion: 26.7.2\n"
                        "kern.osversion: 25G332\n"
                        "hw.ncpu: 16\n"
                        "hw.memsize: 34359738368\n"
                        "debug.phx_gfxoff: 0\n"
                        "debug.phxfb_zerocopy: 1\n"
                        "kern.bootsessionuuid: 99999999-8888-7777-6666-555555555555\n"
                    ).encode("utf-8"),
                    b"",
                )
            return 0, _plist_bytes([]), b""

        report = audit.collect_host_report(
            runner=fake_runner,
            extra_literals=["fakeuser", "fakehost.local"],
        )
        as_json = json.dumps(report, sort_keys=True)
        self.assertNotIn("SECRET_SERIAL_9999", as_json)
        self.assertNotIn("99999999-8888-7777-6666-555555555555", as_json)
        self.assertEqual(report["schema_version"], audit.SCHEMA_VERSION)
        self.assertTrue(report["read_only"])
        self.assertTrue(report["sanitized"])
        self.assertEqual(report["host"]["memory_gib"], 32)
        self.assertEqual(report["assessment"]["usb4_nhi_count"], 1)
        self.assertFalse(report["assessment"]["usb4_nhi_driver_attached"])
        self.assertEqual(report["assessment"]["framebuffer_count"], 1)

        md = audit.render_markdown(report)
        self.assertIn("# NullArc Sleep & External Display Topology Audit (Sanitized)", md)
        self.assertIn("0x1022:0x1669", md)
        self.assertIn("2560x1600", md)
        self.assertNotIn("SECRET_SERIAL_9999", md)


if __name__ == "__main__":
    unittest.main()
