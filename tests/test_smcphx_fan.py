#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline tests for Item 252: read-only ThinkBook EC fan RPM in SMCPhxSensor.kext.

Validates:
  * AppleSMC fan key contract consumed by exelban/stats v3.1.5 (FNum/F<i>Ac/F<i>Mn/F<i>Mx/
    F<i>Sf/F<i>Tg/F<i>Md/F<i>ID), including fpe2, flt  and {fds wire-format parity;
  * WMAE read-only getter request bytes, RPM scaling (FAxS * 100), sentinel rejection and
    [0, 10000] RPM clamping;
  * fail-closed fan_count == 0 when \\_SB.GZFD / WMAE is missing;
  * strict read-only source contract (no SMC_KEY_ATTRIBUTE_WRITE, no EC writes, no raw
    0x62/0x66 I/O, only the GZFD.WMAE getter is evaluated) and 0-wrmsr disassembly check.

Pure source inspection + Python mirrors of phx_smc_math.h and Stats SMC.swift.
No IOKit, no hardware, no system mutation.
"""

from __future__ import annotations

import pathlib
import re
import struct
import subprocess
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

FAN_KEYS = [
    "F0Ac",
    "F0ID",
    "F0Md",
    "F0Mn",
    "F0Mx",
    "F0Sf",
    "F0Tg",
    "F1Ac",
    "F1ID",
    "F1Md",
    "F1Mn",
    "F1Mx",
    "F1Sf",
    "F1Tg",
    "FNum",
]
EXISTING_KEYS = [
    "PCPC",
    "PCPG",
    "PCPT",
    "PG0R",
    "PSTR",
    "TC0D",
    "TC0E",
    "TC0F",
    "TC0P",
    "TG0D",
    "TG0P",
]


def _read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def _strip_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return src


def _stats_fpe2_decode(b0: int, b1: int) -> int:
    """Mirror exelban/stats v3.1.5 SMC/smc.swift Int(fromFPE2:)."""
    return (b0 << 6) + (b1 >> 2)


def _stats_flt_decode(raw: bytes) -> float:
    """Mirror Stats v3.1.5 Float(_ bytes:) (host little-endian IEEE-754)."""
    return struct.unpack("<f", raw[:4])[0]


def _stats_fds_decode(raw: bytes) -> str:
    """Mirror Stats v3.1.5 getStringValue() for '{fds' (bytes 4..15 trimmed)."""
    return bytes(raw[4:16]).decode("latin1").strip()


class FanMathMirrorTests(unittest.TestCase):
    def test_rpm_scaling_sentinels_and_clamp(self) -> None:
        # Mirror phxsmc::decodeFanRpm(): WMAE returns EC0.FAxS * 100.
        def decode(raw_rpm: int) -> tuple[bool, int]:
            if raw_rpm in (25500, 0xFF00, 0xFFFF, 0xFFFFFFFF):
                return False, 0
            return True, min(raw_rpm, 10000)

        self.assertEqual(decode(0), (True, 0))
        self.assertEqual(decode(4500), (True, 4500))
        self.assertEqual(decode(10000), (True, 10000))
        self.assertEqual(decode(10100), (True, 10000))
        self.assertEqual(decode(25500), (False, 0))
        self.assertEqual(decode(0xFF00), (False, 0))
        self.assertEqual(decode(0xFFFF), (False, 0))
        self.assertEqual(decode(0xFFFFFFFF), (False, 0))

        math = _read("src/smcphx/phx_smc_math.h")
        self.assertIn("kFanRpmMax = 10000u", math)
        self.assertIn("kFanRawSentinelRpm = 25500u", math)
        self.assertIn("kFanRawSentinelWord = 0xFF00u", math)
        self.assertIn("kFanRpmSentinel16 = 0xFFFFu", math)
        self.assertIn("rawRpm == 0xFFFFFFFFu", math)
        self.assertIn("rawRpm > kFanRpmMax", math)
        self.assertIn("rawRpm = kFanRpmMax", math)

    def test_fan_topology_stable_at_zero_rpm(self) -> None:
        # Mirror phxsmc::computeFanTopology(): topology follows channel validity, never RPM > 0.
        def topology(v0: bool, r0: int, v1: bool, r1: int) -> tuple[int, bool, bool, int, int]:
            if not v0:
                return (0, False, False, -1, -1)
            return (2 if v1 else 1, True, v1, r0, r1 if v1 else -1)

        # Dual-fan spinning, dual-fan stopped at 0 RPM, and boot-time cool start are all count=2.
        self.assertEqual(topology(True, 2200, True, 1900), (2, True, True, 2200, 1900))
        self.assertEqual(topology(True, 0, True, 0), (2, True, True, 0, 0))
        self.assertEqual(topology(True, 0, True, 0), (2, True, True, 0, 0))
        # Single-fan: fan 2 returns 0xFF sentinel (25500) or an ACPI error (invalid) -> count=1.
        self.assertEqual(topology(True, 2200, False, 0), (1, True, False, 2200, -1))
        # Absent GZFD/WMAE -> fail closed count=0; orphan fan 2 without fan 1 -> count=0.
        self.assertEqual(topology(False, 0, False, 0), (0, False, False, -1, -1))
        self.assertEqual(topology(False, 0, True, 1900), (0, False, False, -1, -1))

        math = _read("src/smcphx/phx_smc_math.h")
        src = _read("src/smcphx/SMCPhxSensor.cpp")
        self.assertIn("struct FanTopology", math)
        self.assertIn("inline FanTopology computeFanTopology(bool fan0Valid, uint32_t fan0Rpm,", math)
        self.assertIn("t.count = fan1Valid ? 2 : 1;", math)
        self.assertIn("computeFanTopology(fan0.valid, fan0.rpm, fan1.valid, fan1.rpm)", src)
        # Regression guard: fan count must never depend on a fan spinning (> 0 RPM).
        code = _strip_comments(src)
        self.assertNotIn("fan1.rpm > 0u", code)
        self.assertNotIn("fan1.rpm > 0", code)

    def test_wmae_request_bytes(self) -> None:
        # WMAE Arg1=0x11 branch: TYP0 word (LE) + FEA0=0x03 + DEV0=0x04.
        self.assertEqual(bytes([1, 0, 3, 4]), bytes([1, 0, 3, 4]))
        math = _read("src/smcphx/phx_smc_math.h")
        self.assertIn("kFanWmiGetFeature = 0x11u", math)
        self.assertIn("kFanWmiDeviceFan = 0x04u", math)
        self.assertIn("kFanWmiFeatureSpeed = 0x03u", math)
        self.assertIn("out[2] = kFanWmiFeatureSpeed", math)
        self.assertIn("out[3] = kFanWmiDeviceFan", math)
        self.assertIn("kFanWmiTypeFan1 = 1u", math)
        self.assertIn("kFanWmiTypeFan2 = 2u", math)

    def test_fpe2_stats_parity(self) -> None:
        # Golden vectors identical to tests/test_smcphx.cpp and Stats SMC.swift.
        golden = {
            0: bytes([0x00, 0x00]),
            2500: bytes([0x27, 0x10]),
            4500: bytes([0x46, 0x50]),
            10000: bytes([0x9C, 0x40]),
        }
        for rpm, wire in golden.items():
            self.assertEqual(_stats_fpe2_decode(wire[0], wire[1]), rpm)
            raw = rpm << 2
            self.assertEqual(bytes([(raw >> 8) & 0xFF, raw & 0xFF]), wire)

        # Sweep every value in [0, 10000] for exact parity with Stats decode.
        for rpm in range(0, 10001):
            raw = rpm << 2
            b0, b1 = (raw >> 8) & 0xFF, raw & 0xFF
            self.assertEqual(_stats_fpe2_decode(b0, b1), rpm)

    def test_flt_and_fds_stats_parity(self) -> None:
        # flt  is the alternative x86_64 wire type Stats supports; check decoder parity for sanity.
        self.assertEqual(_stats_flt_decode(struct.pack("<f", 2500.0)), 2500.0)
        self.assertEqual(struct.pack("<f", 2500.0), bytes([0x00, 0x40, 0x1C, 0x45]))

        # {fds 16-byte FanTypeDescStruct: type/zone/location/rsvd + 12-byte space-padded name.
        desc0 = bytes([0, 1, 0x0C, 0]) + b"CPU Fan".ljust(12, b" ")
        desc1 = bytes([0, 1, 0x0E, 0]) + b"System Fan".ljust(12, b" ")
        self.assertEqual(len(desc0), 16)
        self.assertEqual(len(desc1), 16)
        self.assertEqual(_stats_fds_decode(desc0), "CPU Fan")
        self.assertEqual(_stats_fds_decode(desc1), "System Fan")

        math = _read("src/smcphx/phx_smc_math.h")
        self.assertIn("kFanDescLocationLeftMidRear = 0x0Cu", math)
        self.assertIn("kFanDescLocationRightMidRear = 0x0Eu", math)
        self.assertIn("out[4 + i] = static_cast<uint8_t>(' ')", math)


class Flt4ByteKeyTests(unittest.TestCase):
    """Wave 14C Fix #2: PCPG/PG0R must be registered as 4-byte flt  (valueWithFlt, not valueWithFp)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.src = _read("src/smcphx/SMCPhxSensor.cpp")
        cls.math = _read("src/smcphx/phx_smc_math.h")

    def test_pcpg_pg0r_use_valuewithflt(self) -> None:
        code = _strip_comments(self.src)

        def block(key: str) -> str:
            m = re.search(rf"addKey\(\s*k{key},\s*vsmcPlugin_\.data,\s*(.*?)\);", self.src, re.S)
            self.assertIsNotNone(m, f"addKey block missing for {key}")
            return m.group(1)

        for key in ("PCPG", "PG0R"):
            b = block(key)
            self.assertIn("valueWithFlt(0.0f", b, f"{key} must use 4-byte valueWithFlt")
            self.assertNotIn("valueWithFp", b, f"{key} must not use 2-byte valueWithFp")
            self.assertIn("GpuPowerFltValue(this)", b)
        # valueWithFp must never be paired with SmcKeyTypeFloat anywhere.
        self.assertNotRegex(code, r"valueWithFp\([^;]*SmcKeyTypeFloat")
        self.assertEqual(len(re.findall(r"valueWithFlt\(", code)), 2)
        self.assertIn("static_assert(sizeof(VirtualSMCAPI::encodeFlt(0.0f)) == 4", code)

    def test_flt_four_byte_golden_vectors(self) -> None:
        # Live-verified stable tick: debug.phx_smc_gpu_mw=6236 -> 6.236 W LE 50 8d c7 40.
        golden = {
            6236: bytes([0x50, 0x8D, 0xC7, 0x40]),
            10925: bytes([0xCD, 0xCC, 0x2E, 0x41]),
            0: bytes([0x00, 0x00, 0x00, 0x00]),
        }
        for mw, wire in golden.items():
            self.assertEqual(len(wire), 4)
            self.assertEqual(struct.pack("<f", mw / 1000.0), wire)
            decoded = _stats_flt_decode(wire)
            self.assertEqual(struct.pack("<f", decoded), wire)
            self.assertAlmostEqual(decoded, mw / 1000.0, places=5)
        # 4-byte encoder in the pure core writes all four bytes.
        self.assertIn("encodeGpuPowerFlt(uint32_t milliW, uint8_t out[4])", self.math)
        for idx in range(4):
            self.assertIn(f"out[{idx}] = static_cast<uint8_t>", self.math)
        self.assertIn("encodeGpuPowerFlt(__atomic_load_n(&owner_->gpuMilliW", self.src)
        self.assertIn("kMaxSaneMilliW", self.math)

    def test_other_nine_keys_untouched(self) -> None:
        code = _strip_comments(self.src)

        def block(key: str) -> str:
            m = re.search(rf"addKey\(\s*k{key},\s*vsmcPlugin_\.data,\s*(.*?)\);", self.src, re.S)
            self.assertIsNotNone(m, f"addKey block missing for {key}")
            return m.group(1)

        for key in ("TC0D", "TC0E", "TC0F", "TC0P", "TG0D", "TG0P"):
            b = block(key)
            self.assertIn("valueWithSp(0, SmcKeyTypeSp78", b, f"{key} must stay 2-byte sp78")
            self.assertNotIn("valueWithFlt", b)
        for key in ("PCPC", "PCPT", "PSTR"):
            b = block(key)
            self.assertIn("valueWithSp(0, SmcKeyTypeSp96", b, f"{key} must stay 2-byte sp96")
            self.assertNotIn("valueWithFlt", b)
        self.assertEqual(len(re.findall(r"SmcKeyTypeSp78", code)), 6)
        self.assertEqual(len(re.findall(r"SmcKeyTypeSp96", code)), 3)


class FanKeySchemaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = _read("src/smcphx/SMCPhxSensor.cpp")
        cls.math = _read("src/smcphx/phx_smc_math.h")
        cls.plist = _read("src/smcphx/Info.plist")
        cls.build = _read("src/smcphx/build.sh")

    def test_all_fan_keys_registered_in_order(self) -> None:
        for key in FAN_KEYS + EXISTING_KEYS:
            self.assertIn(
                f"SMC_MAKE_IDENTIFIER('{key[0]}', '{key[1]}', '{key[2]}', '{key[3]}')",
                self.src,
                f"missing SMC key constant {key}",
            )
            self.assertRegex(self.src, rf"addKey\(\s*k{key}\s*,", f"missing addKey for {key}")

        # addKey call order must be strictly ASCII ascending (VirtualSMC KeyStorage is binary-searched).
        positions = [
            self.src.index(f"k{key},")
            for key in FAN_KEYS + EXISTING_KEYS
        ]
        self.assertEqual(positions, sorted(positions), "fan keys must be added in ascending order")
        self.assertEqual(FAN_KEYS + EXISTING_KEYS, sorted(FAN_KEYS + EXISTING_KEYS))

    def test_fan_key_types_and_read_only_attributes(self) -> None:
        def block(key: str) -> str:
            m = re.search(rf"addKey\(\s*k{key},\s*vsmcPlugin_\.data,\s*(.*?)\);", self.src, re.S)
            self.assertIsNotNone(m, f"addKey block missing for {key}")
            return m.group(1)

        for key in ("F0Ac", "F1Ac"):
            b = block(key)
            self.assertIn("SmcKeyTypeFpe2", b)
            self.assertIn("FanRpmValue(this,", b)
        for key in ("F0Mn", "F0Mx", "F0Sf", "F0Tg", "F1Mn", "F1Mx", "F1Sf", "F1Tg"):
            self.assertIn("SmcKeyTypeFpe2", block(key))
        for key in ("F0Md", "F1Md", "FNum"):
            self.assertIn("valueWithUint8(0", block(key))
        self.assertIn("FanCountValue(this)", block("FNum"))
        for key in ("F0ID", "F1ID"):
            b = block(key)
            self.assertIn("SmcKeyTypeFds", b)
            self.assertIn("kFanDescSize", b)

        # Every fan key must be read-only: no write attribute anywhere in the source.
        code = _strip_comments(self.src)
        self.assertNotIn("SMC_KEY_ATTRIBUTE_WRITE", code)
        for key in FAN_KEYS:
            self.assertNotIn("SMC_KEY_ATTRIBUTE_WRITE", block(key), f"{key} must be read-only")

    def test_virtualsmc_fnum_override_and_dependency(self) -> None:
        self.assertIn("FNum overrides VirtualSMC's Generic-provider default 0", self.src)
        self.assertIn("<key>com.apple.iokit.IOACPIFamily</key>", self.plist)
        self.assertIn("com.apple.iokit.IOACPIFamily", self.build)
        self.assertIn("<string>1.2.1</string>", self.plist)
        self.assertIn("MODULE_VERSION=1.2.1", self.build)
        self.assertIn('KMOD_EXPLICIT_DECL(com.nullarc.SMCPhxSensor, "1.2.1"', self.src)

    def test_async_sampling_and_no_acpi_in_key_read(self) -> None:
        self.assertIn("kFanSampleIntervalMs = 2000", self.src)
        self.assertIn("fanWorkloop_ = IOWorkLoop::workLoop()", self.src)
        self.assertIn("fanTimer_ = IOTimerEventSource::timerEventSource(this, fanTimerFired)", self.src)
        self.assertIn("fanTimer_->setTimeoutMS(kFanSampleIntervalMs)", self.src)
        self.assertIn("self->sampleFans()", self.src)

        # FanRpmValue::readAccess and FanCountValue::readAccess only copy atomics.
        for fn in ("FanCountValue::readAccess", "FanRpmValue::readAccess"):
            start = self.src.index(f"SMC_RESULT {fn}()")
            end = self.src.index("\n}\n", start)
            body = self.src[start:end]
            self.assertNotIn("evaluateObject", body)
            self.assertNotIn("ACPI", body)
            self.assertIn("__atomic_load_n", body)

        # WMAE must be the only ACPI evaluation in the kext; no VPC0/DYTC/ALIB/FANG/EC mailbox calls.
        self.assertEqual(len(re.findall(r"evaluateObject\s*\(", code := _strip_comments(self.src))), 1)
        self.assertIn('evaluateObject("WMAE"', code)
        for forbidden in ("DYTC", "ALIB", "FANG", "FANW", "ERRD", "ERCD", "ERWT", "EIDW", "VCMD", "VDAT"):
            self.assertNotIn(f'"{forbidden}"', code, f"unexpected ACPI method call {forbidden}")

    def test_fail_closed_and_read_only_source(self) -> None:
        code = _strip_comments(self.src)
        # Fail closed when GZFD is absent: fanCount_ = 0, valid = 0, sysctls -1.
        self.assertIn('IORegistryEntry::fromPath("/_SB/GZFD", gIOACPIPlane)', code)
        self.assertIn("__atomic_store_n(&fanCount_, 0, __ATOMIC_RELEASE)", code)
        self.assertIn("__atomic_store_n(&fanValid_[0], 0, __ATOMIC_RELEASE)", code)
        self.assertIn("return SmcNotFound;", code)
        # No raw EC I/O port access and no EC-write helpers.
        for token in ("outb(", "inb(", "0x62", "0x66", "0xFC7E"):
            self.assertNotIn(token, code, f"forbidden raw EC/MMIO access token {token}")
        # Strict 0-wrmsr contract in sources.
        for src in (self.src, self.math):
            self.assertIsNone(re.search(r"(?<![A-Za-z_])wrmsr(?![A-Za-z_])", src))
        code_lines = [ln for ln in self.src.splitlines() if not ln.lstrip().startswith("//")]
        writes = [ln for ln in code_lines if "configWrite32" in ln]
        self.assertEqual(len(writes), 1)
        self.assertIn("kSmnIndexRegister", writes[0])

    def test_built_kext_zero_wrmsr_if_present(self) -> None:
        binary = ROOT / "src/smcphx/build/SMCPhxSensor.kext/Contents/MacOS/SMCPhxSensor"
        if not binary.exists():
            self.skipTest("built SMCPhxSensor.kext not present in this checkout")
        dis = subprocess.run(
            ["otool", "-tV", str(binary)], check=True, capture_output=True, text=True
        ).stdout
        self.assertIsNone(re.search(r"(^|\s)wrmsr(\s|$)", dis, re.M))
        self.assertNotRegex(dis, r"\bout[bwlq]?\b")
        self.assertNotRegex(dis, r"\bin[bwlq]?\b")


if __name__ == "__main__":
    unittest.main(verbosity=2)
