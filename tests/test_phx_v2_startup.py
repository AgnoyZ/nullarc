#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Pseudo-environment tests for tools/phx_v2_startup.py.

The fake IO reproduces the order the live build-36 acceptance measured: before adoption the SMU reports
state=1 with DPM 0..0 (temperature and power already valid), adoption switches it to 800..2700, and only
then may the accelerator be claimed. The LiveIO tests run the real adapter against fake protected scripts
and fake `shutdown`/`killall` binaries, proving that neither the success, failure nor timeout path executes
a reboot or a timer cancellation. No hardware, NVRAM, EFI, launchd or real journal path is used.
"""
import importlib.util
import io as stdio
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stdout
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("phx_v2_startup", ROOT / "tools/phx_v2_startup.py")
STARTUP = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(STARTUP)

# Synthetic boot-session ids: the journal treats these as opaque keys, and no real boot id belongs in the tree.
BOOT = "11111111-2222-4333-8444-555555555555"
OTHER_BOOT = "AAAAAAAA-BBBB-4CCC-8DDD-EEEEEEEEEEEE"
BOOT_ARGS = "amfi=0x80 phxdebug=1 phx_uma_vram=2"
BOOT_ARGS_EXPLICIT = BOOT_ARGS + " phxfbhires"

PRE_PM = {"state": 1, "dpm_min": 0, "dpm_max": 0, "gfx_temp": 4050, "soc_temp": 4112,
          "socket_mw": 5824, "apu_mw": 23055, "vdd_mw": 3774, "gfxclk": 0}
POST_PM = {"state": 1, "dpm_min": 800, "dpm_max": 2700, "gfx_temp": 4050, "soc_temp": 4112,
           "socket_mw": 5824, "apu_mw": 23055, "vdd_mw": 3774, "gfxclk": 800}
ADOPTED = "adopt queue -> kr 0x0\nadopt gfx queue -> kr 0x0\n"


def geometry(**overrides):
    value = dict(STARTUP.GEOMETRY)
    value["GPU_commands"] = 0
    value.update(overrides)
    return value


class FakeClock:
    def __init__(self):
        self.t = 0.0

    def __call__(self):
        return self.t

    def sleep(self, seconds):
        self.t += seconds


class FakeIO:
    def __init__(self, boot=BOOT, build=36, stage="V2", hello_build=None, abi=STARTUP.ABI_1_12,
                 geo=None, bits="service", pm=None, post_pm=POST_PM, bringup_rc=0,
                 bringup_output=ADOPTED, queues_on_bringup=True, claim_rc=0, claim_visible=False,
                 claim_visible_after_claim=True, service_after=0, boot_args=BOOT_ARGS, dt_hidpi=None,
                 fault=None, sysctl_value=0, sysctl_after=0, claim_window=None, window_after=0,
                 drop_contract_at_call=None, drop_contract_on_claim=False):
        self.boot = boot
        self.build = build
        self.stage = stage
        self.hello_build = hello_build
        self.abi = abi
        self.geo = geometry() if geo is None else geo
        self._bits = None if bits is None else (STARTUP.STARTUP_SERVICE if bits == "service" else bits)
        self.pm_value = dict(PRE_PM) if pm is None else (None if pm == "absent" else pm)
        self.post_pm = post_pm
        self.bringup_rc = bringup_rc
        self.bringup_output = bringup_output
        self.queues_on_bringup = queues_on_bringup
        self.claim_rc = claim_rc
        self.claim_visible = claim_visible
        self.claim_visible_after_claim = claim_visible_after_claim
        self.service_after = service_after
        self.boot_args_value = boot_args
        self.dt_value = dt_hidpi
        self.fault_record = fault
        self.sysctl_value = sysctl_value
        self.sysctl_after = sysctl_after
        self.window_value = claim_window
        self.window_after = window_after
        self.drop_contract_at_call = drop_contract_at_call
        self.drop_contract_on_claim = drop_contract_on_claim
        self.service_calls = 0
        self.bits_calls = 0
        self.sysctl_calls = 0
        self.window_calls = 0
        self.bringup_calls = 0
        self.claim_calls = 0

    def boot_session(self):
        return self.boot

    def service(self):
        self.service_calls += 1
        if self.service_calls <= self.service_after:
            return None
        value = dict(self.geo)
        value.update({"build": self.build, "stage": self.stage,
                      "hello_build": self.build if self.hello_build is None else self.hello_build,
                      "hello_abi": self.abi})
        return value

    def startup_bits(self):
        self.bits_calls += 1
        if self.drop_contract_at_call == self.bits_calls:
            return None
        return self._bits

    def sysctl_readback(self):
        self.sysctl_calls += 1
        if self.sysctl_value is None or self.sysctl_calls <= self.sysctl_after:
            return None
        return self.sysctl_value

    def pm(self):
        value = dict(self.pm_value) if isinstance(self.pm_value, dict) else self.pm_value
        if self._bits is not None and STARTUP.Startup._pm_ready(value):
            self._bits |= STARTUP.STARTUP_PM
        return value

    def fault(self):
        return self.fault_record

    def boot_args(self):
        return self.boot_args_value

    def dt_hidpi(self):
        return self.dt_value

    def claim_present(self):
        return self.claim_visible

    def claim_window(self):
        self.window_calls += 1
        if self.window_calls <= self.window_after:
            return {"kill_switch": False, "framebuffer": True, "panel_opened": False, "desktop_busy": False}
        if self.window_value == "kill":
            return {"kill_switch": True, "framebuffer": True, "panel_opened": True, "desktop_busy": False}
        if self.window_value == "missed":
            return {"kill_switch": False, "framebuffer": True, "panel_opened": False, "desktop_busy": False}
        if self.window_value == "busy":
            return {"kill_switch": False, "framebuffer": True, "panel_opened": True, "desktop_busy": True}
        return {"kill_switch": False, "framebuffer": True, "panel_opened": True, "desktop_busy": False}

    def bringup(self):
        self.bringup_calls += 1
        if self.bringup_rc == 0:
            if self.post_pm is not None:
                self.pm_value = dict(self.post_pm) if isinstance(self.post_pm, dict) else self.post_pm
            if self._bits is not None and self.queues_on_bringup:
                self._bits |= STARTUP.STARTUP_QUEUES
        return {"rc": self.bringup_rc, "output": self.bringup_output}

    def claim(self):
        self.claim_calls += 1
        if self.claim_rc == 0:
            if self.drop_contract_on_claim:
                self._bits = None
            if self.claim_visible_after_claim:
                self.claim_visible = True
            if self._bits is not None:
                self._bits |= STARTUP.STARTUP_CLAIMED
        return self.claim_rc


class StartupTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.journals = 0

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def journal(self):
        self.journals += 1
        return self.tmp / ("journal-%d" % self.journals)

    def config(self, journal=None, **overrides):
        root = self.tmp / "install-root"
        paths = STARTUP.install_paths(str(root))
        value = {"install_root": str(root), "journal": str(journal or self.journal()), "claim": True,
                 "phxboot_off": str(self.tmp / "phxboot-off"), "poll_s": 1.0,
                 "mesboot": paths["mesboot"], "phxctl": paths["phxctl"], "full_sh": paths["full_sh"],
                 "timeouts": {"service_s": 5, "sysctl_s": 5, "bringup_s": 5, "pm_s": 5, "claim_s": 5}}
        value.update(overrides)
        return STARTUP.normalize_config(value)

    def run_startup(self, io, journal=None, **overrides):
        journal = journal or self.journal()
        config = self.config(journal=journal, **overrides)
        clock = FakeClock()
        runner = STARTUP.Startup(config, STARTUP.BootJournal(str(journal)), io,
                                 clock=clock, sleep=clock.sleep)
        return runner.run(), journal

    def journal_record(self, journal):
        return STARTUP.BootJournal(str(journal)).status()

    # -- the measured order ------------------------------------------------------------------------------------------
    def test_measured_startup_order_and_dpm_readiness(self):
        io = FakeIO(service_after=2)
        result, journal = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual([{"phase": "service", "outcome": "ok", "detail": "build 36 stage V2"},
                          {"phase": "sysctls", "outcome": "registered", "detail": "debug.phx_wait_timeouts=0"},
                          {"phase": "hidpi", "outcome": "ok", "detail": "off"},
                          {"phase": "queues", "outcome": "bringup"},
                          {"phase": "queues", "outcome": "adopted", "detail": "contract-bits"},
                          {"phase": "pm", "outcome": "ready", "detail": "DPM 800..2700"},
                          {"phase": "claim", "outcome": "window", "detail": "pre-login framebuffer panel opened"},
                          {"phase": "claim", "outcome": "requested"},
                          {"phase": "claim", "outcome": "verified"}], result["phases"])
        # the pre-adoption sample: state=1 with an empty range, yet temperature and power are already valid
        self.assertEqual({"state": 1, "dpm_min": 0, "dpm_max": 0}, result["observations"]["pm_before"])
        self.assertTrue(result["pm_early"]["gfx_temp"] > 0)
        self.assertEqual(0, result["pm_early"]["dpm_min"])
        self.assertEqual(1, io.bringup_calls)
        self.assertEqual(1, io.claim_calls)
        self.assertEqual(3, io.service_calls)          # two empty polls, then the service
        self.assertEqual("started", self.journal_record(journal)["outcome"])

    def test_state_alone_is_not_pm_readiness(self):
        io = FakeIO(post_pm={"state": 1, "dpm_min": 0, "dpm_max": 0, "gfx_temp": 4050, "socket_mw": 5824})
        result, journal = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("pm-not-ready", result["reason"])
        self.assertEqual({"state": 1, "dpm_min": 0, "dpm_max": 0}, result["detail"])
        self.assertEqual(1, io.bringup_calls)
        self.assertEqual(0, io.claim_calls)            # never publish an accelerator without a PM policy
        self.assertEqual("failed", self.journal_record(journal)["outcome"])
        self.assertEqual([], result["rollback"]["changes_by_tool"])

    def test_pm_range_is_not_enough_without_adoption(self):
        io = FakeIO(post_pm=POST_PM, queues_on_bringup=False, bringup_output="")
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("queue-adoption-missing", result["reason"])
        self.assertEqual(0, io.claim_calls)

    # -- identity admission ------------------------------------------------------------------------------------------
    def test_identity_refusals_happen_before_any_action(self):
        cases = [
            ("build-not-admitted", dict(build=39, stage=None)),
            ("build36-stage-not-v2", dict(build=36, stage="V1")),
            ("hello-build-mismatch", dict(build=36, stage="V2", hello_build=34)),
            ("abi-mismatch", dict(abi=0xC0000)),
            ("geometry-mismatch", dict(geo=geometry(MC_base=0x8000001000))),
            ("geometry-mismatch", dict(geo=geometry(TMR_physical=0x788001000))),
            ("layout-not-read-only", dict(geo=geometry(GPU_commands=1))),
        ]
        for reason, fields in cases:
            with self.subTest(reason=reason, fields=fields):
                io = FakeIO(**fields)
                result, journal = self.run_startup(io)
                self.assertEqual("failed", result["status"], result)
                self.assertEqual(reason, result["reason"])
                self.assertEqual(0, io.bringup_calls)
                self.assertEqual(0, io.claim_calls)
                self.assertEqual("failed", self.journal_record(journal)["outcome"])

    def test_expect_build_is_explicit(self):
        result, _ = self.run_startup(FakeIO(build=36), expect_build=34)
        self.assertEqual("build-not-expected", result["reason"])
        result, _ = self.run_startup(FakeIO(build=34, stage=None, bits=None, pm="absent",
                                            bringup_output=ADOPTED), expect_build=34)
        self.assertEqual("started", result["status"], result)

    # -- sysctl registration (lazy, from the HELLO user client) -------------------------------------------------------
    def test_sysctl_readback_is_a_startup_step_for_build36(self):
        io = FakeIO(sysctl_value=None)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("sysctl-not-registered", result["reason"])
        self.assertEqual(0, io.bringup_calls)
        self.assertEqual(0, io.claim_calls)

    def test_sysctl_readback_is_polled_until_the_table_appears(self):
        io = FakeIO(sysctl_after=2)
        result, _ = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual(3, io.sysctl_calls)
        self.assertEqual(0, result["observations"]["sysctl_wait_timeouts"])

    def test_build34_does_not_require_v2_sysctls(self):
        io = FakeIO(build=34, stage=None, bits=None, pm="absent", sysctl_value=None)
        result, _ = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual("legacy-not-required", result["phases"][1]["outcome"])

    # -- the two production entry paths ------------------------------------------------------------------------------
    def test_build34_legacy_entry_path_still_starts(self):
        io = FakeIO(build=34, stage=None, bits=None, pm="absent", post_pm=None,
                    bringup_output=ADOPTED)
        result, journal = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual("legacy-tools", result["source"])
        self.assertEqual(["service", "sysctls", "hidpi", "queues", "queues", "pm", "claim", "claim", "claim"],
                         [entry["phase"] for entry in result["phases"]])
        self.assertEqual("legacy-not-required", result["phases"][1]["outcome"])
        self.assertEqual("legacy-not-required", result["phases"][5]["outcome"])
        self.assertIsNone(result["observations"]["pm_before"])
        self.assertEqual(1, io.bringup_calls)
        self.assertEqual(1, io.claim_calls)
        self.assertEqual("started", self.journal_record(journal)["outcome"])

    def test_build36_accepted_image_without_contract_property(self):
        io = FakeIO(build=36, stage="V2", bits=None, bringup_output=ADOPTED)
        result, _ = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual("legacy-tools", result["source"])
        self.assertTrue(any(entry["outcome"] == "ready" for entry in result["phases"]
                            if entry["phase"] == "pm"))

    def test_legacy_queues_must_show_both_adoptions(self):
        io = FakeIO(build=34, stage=None, bits=None, pm="absent",
                    bringup_output="adopt queue -> kr 0x0\n")
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("queue-adoption-missing", result["reason"])
        self.assertEqual(0, io.claim_calls)

    # -- queue contract refusals (never reinitialize) -----------------------------------------------------------------
    def test_partial_adoption_refuses_without_reinit(self):
        io = FakeIO(bits=STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_COMPUTE_QUEUE)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("queue-adoption-partial", result["reason"])
        self.assertEqual(0, io.bringup_calls)
        self.assertEqual(0, io.claim_calls)

    def test_active_device_without_contract_refuses(self):
        io = FakeIO(bits=None, claim_visible=True)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("active-device-without-contract", result["reason"])
        self.assertEqual(0, io.bringup_calls)

    def test_contract_disappearing_during_pm_refuses(self):
        io = FakeIO(drop_contract_at_call=3)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("startup-contract-disappeared", result["reason"])
        self.assertEqual(0, io.claim_calls)

    def test_contract_disappearing_at_claim_refuses(self):
        io = FakeIO(drop_contract_on_claim=True)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("startup-contract-disappeared", result["reason"])
        self.assertEqual(1, io.claim_calls)

    def test_queue_bit_lost_during_pm_refuses(self):
        class LoseGfx(FakeIO):
            def startup_bits(self):
                self.bits_calls += 1
                if self.bits_calls == 3:
                    return self._bits & ~STARTUP.STARTUP_GFX_QUEUE
                return self._bits

        io = LoseGfx()
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("queue-adoption-lost", result["reason"])
        self.assertEqual(0, io.claim_calls)

    # -- the pre-login claim window -----------------------------------------------------------------------------------
    def test_claim_window_kill_switch_refuses(self):
        io = FakeIO(claim_window="kill")
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("phxboot-off", result["reason"])
        self.assertEqual(0, io.claim_calls)

    def test_claim_window_missed_refuses_instead_of_forcing(self):
        io = FakeIO(claim_window="missed")
        result, journal = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("claim-window-missed", result["reason"])
        self.assertEqual(0, io.claim_calls)
        self.assertEqual("failed", self.journal_record(journal)["outcome"])

    def test_logged_in_desktop_is_not_the_claim_window(self):
        io = FakeIO(claim_window="busy")
        result, _ = self.run_startup(io)
        self.assertEqual("claim-window-missed", result["reason"])
        self.assertEqual(0, io.claim_calls)

    def test_claim_window_opening_late_is_accepted(self):
        io = FakeIO(window_after=2)
        result, _ = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual(3, io.window_calls)
        self.assertEqual(1, io.claim_calls)

    def test_already_claimed_skips_window_and_claim(self):
        claimed = STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_QUEUES | STARTUP.STARTUP_CLAIMED
        io = FakeIO(bits=claimed, pm=POST_PM, claim_visible=True, claim_window="kill")
        result, _ = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual(0, io.window_calls)
        self.assertEqual(0, io.claim_calls)

    # -- once per boot -----------------------------------------------------------------------------------------------
    def test_repeated_invocation_same_boot_is_closed(self):
        journal = self.journal()
        first, _ = self.run_startup(FakeIO(), journal=journal)
        self.assertEqual("started", first["status"], first)
        second_io = FakeIO()
        second, _ = self.run_startup(second_io, journal=journal)
        self.assertEqual("already-started", second["status"], second)
        self.assertEqual(0, second_io.bringup_calls)
        self.assertEqual(0, second_io.claim_calls)

    def test_failure_closes_the_boot_until_the_next_one(self):
        journal = self.journal()
        first, _ = self.run_startup(FakeIO(bringup_rc=1, bringup_output=""), journal=journal)
        self.assertEqual("failed", first["status"], first)
        self.assertEqual("bringup-failed", first["reason"])
        second_io = FakeIO()
        second, _ = self.run_startup(second_io, journal=journal)
        self.assertEqual("closed", second["status"], second)
        self.assertEqual("previous-attempt-failed", second["reason"])
        self.assertEqual(0, second_io.bringup_calls)
        # a new boot is a new attempt
        third_io = FakeIO(boot=OTHER_BOOT)
        third, _ = self.run_startup(third_io, journal=journal)
        self.assertEqual("started", third["status"], third)
        self.assertEqual(1, third_io.bringup_calls)

    def test_already_adopted_device_skips_bringup(self):
        adopted = STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_QUEUES
        io = FakeIO(bits=adopted, pm=POST_PM)
        result, _ = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual(0, io.bringup_calls)          # never reinitialize an active device
        self.assertEqual(1, io.claim_calls)
        self.assertEqual("already-adopted", result["phases"][3]["outcome"])

    def test_claim_disabled_stops_ready_unclaimed(self):
        journal = self.journal()
        io = FakeIO()
        result, _ = self.run_startup(io, journal=journal, claim=False)
        self.assertEqual("ready-unclaimed", result["status"], result)
        self.assertEqual(0, io.claim_calls)
        self.assertEqual(0, io.window_calls)
        self.assertEqual("ready-unclaimed", self.journal_record(journal)["outcome"])
        second_io = FakeIO()
        second, _ = self.run_startup(second_io, journal=journal)
        self.assertEqual("closed", second["status"], second)
        self.assertEqual(0, second_io.bringup_calls)

    # -- fault, claim and rollback -----------------------------------------------------------------------------------
    def test_gpu_fault_blocks_startup(self):
        fault = {"valid": 1, "reason": 1, "queue": 0, "stage": 1, "generation": 0, "seq": 1,
                 "fence": 0, "vmid": 8, "pid": 77, "name": "vkprobe", "later_events": 0}
        io = FakeIO(bits=STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_FAULT, fault=fault)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("gpu-fault", result["reason"])
        self.assertEqual(77, result["detail"]["pid"])
        self.assertEqual(0, io.bringup_calls)
        self.assertEqual(0, io.claim_calls)

    def test_claim_failure_propagates_the_tool_exit_code(self):
        result, journal = self.run_startup(FakeIO(claim_rc=74))
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("claim-failed", result["reason"])
        self.assertEqual(74, result["detail"])        # mesboot now returns 74 for a refused selector-113 claim
        self.assertEqual("failed", self.journal_record(journal)["outcome"])

    def test_claim_must_become_visible(self):
        io = FakeIO(claim_visible_after_claim=False)
        result, journal = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("claim-not-visible", result["reason"])
        self.assertEqual(1, io.claim_calls)
        self.assertEqual("failed", self.journal_record(journal)["outcome"])
        second_io = FakeIO()
        second, _ = self.run_startup(second_io, journal=journal)
        self.assertEqual("closed", second["status"], second)
        self.assertEqual(0, second_io.claim_calls)

    def test_rollback_dry_run_is_inert(self):
        output = stdio.StringIO()
        with redirect_stdout(output):
            code = STARTUP.main(["--rollback-dry-run"])
        self.assertEqual(0, code)
        report = json.loads(output.getvalue())
        self.assertEqual("rollback-dry-run", report["status"])
        self.assertEqual([], report["rollback"]["changes_by_tool"])
        self.assertFalse(report["rollback"]["installs_files"])
        self.assertFalse(report["rollback"]["writes_nvram_or_efi"])
        self.assertFalse(report["rollback"]["reboots"])
        self.assertTrue(report["rollback"]["verify_commands"])

    # -- the PM daemon probe -----------------------------------------------------------------------------------------
    def test_pm_ready_probe_requires_dual_queues_and_the_contract_bit(self):
        class Stub:
            def __init__(self, bits, pm, fault=None):
                self.bits, self.pm_value, self.fault_record = bits, pm, fault

            def startup_bits(self):
                return self.bits

            def pm(self):
                return self.pm_value

            def fault(self):
                return self.fault_record

        config = self.config()
        both = STARTUP.STARTUP_QUEUES | STARTUP.STARTUP_PM
        cases = [
            (STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_PM, POST_PM, False),   # no queues: state/dpm alone is not it
            (STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_QUEUES, POST_PM, False),  # range but no contract PM bit
            (STARTUP.STARTUP_SERVICE | both, PRE_PM, False),                # bit but no valid range
            (STARTUP.STARTUP_SERVICE | both, POST_PM, True),
            (None, PRE_PM, False),                                          # legacy: state=1, DPM 0..0
            (None, POST_PM, True),                                          # legacy: explicit range
        ]
        for bits, pm, ready in cases:
            with self.subTest(bits=bits, pm=pm):
                report = STARTUP.Startup(config, None, Stub(bits, pm)).pm_ready()
                self.assertEqual("pm-ready" if ready else "pm-not-ready", report["status"])
                self.assertEqual(ready, report["status"] == "pm-ready")
        report = STARTUP.Startup(config, None, Stub(None, PRE_PM)).pm_ready()
        self.assertEqual("pm-not-ready", report["status"])

    def test_pm_ready_fails_on_a_fault(self):
        class Stub:
            def startup_bits(self):
                return STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_FAULT

            def pm(self):
                return POST_PM

            def fault(self):
                return {"valid": 1, "reason": 1, "pid": 9}

        with self.assertRaises(STARTUP.StartupRefused):
            STARTUP.Startup(self.config(), None, Stub()).pm_ready()

    # -- HiDPI contract classification -------------------------------------------------------------------------------
    def test_hidpi_shapes(self):
        self.assertEqual("off", STARTUP.hidpi_state(BOOT_ARGS, None))
        self.assertEqual("explicit", STARTUP.hidpi_state(BOOT_ARGS_EXPLICIT, None))
        self.assertEqual("options-only", STARTUP.hidpi_state(BOOT_ARGS, "1"))
        self.assertEqual("explicit+options", STARTUP.hidpi_state(BOOT_ARGS_EXPLICIT, "1"))

    def test_options_only_hidpi_is_a_stale_contract(self):
        io = FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1")
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("stale-hidpi-contract", result["reason"])
        self.assertEqual(0, io.bringup_calls)

    def test_explicit_hidpi_boot_arg_is_accepted(self):
        io = FakeIO(boot_args=BOOT_ARGS_EXPLICIT, dt_hidpi=None)
        result, _ = self.run_startup(io, hidpi="explicit")
        self.assertEqual("started", result["status"], result)
        self.assertEqual("explicit", result["observations"]["hidpi"])

    def test_hidpi_required_but_absent_refuses(self):
        result, _ = self.run_startup(FakeIO(), hidpi="explicit")
        self.assertEqual("hidpi-missing-explicit-boot-arg", result["reason"])

    def test_sealed_contract_is_next_boot(self):
        # The sealing boot is the preparation boot; the contract applies to a LATER boot, because the boot
        # session id after a reboot cannot be known when it is sealed.
        good = {"boot_args_sha256": STARTUP.sha256_text(BOOT_ARGS_EXPLICIT), "prepared_boot": OTHER_BOOT}
        io = FakeIO(boot_args=BOOT_ARGS_EXPLICIT)
        result, _ = self.run_startup(io, hidpi="explicit", sealed_contract=good)
        self.assertEqual("started", result["status"], result)

        same_boot = dict(good, prepared_boot=BOOT)
        result, _ = self.run_startup(FakeIO(boot_args=BOOT_ARGS_EXPLICIT), hidpi="explicit",
                                     sealed_contract=same_boot)
        self.assertEqual("hidpi-contract-same-boot", result["reason"])

        stale = dict(good, boot_args_sha256=STARTUP.sha256_text(BOOT_ARGS))
        result, _ = self.run_startup(FakeIO(boot_args=BOOT_ARGS_EXPLICIT), hidpi="explicit",
                                     sealed_contract=stale)
        self.assertEqual("hidpi-contract-digest-mismatch", result["reason"])

    # -- read-only observe and config strictness ---------------------------------------------------------------------
    def test_observe_is_read_only(self):
        journal = self.journal()
        io = FakeIO()
        config = self.config(journal=journal)
        result = STARTUP.Startup(config, None, io).observe()
        self.assertEqual("observed", result["status"], result)
        self.assertEqual(0, io.bringup_calls)
        self.assertEqual(0, io.claim_calls)
        self.assertEqual(0, io.window_calls)
        self.assertFalse(journal.exists())

    def test_config_rejects_implicit_or_malformed_values(self):
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"unknown": 1})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"claim": "yes"})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"timeouts": {"service_s": 1}})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"sealed_contract": {"boot_args_sha256": "zz"}})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"hidpi": "maybe"})
        # ONE install root: the tool must never verify one script and execute another from HOME/gpu.
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"mesboot": "/Users/Shared/gpu/phxctl/mesboot"})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"install_root": "/"})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"install_root": "/Users/Shared/phx-v2/../other"})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"phxboot_off": "relative/phxboot-off"})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"version": 1})


PROTECTED_BRINGUP = """#!/bin/bash
[ ! -f "${PHX34_WATCHDOG_ACK:-}" ] && exit 75
[ -n "${PHX34_WATCHDOG_ACK:-}" ] || exit 75
exit 0
"""


class LiveIOAdapterTest(unittest.TestCase):
    """The real LiveIO adapter, fake protected scripts and fake shutdown/killall binaries."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.root = self.tmp / "root"
        (self.root / "gpu").mkdir(parents=True)
        self.journal = self.tmp / "journal"
        self.journal.mkdir(mode=0o700)
        self.witness = self.tmp / "witness"
        self.late = self.tmp / "late"
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        self.bin_witness = self.tmp / "bin-witness"
        for name in ("shutdown", "killall"):
            path = self.bin / name
            path.write_text("#!/bin/bash\necho \"%s $*\" >> \"$BIN_WITNESS\"\n" % name)
            path.chmod(0o755)
        self.env = mock.patch.dict(os.environ, {
            "PATH": str(self.bin) + ":" + os.environ.get("PATH", ""),
            "BIN_WITNESS": str(self.bin_witness),
        })
        self.env.start()

    def tearDown(self):
        self.env.stop()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def config(self, **overrides):
        paths = STARTUP.install_paths(str(self.root))
        value = {"install_root": str(self.root), "journal": str(self.journal), "claim": False,
                 "phxboot_off": str(self.tmp / "phxboot-off"), "poll_s": 0.05,
                 "mesboot": paths["mesboot"], "phxctl": paths["phxctl"], "full_sh": paths["full_sh"],
                 "timeouts": {"service_s": 5, "sysctl_s": 5, "bringup_s": 5, "pm_s": 5, "claim_s": 5}}
        value.update(overrides)
        return STARTUP.normalize_config(value)

    def write_scripts(self, full_text, bringup_text=PROTECTED_BRINGUP):
        (self.root / "gpu/full.sh").write_text(full_text)
        (self.root / "gpu/bringup5.sh").write_text(bringup_text)

    def full(self, body):
        return ("#!/bin/bash\nset -u\n"
                '[ ! -f "${PHX34_WATCHDOG_ACK:-}" ] && exit 75\n'
                '[ -n "${PHX34_WATCHDOG_ACK:-}" ] || exit 75\n'
                '[ "$1" = kiqsched ] || exit 64\n'
                '[ "$HOME" = "%s" ] || exit 65\n' % self.root) + body

    def assert_no_reboot_command(self):
        self.assertFalse(self.bin_witness.exists(),
                         "shutdown/killall executed: %s" % (self.bin_witness.read_text()
                                                            if self.bin_witness.exists() else ""))

    def test_success_runs_the_protected_entry_with_the_supervision_token(self):
        body = ("printf 'home=%%s ack=%%s\\n' \"$HOME\" \"$PHX34_WATCHDOG_ACK\" > %s\n"
                "exit 0\n") % self.witness
        self.write_scripts(self.full(body))
        result = STARTUP.LiveIO(self.config()).bringup()
        self.assertEqual(0, result["rc"], result)
        self.assertTrue(result["supervised"])
        witness = self.witness.read_text()
        self.assertIn("home=%s" % self.root, witness)
        ack = witness.split("ack=")[1].strip()
        self.assertTrue(ack.startswith(str(self.journal)))
        self.assertTrue(os.path.isfile(ack))
        self.assertEqual(0o600, os.stat(ack).st_mode & 0o777)
        self.assert_no_reboot_command()

    def test_failure_returns_the_script_exit_code(self):
        self.write_scripts(self.full("exit 3\n"))
        result = STARTUP.LiveIO(self.config()).bringup()
        self.assertEqual(3, result["rc"], result)
        self.assert_no_reboot_command()

    def test_timeout_kills_the_process_group(self):
        self.write_scripts(self.full("( sleep 0.6; : > %s ) &\nsleep 5\n" % self.late))
        started = time.monotonic()
        result = STARTUP.LiveIO(self.config(timeouts={"service_s": 5, "sysctl_s": 5, "bringup_s": 0.25,
                                                      "pm_s": 5, "claim_s": 5})).bringup()
        self.assertEqual(124, result["rc"], result)
        self.assertLess(time.monotonic() - started, 3.0)
        time.sleep(0.9)
        self.assertFalse(self.late.exists(), "a child of the timed-out bring-up survived the group kill")
        self.assert_no_reboot_command()

    def test_unprotected_script_is_refused_and_never_executed(self):
        self.write_scripts("#!/bin/bash\ntouch %s\nexit 0\n" % self.witness)
        with self.assertRaises(STARTUP.StartupRefused) as caught:
            STARTUP.LiveIO(self.config()).bringup()
        self.assertEqual("bringup-script-unprotected", caught.exception.reason)
        self.assertFalse(self.witness.exists())

    def test_script_with_shutdown_arming_is_refused(self):
        self.write_scripts(self.full("killall shutdown\n"))
        with self.assertRaises(STARTUP.StartupRefused) as caught:
            STARTUP.LiveIO(self.config()).bringup()
        self.assertEqual("bringup-script-unprotected", caught.exception.reason)
        self.assertFalse(self.witness.exists())
        self.assert_no_reboot_command()

    def test_claim_propagates_an_early_selector_failure(self):
        tools = self.root / "gpu/phxctl"
        tools.mkdir(parents=True)
        mesboot = tools / "mesboot"
        mesboot.write_text("#!/bin/bash\nexit 74\n")
        mesboot.chmod(0o755)
        self.assertEqual(74, STARTUP.LiveIO(self.config()).claim())
        mesboot.write_text("#!/bin/bash\nexit 0\n")
        self.assertEqual(0, STARTUP.LiveIO(self.config()).claim())


if __name__ == "__main__":
    unittest.main()
