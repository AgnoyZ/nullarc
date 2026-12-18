#!/usr/bin/env python3
"""Comprehensive offline unit tests for tools/nullarc_power_profile.py (Item 135).

100% offline: mocks pmset, ioreg, sysctl, system_profiler, filesystem kill
switches, and root privileges. Never touches live host sysctls, display mode,
or /Library.
"""

from __future__ import annotations

import io
import json
import plistlib
import sys
import unittest
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))

import nullarc_power_profile as npp  # noqa: E402


# ---------------------------------------------------------------------------
# Mock Fixtures
# ---------------------------------------------------------------------------

PMSET_AC_CHARGED = """\
Now drawing from 'AC Power'
 -InternalBattery-0 (id=1000001)\t100%; charged; 0:00 remaining present: true
"""

PMSET_BATTERY_MID = """\
Now drawing from 'Battery Power'
 -InternalBattery-0 (id=1000001)\t68%; discharging; 5:12 remaining present: true
"""

PMSET_BATTERY_LOW = """\
Now drawing from 'Battery Power'
 -InternalBattery-0 (id=1000001)\t14%; discharging; 0:48 remaining present: true
"""

IOREG_AC_SAMPLE = """\
+-o AppleSmartBattery  <class AppleSmartBattery, id 0x100000333, registered>
    {
      "ExternalConnected" = Yes
      "BatteryInstalled" = Yes
      "IsCharging" = No
      "FullyCharged" = No
      "CurrentCapacity" = 5344
      "MaxCapacity" = 5382
      "Temperature" = 2931
      "AdapterDetails" = {"Watts"=65,"SerialNumber"=123456,"AdapterID"=256}
      "BatteryData" = {"StateOfCharge"=99,"Serial"="REDACTED"}
    }
"""

IOREG_BATTERY_SAMPLE = """\
+-o AppleSmartBattery  <class AppleSmartBattery, id 0x100000333, registered>
    {
      "ExternalConnected" = No
      "BatteryInstalled" = Yes
      "IsCharging" = No
      "FullyCharged" = No
      "CurrentCapacity" = 2500
      "MaxCapacity" = 5000
      "Temperature" = 3120
      "BatteryData" = {"StateOfCharge"=50}
    }
"""

SP_DISPLAYS_120HZ = """\
Graphics/Displays:
    AMD Radeon 780M:
      Displays:
        Color LCD:
          Resolution: 2560 x 1600
          UI Looks like: 1280 x 800 @ 120.00Hz
"""

SP_DISPLAYS_60HZ = """\
Graphics/Displays:
    AMD Radeon 780M:
      Displays:
        Color LCD:
          Resolution: 2560 x 1600
          UI Looks like: 1280 x 800 @ 60.00Hz
"""


