#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline wiring/schema tests for Item 251 native macOS telemetry interfaces.

Validates that PhxAccel.kext and SMCPhxSensor.kext expose the exact property,
sysctl and AppleSMC key schemas consumed by unmodified upstream monitors
(exelban/stats v3.1.5, Activity Monitor, iStat Menus):

  * PerformanceStatistics["In use system memory"] (bytes) + iogpu.wired_limit_mb (MiB)
  * IOUserClientCreator + AppUsage[].accumulatedGPUTime (64-bit ns)
  * SMC keys TG0D / TG0P (sp78) and PCPG (flt ), with the strict 0-wrmsr contract

Pure source inspection + a Python mirror of Stats ProcessReader.parseClient().
No IOKit, no hardware, no system mutation.
"""

from __future__ import annotations

import pathlib
import re
import subprocess
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def _read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


class PhxAccelTelemetrySchemaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.accel = _read("src/phxaccel/accel/nvrm-accel.cpp")
        cls.compat = _read("src/phxaccel/accel/phx_telemetry_compat.h")

    def test_performance_statistics_keys(self) -> None:
        start = self.accel.index("void writeTelemetryDict(OSDictionary *dict)")
        end = self.accel.index("void writePerformanceStats", start)
        body = self.accel[start:end]

        # New Stats.app memory key: active VRAM usage in bytes.
        self.assertIn("setU64(phx::telemetry::kInUseSystemMemoryKey", body)
        self.assertIn("inUseSystemMemoryBytes(snap.vramUsedBytes)", body)
        self.assertIn('kInUseSystemMemoryKey = "In use system memory"', self.compat)

        # All pre-existing keys must be preserved untouched.
        for key in (
            "Device Utilization %",
            "GPU Activity(%)",
            "vramUsedBytes",
            "vramFreeBytes",
            "inUseVidMemoryBytes",
            "inUseSysMemoryBytes",
            "gartUsedBytes",
            "gartFreeBytes",
            "gartSizeBytes",
            "GPU Core Clock",
            "GPU Core Clock(MHz)",
            "GPU Memory Clock",
            "Temperature(C)",
            "Total Power(W)",
            "GPU Power(mW)",
        ):
            self.assertIn(f'"{key}"', body, f"missing PerformanceStatistics key {key}")

        # Both PerformanceStatistics and PerformanceStatisticsAccum still get the telemetry dict.
        self.assertIn("writePerformanceStats(OSDictionary *dict, bool reset)", self.accel)
        self.assertIn("writeTelemetryDict(dict);", self.accel)
        self.assertGreaterEqual(self.accel.count("writeTelemetryDict(dict);"), 2)

    def test_iogpu_wired_limit_mb_sysctl(self) -> None:
        # Top-level iogpu node + read-only wired_limit_mb leaf (live host has no iogpu node).
        self.assertIn("SYSCTL_NODE(, OID_AUTO, iogpu, CTLFLAG_RW | CTLFLAG_LOCKED", self.accel)
        proc = re.search(
            r"SYSCTL_PROC\(_iogpu,\s*OID_AUTO,\s*wired_limit_mb,\s*([^,]+),",
            self.accel,
            re.S,
        )
        self.assertIsNotNone(proc, "iogpu.wired_limit_mb SYSCTL_PROC missing")
        flags = proc.group(1)
        self.assertIn("CTLTYPE_INT", flags)
        self.assertIn("CTLFLAG_RD", flags)
        self.assertNotIn("CTLFLAG_WR", flags)
        self.assertIn("CTLFLAG_LOCKED", flags)

        # Registration order parent -> child; unregistration child -> parent (no dangling oid on unload).
        reg_parent = self.accel.index("sysctl_register_oid(&sysctl__iogpu);")
        reg_child = self.accel.index("sysctl_register_oid(&sysctl__iogpu_wired_limit_mb);")
        unreg_child = self.accel.index("sysctl_unregister_oid(&sysctl__iogpu_wired_limit_mb);")
        unreg_parent = self.accel.index("sysctl_unregister_oid(&sysctl__iogpu);")
        self.assertLess(reg_parent, reg_child)
        self.assertLess(unreg_child, unreg_parent)

        install = self.accel.index("static void nvaccelInstallSysctl(void)\n{")
        install_body = self.accel[install : install + 400]
        self.assertIn("nvaccelInstallIogpuSysctl();", install_body)

        stop = self.accel.index("virtual void stop(IOService *provider)")
        stop_body = self.accel[stop : stop + 500]
        self.assertIn("nvaccelUninstallIogpuSysctl();", stop_body)

        kmod_stop = self.accel.index('_stop(kmod_info_t *ki, void *d)  {')
        self.assertIn("nvaccelUninstallIogpuSysctl();", self.accel[kmod_stop : kmod_stop + 200])

        # Value derives from the PhxBringup VRAM total (MiB), updated on the telemetry cadence too.
        self.assertGreaterEqual(self.accel.count("wiredLimitMbFromVramTotal(snap.vramTotalBytes)"), 2)
        self.assertIn("kDefaultWiredLimitMb = 4096u", self.compat)
        self.assertIn("kMaxWiredLimitMb = 1048576u", self.compat)

    def test_appusage_and_creator_schema(self) -> None:
        self.assertIn("class NMXTelemetrySubmitter : public IOAccelSubmitter2", self.accel)
        # IOAccelSubmitter2 derives from IOUserClient, so Stats' IOAccelerator child scan sees it.
        submitter_hdr = _read("src/phxaccel/accel/iofam/IOAccelSubmitter2.h")
        self.assertIn("class IOAccelSubmitter2 : public IOUserClient", submitter_hdr)

        self.assertIn("formatUserClientCreator(", self.accel)
        self.assertIn("kIOUserClientCreatorKey", self.accel)
        self.assertIn("kAppUsageKey", self.accel)
        self.assertIn("kAccumulatedGpuTimeKey", self.accel)
        self.assertIn("OSDictionary::withCapacity(1)", self.accel)
        self.assertIn("OSArray::withCapacity(phx::telemetry::kAppUsageQueuesPerClient)", self.accel)
        self.assertIn("OSNumber::withNumber(accumulatedNs, 64)", self.accel)
        self.assertIn("monotonicAccumulatedGpuNs(fAccumulatedGpuNs, entry.accumulatedGpuNs)", self.accel)

        # Materialized only on the throttled telemetry tick (>= 250 ms), never in a submit hotpath.
        tick = self.accel.index("static void telemetryTick")
        tick_body = self.accel[tick : tick + 800]
        m = re.search(r"clock_interval_to_deadline\((\d+),\s*kMillisecondScale", tick_body)
        self.assertIsNotNone(m)
        self.assertGreaterEqual(int(m.group(1)), 250)
        self.assertIn("updateTelemetry", self.accel)
        # PhxAccel has no allocation on the submit path; the per-PID tracker increments counters only.
        tracker = _read("src/phxbringup/PhxTelemetry.h")
        add_start = tracker.index("void addGpuTime(")
        add_end = tracker.index("uint32_t computeUtilPct", add_start)
        add_body = tracker[add_start:add_end]
        self.assertNotIn("OSArray", add_body)
        self.assertNotIn("OSDictionary", add_body)
        self.assertNotIn("new ", add_body)

        # Mirror of Stats v3.1.5 ProcessReader.parseClient() against the exported schema.
        def parse_client(props: dict) -> tuple[int, str, int, int] | None:
            creator = props.get("IOUserClientCreator")
            if not isinstance(creator, str) or not creator.startswith("pid "):
                return None
            queues = props.get("AppUsage")
            if not isinstance(queues, list):
                return None
            parts = creator[4:].split(",", 1)
            pid = int(parts[0].strip())
            if pid <= 0:
                return None
            times = [
                q["accumulatedGPUTime"]
                for q in queues
                if isinstance(q, dict) and isinstance(q.get("accumulatedGPUTime"), int)
            ]
            if not times:
                return None
            name = parts[1].strip() if len(parts) > 1 else str(pid)
            return pid, name, sum(times), len(times)

        sample = {
            "IOUserClientCreator": "pid 204, WindowServer",
            "AppUsage": [{"accumulatedGPUTime": 650492887710}],
        }
        self.assertEqual(parse_client(sample), (204, "WindowServer", 650492887710, 1))
        sample["AppUsage"][0]["accumulatedGPUTime"] = 650492887710 + 5000000
        parsed = parse_client(sample)
        self.assertIsNotNone(parsed)
        self.assertEqual(parsed[3], 1)
        self.assertGreaterEqual(parsed[2], 650492887710)
        self.assertIsNone(parse_client({"IOUserClientCreator": "pid 0, bad", "AppUsage": sample["AppUsage"]}))
        self.assertIsNone(parse_client({"IOUserClientCreator": "pid 204, x", "AppUsage": []}))


class SmcPhxSensorGpuKeyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = _read("src/smcphx/SMCPhxSensor.cpp")
        cls.math = _read("src/smcphx/phx_smc_math.h")
        cls.plist = _read("src/smcphx/Info.plist")
        cls.build = _read("src/smcphx/build.sh")

    def test_all_eleven_keys_registered_in_order(self) -> None:
        keys = [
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
        for key in keys:
            self.assertIn(f"SMC_MAKE_IDENTIFIER('{key[0]}', '{key[1]}', '{key[2]}', '{key[3]}')", self.src)
            self.assertRegex(self.src, rf"addKey\(\s*k{key}\s*,", f"missing addKey for {key}")

    def test_gpu_key_types(self) -> None:
        def add_key_block(key: str) -> str:
            m = re.search(rf"addKey\(\s*k{key},\s*vsmcPlugin_\.data,\s*(.*?)\);", self.src, re.S)
            self.assertIsNotNone(m, f"addKey block missing for {key}")
            return m.group(1)

        self.assertIn("SmcKeyTypeSp78", add_key_block("TG0D"))
        self.assertIn("SmcKeyTypeSp78", add_key_block("TG0P"))
        # Wave 14C Fix #2: flt  must be 4 bytes via valueWithFlt (valueWithFp is 2 bytes).
        for gpu_key in ("PCPG", "PG0R"):
            b = add_key_block(gpu_key)
            self.assertIn("valueWithFlt(0.0f", b)
            self.assertNotIn("valueWithFp", b)
        for cpu_key in ("PCPC", "PCPT", "PSTR"):
            self.assertIn("SmcKeyTypeSp96", add_key_block(cpu_key))

        # GPU temperature clamp [0, 120] C; unavailable reads answer SmcNotFound (never fabricated 0).
        self.assertIn("kMaxGpuSaneMilliC = 120000", self.math)
        self.assertIn("if (milliC <= 0)", self.math)
        self.assertIn("return SmcNotFound;", self.src)

    def test_version_bumped(self) -> None:
        self.assertIn("<string>1.2.1</string>", self.plist)
        self.assertIn("MODULE_VERSION=1.2.1", self.build)
        self.assertIn('KMOD_EXPLICIT_DECL(com.nullarc.SMCPhxSensor, "1.2.1"', self.src)

    def test_zero_wrmsr_contract(self) -> None:
        # Mirrors src/smcphx/build.sh source gates: no wrmsr mnemonic, one configWrite32 (SMN latch).
        self.assertIsNone(re.search(r"(?<![A-Za-z_])wrmsr(?![A-Za-z_])", self.src))
        self.assertIsNone(re.search(r"(?<![A-Za-z_])wrmsr(?![A-Za-z_])", self.math))
        code_lines = [ln for ln in self.src.splitlines() if not ln.lstrip().startswith("//")]
        writes = [ln for ln in code_lines if "configWrite32" in ln]
        self.assertEqual(len(writes), 1)
        self.assertIn("kSmnIndexRegister", writes[0])

        binary = ROOT / "src/smcphx/build/SMCPhxSensor.kext/Contents/MacOS/SMCPhxSensor"
        if binary.exists():
            dis = subprocess.run(
                ["otool", "-tV", str(binary)],
                check=True,
                capture_output=True,
                text=True,
            ).stdout
            self.assertIsNone(re.search(r"(^|\s)wrmsr(\s|$)", dis, re.M))


if __name__ == "__main__":
    unittest.main(verbosity=2)