def make_healthy_sysctls(**overrides: Optional[int]) -> Dict[str, Optional[int]]:
    base: Dict[str, Optional[int]] = {
        "debug.phx_pm_errors": 0,
        "debug.phx_hang_kills": 0,
        "debug.phx_soft_resets": 0,
        "debug.phx_uma_vram_faults": 0,
        "debug.phxfb_zc_faults": 0,
        "debug.phx_gfxoff_errors": 0,
        "debug.phx_vcn_gpuvm_faults": 0,
        "debug.phx_pm_state": 1,
        "debug.phx_pm_cg": 1,
        "debug.phx_pm_mode": 1,
        "debug.phx_pm_gfx_max": 0,
        "debug.phx_pm_gfx_min": 0,
        "debug.phx_pm_gfxclk": 800,
        "debug.phx_pm_socclk": 400,
        "debug.phx_pm_memclk": 400,
        "debug.phx_pm_busy": 15,
        "debug.phx_pm_gfx_temp": 4200,
        "debug.phx_pm_soc_temp": 4400,
        "debug.phx_pm_socket_mw": 8500,
        "debug.phx_pm_apu_mw": 7000,
        "debug.phx_pm_vdd_mw": 4000,
        "debug.phx_pm_soc_mw": 1500,
        "debug.phx_pm_throttler": 0,
        "debug.phx_pm_stapm_opn_mw": 54,
        "debug.phx_pm_stapm_cur_mw": 50,
        "debug.phx_cppc_supported": 1,
        "debug.phx_cppc_enable": 1,
        "debug.phx_cppc_boost": 1,
        "debug.phx_cppc_min": -2,
        "debug.phx_cppc_max": 160,
        "debug.phx_cppc_epp": 160,
        "debug.phx_gfxoff": 0,
        "debug.phx_gfxoff_state": 0,
        "debug.phx_gfxoff_sdma_ok": -1,
        "debug.phx_gfxoff_sdma_f32": -1,
        "debug.phx_gfxoff_sdma_cntl": -1,
        "debug.phx_gfxoff_sdma_cgcg": -1,
        "debug.phxfb_drr": 0,
        "debug.phx_smc_enabled": 1,
        "debug.phx_smc_temp_mc": 46000,
        "debug.phx_smc_pkg_mw": 8200,
        "debug.phx_smc_gpu_temp_mc": -1,
        "kern.safeboot": 0,
    }
    base.update(overrides)
    return base


class FakeHost:
    """In-memory fake macOS host for SystemProbe tests."""

    def __init__(
        self,
        pmset_out: str = PMSET_AC_CHARGED,
        ioreg_out: str = IOREG_AC_SAMPLE,
        displays_out: str = SP_DISPLAYS_120HZ,
        sysctls: Optional[Dict[str, Optional[int]]] = None,
        existing_paths: Optional[Set[Path]] = None,
        unreadable_paths: Optional[Set[Path]] = None,
        is_root: bool = True,
        fail_write_targets: Optional[Set[str]] = None,
    ) -> None:
        self.pmset_out = pmset_out
        self.ioreg_out = ioreg_out
        self.displays_out = displays_out
        self.sysctls = sysctls if sysctls is not None else make_healthy_sysctls()
        self.existing_paths = set(existing_paths or ())
        self.unreadable_paths = set(unreadable_paths or ())
        self.is_root = is_root
        self.fail_write_targets = set(fail_write_targets or ())
        self.write_commands: List[Tuple[str, ...]] = []

    def runner(self, cmd: Sequence[str]) -> Tuple[int, str, str]:
        if not cmd:
            return 1, "", "empty command"
        head = cmd[0]
        if head == "pmset":
            return 0, self.pmset_out, ""
        if head == "ioreg":
            return 0, self.ioreg_out, ""
        if head == "system_profiler":
            return 0, self.displays_out, ""
        if head == "sysctl" and len(cmd) >= 2 and cmd[1] == "-w":
            self.write_commands.append(tuple(cmd))
            assignment = cmd[2]
            key, val_s = assignment.split("=", 1)
            if key in self.fail_write_targets:
                return 1, "", f"sysctl: {key}: Operation not permitted"
            self.sysctls[key] = int(val_s)
            return 0, f"{key}: {val_s}\n", ""
        if head == "sysctl":
            lines: List[str] = []
            missing = False
            for k in cmd[1:]:
                val = self.sysctls.get(k)
                if val is None:
                    missing = True
                else:
                    lines.append(f"{k}: {val}")
            return (1 if missing else 0), "\n".join(lines) + "\n", ""
        if head == "displayplacer":
            self.write_commands.append(tuple(cmd))
            if "display.refresh_hz" in self.fail_write_targets:
                return 1, "", "displayplacer failed"
            return 0, "ok\n", ""
        return 127, "", f"unknown command {head}"

    def exists_fn(self, path: Path) -> bool:
        if path in self.unreadable_paths:
            raise PermissionError(13, "Permission denied", str(path))
        return path in self.existing_paths

    def make_probe(self) -> npp.SystemProbe:
        return npp.SystemProbe(
            runner=self.runner,
            exists_fn=self.exists_fn,
            is_root_fn=lambda: self.is_root,
        )


# ---------------------------------------------------------------------------
# Unit Tests
# ---------------------------------------------------------------------------

class TestParsers(unittest.TestCase):
    def test_parse_pmset_ac_charged(self) -> None:
        st = npp.parse_pmset_batt(PMSET_AC_CHARGED)
        self.assertEqual(st.source, "ac")
        self.assertTrue(st.battery_present)
        self.assertEqual(st.battery_pct, 100)
        self.assertFalse(st.charging)
        self.assertTrue(st.fully_charged)
        self.assertTrue(st.external_connected)

    def test_parse_pmset_battery_discharging(self) -> None:
        st = npp.parse_pmset_batt(PMSET_BATTERY_MID)
        self.assertEqual(st.source, "battery")
        self.assertEqual(st.battery_pct, 68)
        self.assertFalse(st.charging)
        self.assertFalse(st.external_connected)

    def test_parse_pmset_low_battery(self) -> None:
        st = npp.parse_pmset_batt(PMSET_BATTERY_LOW)
        self.assertEqual(st.source, "battery")
        self.assertEqual(st.battery_pct, 14)

    def test_parse_ioreg_battery_centi_celsius_and_no_serial_leak(self) -> None:
        st = npp.parse_ioreg_battery(IOREG_AC_SAMPLE)
        self.assertIsNotNone(st)
        assert st is not None
        self.assertEqual(st.source, "ac")
        self.assertEqual(st.battery_pct, 99)
        self.assertEqual(st.adapter_watts, 65)
        self.assertAlmostEqual(st.battery_temp_c or 0.0, 29.31, places=2)
        # Ensure serial fields never appear in serialized dict
        blob = json.dumps(st.__dict__)
        self.assertNotIn("123456", blob)
        self.assertNotIn("REDACTED", blob)

    def test_parse_ioreg_centi_kelvin(self) -> None:
        raw = '"ExternalConnected" = No\n"Temperature" = 29815\n"StateOfCharge" = 40\n'
        st = npp.parse_ioreg_battery(raw)
        assert st is not None
        self.assertAlmostEqual(st.battery_temp_c or 0.0, 25.0, places=2)

    def test_merge_power_status_prefers_pmset_source_and_ioreg_adapter(self) -> None:
        pm = npp.parse_pmset_batt(PMSET_AC_CHARGED)
        io_st = npp.parse_ioreg_battery(IOREG_AC_SAMPLE)
        merged = npp.merge_power_status(pm, io_st)
        self.assertEqual(merged.source, "ac")
        self.assertEqual(merged.battery_pct, 100)
        self.assertEqual(merged.adapter_watts, 65)
        self.assertEqual(merged.raw_detector, "pmset+ioreg")

    def test_parse_display_refresh_hz(self) -> None:
        self.assertEqual(npp.parse_display_refresh_hz(SP_DISPLAYS_120HZ), 120)
        self.assertEqual(npp.parse_display_refresh_hz(SP_DISPLAYS_60HZ), 60)
        self.assertIsNone(npp.parse_display_refresh_hz("No refresh here"))

    def test_sanitize_text_preserves_shared_and_scrubs_users(self) -> None:
        sample = "/Users/alice/dev and /Users/Shared/gpu/phxpowerprofile-off"
        cleaned = npp.sanitize_text(sample)
        self.assertIn("/Users/<redacted>/dev", cleaned)
        self.assertIn("/Users/Shared/gpu/phxpowerprofile-off", cleaned)
        self.assertNotIn("alice", cleaned)


class TestProfilesAndValidation(unittest.TestCase):
    def test_thinkbook_golden_baseline_values(self) -> None:
        cat = npp.build_profile_catalog("thinkbook")
        ac = cat["ac"]
        self.assertEqual(ac.cppc_boost, 1)
        self.assertEqual(ac.cppc_max, 160)
        self.assertEqual(ac.cppc_epp, 160)
        self.assertEqual(ac.pm_gfxoff, 0)
        self.assertEqual(ac.target_refresh_hz, 120)
        self.assertEqual(npp.validate_profile(ac), [])

        batt = cat["battery"]
        self.assertEqual(batt.cppc_boost, 0)
        self.assertEqual(batt.cppc_max, 110)
        self.assertGreaterEqual(batt.cppc_epp, 192)
        self.assertLessEqual(batt.cppc_epp, 210)
        self.assertEqual(batt.target_refresh_hz, 60)
        self.assertEqual(npp.validate_profile(batt), [])

        low = cat["low_battery"]
        self.assertEqual(low.cppc_boost, 0)
        self.assertLess(low.cppc_max, batt.cppc_max)
        self.assertGreater(low.cppc_epp, batt.cppc_epp)
        self.assertEqual(low.target_refresh_hz, 60)
        self.assertEqual(npp.validate_profile(low), [])

    def test_generic_profile_defaults(self) -> None:
        cat = npp.build_profile_catalog("generic")
        self.assertEqual(cat["ac"].cppc_max, -2)
        self.assertEqual(cat["ac"].cppc_epp, 128)
        self.assertEqual(npp.validate_profile(cat["ac"]), [])

    def test_epp_below_96_rejected_unless_unsafe_override(self) -> None:
        bad = npp.PowerProfile(
            name="bad",
            description="trips 540 MHz clamp",
            cppc_enable=1,
            cppc_boost=1,
            cppc_min=-2,
            cppc_max=160,
            cppc_epp=64,
            pm_cg=1,
            pm_mode=1,
            pm_gfx_max=0,
            pm_gfxoff=0,
            target_refresh_hz=120,
        )
        errs = npp.validate_profile(bad, unsafe_epp=False)
        self.assertTrue(any("540 MHz" in e or "< safe minimum 96" in e for e in errs))
        self.assertEqual(npp.validate_profile(bad, unsafe_epp=True), [])

    def test_select_profile_low_battery_threshold(self) -> None:
        st_19 = npp.PowerSourceStatus("battery", True, 19, False, False, False, None, None, "mock")
        st_20 = npp.PowerSourceStatus("battery", True, 20, False, False, False, None, None, "mock")
        st_ac = npp.PowerSourceStatus("ac", True, 10, True, False, True, 65, None, "mock")
        self.assertEqual(npp.select_profile_name(st_19, low_battery_pct=20), "low_battery")
        self.assertEqual(npp.select_profile_name(st_20, low_battery_pct=20), "battery")
        self.assertEqual(npp.select_profile_name(st_ac, low_battery_pct=20), "ac")


class TestSafetyGuards(unittest.TestCase):
    def test_all_7_fault_sysctls_block_apply(self) -> None:
        self.assertEqual(len(npp.FAULT_SYSCTLS), 7)
        for oid in npp.FAULT_SYSCTLS:
            with self.subTest(fault_oid=oid):
                host = FakeHost(
                    pmset_out=PMSET_BATTERY_MID,
                    ioreg_out=IOREG_BATTERY_SAMPLE,
                    sysctls=make_healthy_sysctls(**{oid: 1}),
                )
                ctrl = npp.PowerProfileController(host.make_probe())
                res = ctrl.evaluate(apply_changes=True)
                self.assertFalse(res.faults.healthy)
                self.assertFalse(res.can_apply)
                self.assertFalse(res.applied)
                self.assertEqual(host.write_commands, [])
                self.assertIn(oid, res.faults.non_zero)

    def test_fault_drift_above_baseline_blocks_apply(self) -> None:
        baseline = {k: 0 for k in npp.FAULT_SYSCTLS}
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(**{"debug.phx_soft_resets": 2}),
        )
        ctrl = npp.PowerProfileController(host.make_probe(), fault_baseline=baseline)
        res = ctrl.evaluate(apply_changes=True)
        self.assertFalse(res.faults.healthy)
        self.assertEqual(res.faults.drifting.get("debug.phx_soft_resets"), 2)
        self.assertEqual(host.write_commands, [])

    def test_kill_switch_blocks_apply(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            existing_paths={npp.DEFAULT_KILL_SWITCH},
        )
        ctrl = npp.PowerProfileController(host.make_probe())
        res = ctrl.evaluate(apply_changes=True)
        self.assertTrue(res.kill_switch_active)
        self.assertFalse(res.can_apply)
        self.assertFalse(res.applied)
        self.assertEqual(host.write_commands, [])

    def test_unreadable_kill_switch_fails_closed(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            unreadable_paths={npp.DEFAULT_KILL_SWITCH},
        )
        ctrl = npp.PowerProfileController(host.make_probe())
        res = ctrl.evaluate(apply_changes=True)
        self.assertFalse(res.can_apply)
        self.assertFalse(res.applied)
        self.assertEqual(host.write_commands, [])

    def test_safe_boot_blocks_apply(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(**{"kern.safeboot": 1}),
        )
        ctrl = npp.PowerProfileController(host.make_probe())
        res = ctrl.evaluate(apply_changes=True)
        self.assertTrue(res.safe_boot)
        self.assertFalse(res.can_apply)
        self.assertEqual(host.write_commands, [])

    def test_thermal_guard_blocks_ac_performance_when_hot(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_AC_CHARGED,
            ioreg_out=IOREG_AC_SAMPLE,
            sysctls=make_healthy_sysctls(
                **{
                    "debug.phx_pm_gfx_temp": 9250,  # 92.5 C >= 90 C
                    "debug.phx_cppc_boost": 0,
                    "debug.phx_cppc_max": 110,
                }
            ),
        )
        ctrl = npp.PowerProfileController(host.make_probe(), thermal_limit_c=90.0)
        res = ctrl.evaluate(apply_changes=True)
        self.assertTrue(res.thermal.over_limit)
        self.assertAlmostEqual(res.thermal.max_temp_c or 0.0, 92.5, places=1)
        self.assertFalse(res.can_apply)
        self.assertEqual(host.write_commands, [])

    def test_thermal_guard_still_allows_battery_throttle_down(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(**{"debug.phx_pm_gfx_temp": 9300}),
        )
        ctrl = npp.PowerProfileController(host.make_probe(), thermal_limit_c=90.0)
        res = ctrl.evaluate(apply_changes=True)
        self.assertTrue(res.thermal.over_limit)
        self.assertTrue(res.can_apply)
        self.assertTrue(res.applied)
        self.assertGreater(len(host.write_commands), 0)

    def test_non_root_blocks_apply_but_dry_run_succeeds(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            is_root=False,
        )
        ctrl = npp.PowerProfileController(host.make_probe())
        res_dry = ctrl.evaluate(apply_changes=False)
        self.assertTrue(res_dry.can_apply)
        self.assertFalse(res_dry.applied)
        self.assertEqual(host.write_commands, [])

        res_apply = ctrl.evaluate(apply_changes=True)
        self.assertFalse(res_apply.can_apply)
        self.assertFalse(res_apply.applied)
        self.assertEqual(host.write_commands, [])


class TestGfxoffAndRefreshGating(unittest.TestCase):
    def test_gfxoff_never_enabled_without_flag_even_if_sdma0_unhalted(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(**{"debug.phx_gfxoff_sdma_ok": 1}),
        )
        ctrl = npp.PowerProfileController(host.make_probe(), allow_gfxoff=False)
        res = ctrl.evaluate(apply_changes=True)
        self.assertTrue(res.applied)
        self.assertEqual(host.sysctls["debug.phx_gfxoff"], 0)

    def test_gfxoff_suppressed_when_sdma0_halted_or_unsampled(self) -> None:
        # Unsampled (-1)
        host_unsampled = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(**{"debug.phx_gfxoff_sdma_ok": -1}),
        )
        ctrl1 = npp.PowerProfileController(host_unsampled.make_probe(), allow_gfxoff=True)
        res1 = ctrl1.evaluate(apply_changes=True)
        self.assertFalse(res1.sdma0_unhalted)
        self.assertEqual(host_unsampled.sysctls["debug.phx_gfxoff"], 0)

        # Halted F32 bit 0 set
        host_halted = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(
                **{
                    "debug.phx_gfxoff_sdma_ok": 1,
                    "debug.phx_gfxoff_sdma_f32": 0x1,
                    "debug.phx_gfxoff_sdma_cntl": 0x10002440,
                    "debug.phx_gfxoff_sdma_cgcg": 0x2,
                }
            ),
        )
        ctrl2 = npp.PowerProfileController(host_halted.make_probe(), allow_gfxoff=True)
        res2 = ctrl2.evaluate(apply_changes=True)
        self.assertFalse(res2.sdma0_unhalted)
        self.assertEqual(host_halted.sysctls["debug.phx_gfxoff"], 0)

    def test_gfxoff_allowed_when_opted_in_and_sdma0_verified_unhalted(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(
                **{
                    "debug.phx_gfxoff_sdma_ok": 1,
                    "debug.phx_gfxoff_sdma_f32": 0x0,
                    "debug.phx_gfxoff_sdma_cntl": 0x10002440,
                    "debug.phx_gfxoff_sdma_cgcg": 0x2,
                }
            ),
        )
        ctrl = npp.PowerProfileController(host.make_probe(), allow_gfxoff=True)
        res = ctrl.evaluate(apply_changes=True)
        self.assertTrue(res.sdma0_unhalted)
        self.assertTrue(res.applied)
        self.assertEqual(host.sysctls["debug.phx_gfxoff"], 1)

    def test_gfxoff_suppressed_by_pending_boot_loop_marker(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(**{"debug.phx_gfxoff_sdma_ok": 1}),
            existing_paths={npp.GFXOFF_PENDING_MARKER},
        )
        ctrl = npp.PowerProfileController(host.make_probe(), allow_gfxoff=True)
        res = ctrl.evaluate(apply_changes=True)
        self.assertTrue(res.applied)
        self.assertEqual(host.sysctls["debug.phx_gfxoff"], 0)

    def test_display_refresh_only_toggled_when_managed_and_drr_enabled(self) -> None:
        # DRR=0 -> never invokes displayplacer
        host_drr0 = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            displays_out=SP_DISPLAYS_120HZ,
            sysctls=make_healthy_sysctls(**{"debug.phxfb_drr": 0}),
        )
        ctrl0 = npp.PowerProfileController(host_drr0.make_probe(), manage_refresh=True)
        ctrl0.evaluate(apply_changes=True)
        self.assertFalse(any(c[0] == "displayplacer" for c in host_drr0.write_commands))

        # DRR=1 -> invokes displayplacer hz:60
        host_drr1 = FakeHost(
            pmset_out=PMSET_BATTERY_MID,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            displays_out=SP_DISPLAYS_120HZ,
            sysctls=make_healthy_sysctls(**{"debug.phxfb_drr": 1}),
        )
        ctrl1 = npp.PowerProfileController(host_drr1.make_probe(), manage_refresh=True)
        res1 = ctrl1.evaluate(apply_changes=True)
        self.assertTrue(res1.applied)
        self.assertIn(("displayplacer", "hz:60"), host_drr1.write_commands)


class TestHysteresisAndDaemon(unittest.TestCase):
    def test_hysteresis_blocks_rapid_plug_unplug_thrashing(self) -> None:
        tracker = npp.HysteresisTracker(required_samples=3, cooldown_seconds=15.0)
        # Initial latch to AC at t=0
        eff, tr, _ = tracker.observe("ac", 0.0)
        self.assertEqual((eff, tr), ("ac", True))

        # Rapid flapping: battery, battery, ac -> resets debounce counter
        self.assertEqual(tracker.observe("battery", 5.0)[:2], ("ac", False))
        self.assertEqual(tracker.observe("battery", 10.0)[:2], ("ac", False))
        self.assertEqual(tracker.observe("ac", 15.0)[:2], ("ac", False))

        # 3 consecutive battery polls after cooldown -> transitions at t=30
        self.assertEqual(tracker.observe("battery", 20.0)[:2], ("ac", False))
        self.assertEqual(tracker.observe("battery", 25.0)[:2], ("ac", False))
        eff, tr, _ = tracker.observe("battery", 30.0)
        self.assertEqual((eff, tr), ("battery", True))

        # Immediate AC plugs within 15s cooldown -> held back until t >= 45
        self.assertEqual(tracker.observe("ac", 32.0)[:2], ("battery", False))
        self.assertEqual(tracker.observe("ac", 34.0)[:2], ("battery", False))
        eff, tr, reason = tracker.observe("ac", 36.0)
        self.assertEqual((eff, tr), ("battery", False))
        self.assertIn("cooldown", reason)

        # Cooldown expired at t=46 -> transitions to ac
        eff, tr, _ = tracker.observe("ac", 46.0)
        self.assertEqual((eff, tr), ("ac", True))

    def test_daemon_dry_run_never_mutates_and_emits_valid_json(self) -> None:
        host = FakeHost(
            pmset_out=PMSET_BATTERY_LOW,
            ioreg_out=IOREG_BATTERY_SAMPLE,
            sysctls=make_healthy_sysctls(),
        )
        ctrl = npp.PowerProfileController(host.make_probe())
        buf = io.StringIO()
        now = [0.0]

        def fake_clock() -> float:
            return now[0]

        def fake_sleep(dt: float) -> None:
            now[0] += dt

        rc = npp.run_daemon(
            controller=ctrl,
            interval_sec=5.0,
            debounce_samples=2,
            cooldown_sec=10.0,
            apply_changes=False,
            force_profile=None,
            max_iterations=3,
            as_json=True,
            query_display=False,
            sleep_fn=fake_sleep,
            clock_fn=fake_clock,
            out_stream=buf,
        )
        self.assertEqual(rc, 0)
        self.assertEqual(host.write_commands, [])
        lines = [ln for ln in buf.getvalue().splitlines() if ln.strip()]
        self.assertEqual(len(lines), 3)
        first = json.loads(lines[0])
        self.assertEqual(first["selected_profile"]["name"], "low_battery")
        self.assertTrue(first["daemon"]["transitioned"])
        self.assertFalse(first["applied"])


class TestLaunchdPlist(unittest.TestCase):
    def test_emit_plist_valid_xml_and_dry_run_default(self) -> None:
        xml = npp.generate_launchd_plist()
        parsed = plistlib.loads(xml.encode("utf-8"))
        self.assertEqual(parsed["Label"], npp.LAUNCHD_LABEL)
        self.assertIn("--dry-run", parsed["ProgramArguments"])
        self.assertNotIn("--apply", parsed["ProgramArguments"])
        self.assertIn(str(npp.DEFAULT_KILL_SWITCH), parsed["KeepAlive"]["PathState"])
        self.assertFalse(parsed["KeepAlive"]["PathState"][str(npp.DEFAULT_KILL_SWITCH)])

    def test_emit_plist_apply_opt_in(self) -> None:
        xml = npp.generate_launchd_plist(dry_run=False, allow_gfxoff=True, manage_refresh=True)
        parsed = plistlib.loads(xml.encode("utf-8"))
        self.assertIn("--apply", parsed["ProgramArguments"])
        self.assertIn("--allow-gfxoff", parsed["ProgramArguments"])
        self.assertIn("--manage-refresh", parsed["ProgramArguments"])


if __name__ == "__main__":
    unittest.main()
