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
                 window_mode="firmware", target_panel=True, bypass_panel=False, hold=None,
                 console_user="root", console_known=True, framebuffer_read_ok=True,
                 build_identity="same", drop_contract_at_call=None, drop_contract_on_claim=False,
                 fw_stage_rc=0):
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
        self.fw_stage_rc = fw_stage_rc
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
        self.window_mode = window_mode
        self.target_panel = target_panel
        self.bypass_panel = bypass_panel
        self.hold = hold
        self.console_user = console_user
        self.console_known = console_known
        self.framebuffer_read_ok = framebuffer_read_ok
        self.build_identity_value = build if build_identity == "same" else build_identity
        self.drop_contract_at_call = drop_contract_at_call
        self.drop_contract_on_claim = drop_contract_on_claim
        self.service_calls = 0
        self.bits_calls = 0
        self.sysctl_calls = 0
        self.window_calls = 0
        self.bringup_calls = 0
        self.claim_calls = 0
        self.boot_bringup_calls = 0
        self.boot_claim_calls = 0
        self.boot_fw_stage_calls = 0
        self.kernel_calls = []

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

    def build_identity(self):
        return self.build_identity_value

    def boot_elapsed_s(self):
        return 0.0

    def claim_present(self):
        return self.claim_visible

    def claim_window(self):
        """One `claim_window()` record in the live shape: desktop mode, target vs bypass panel clients."""
        self.window_calls += 1
        panel = self.target_panel
        hold = self.hold
        kill = False
        busy = self.console_known and self.console_user not in STARTUP.PRELOGIN_CONSOLE_USERS
        read_ok = self.framebuffer_read_ok
        if self.window_calls <= self.window_after:
            panel = False
            hold = 1 if self.window_mode == "phxamdfb" else hold
        elif self.window_value == "kill":
            kill, panel = True, True
        elif self.window_value == "missed":
            panel = False
        elif self.window_value == "busy":
            panel, busy = True, True
        if not read_ok:
            return {"kill_switch": kill, "console_user": self.console_user,
                    "console_known": self.console_known, "desktop_busy": busy,
                    "framebuffer_read_ok": False, "mode": None, "target_class": None,
                    "target_present": False, "target_panel_opened": False,
                    "bypass_panel_opened": False, "instances": [], "hold": None,
                    "accelerator_present": self.claim_visible}
        return {"kill_switch": kill, "console_user": self.console_user,
                "console_known": self.console_known, "desktop_busy": busy,
                "framebuffer_read_ok": True, "mode": self.window_mode,
                "target_class": STARTUP.FRAMEBUFFER_TARGETS.get(self.window_mode),
                "target_present": self.window_mode in ("firmware", "phxamdfb"),
                "target_panel_opened": panel, "bypass_panel_opened": self.bypass_panel,
                "instances": [], "hold": hold, "accelerator_present": self.claim_visible}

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

    # -- Item #77: selector 129 firmware staging + selector 128 in place of mesboot/full.sh -------------------
    def boot_fw_stage(self):
        self.boot_fw_stage_calls += 1
        self.kernel_calls.append("stage-fw")
        return {"rc": self.fw_stage_rc, "output": "stage-fw: ok\n" if self.fw_stage_rc == 0 else "",
                "stderr": "" if self.fw_stage_rc == 0 else "stage-fw failed"}

    def boot_bringup(self):
        self.boot_bringup_calls += 1
        self.kernel_calls.append("boot")
        if self.bringup_rc == 0:
            if self.post_pm is not None:
                self.pm_value = dict(self.post_pm) if isinstance(self.post_pm, dict) else self.post_pm
            if self._bits is not None and self.queues_on_bringup:
                self._bits |= STARTUP.STARTUP_QUEUES
        return {"rc": self.bringup_rc, "output": self.bringup_output}

    def boot_claim(self):
        self.boot_claim_calls += 1
        self.kernel_calls.append("claim")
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

    # -- Item #77: the in-kernel boot path -----------------------------------------------------------------------
    def test_in_kernel_boot_uses_selector_128(self):
        io = FakeIO()
        result, journal = self.run_startup(io, in_kernel_boot=True)
        self.assertEqual("started", result["status"], result)
        self.assertEqual(1, io.boot_fw_stage_calls)  # selector 129 first
        self.assertEqual(1, io.boot_bringup_calls)
        self.assertEqual(0, io.bringup_calls)        # mesboot/full.sh never ran
        self.assertEqual(1, io.boot_claim_calls)
        self.assertEqual(0, io.claim_calls)
        self.assertEqual(["stage-fw", "boot", "claim"], io.kernel_calls)
        self.assertIn({"phase": "queues", "outcome": "in-kernel-fw-stage"}, result["phases"])
        self.assertIn({"phase": "queues", "outcome": "in-kernel-bringup"}, result["phases"])
        self.assertIn({"phase": "queues", "outcome": "adopted", "detail": "in-kernel"}, result["phases"])
        self.assertEqual({"rc": 0, "mode": "in-kernel"}, result["observations"]["fw_stage"])

    def test_in_kernel_boot_requires_the_contract(self):
        result, journal = self.run_startup(FakeIO(bits=None), in_kernel_boot=True)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("contract-missing-for-in-kernel-boot", result["reason"])

    def test_in_kernel_boot_refuses_a_failed_selector(self):
        io = FakeIO(bringup_rc=74)
        result, journal = self.run_startup(io, in_kernel_boot=True)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("boot-bringup-failed", result["reason"])
        self.assertEqual(1, io.boot_fw_stage_calls)
        self.assertEqual(1, io.boot_bringup_calls)
        self.assertEqual(0, io.boot_claim_calls)

    def test_in_kernel_boot_refuses_a_failed_firmware_stage(self):
        io = FakeIO(fw_stage_rc=75)
        result, journal = self.run_startup(io, in_kernel_boot=True)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("boot-fw-stage-failed", result["reason"])
        self.assertEqual(1, io.boot_fw_stage_calls)
        self.assertEqual(0, io.boot_bringup_calls)   # boot never runs after a failed stage-fw
        self.assertEqual(0, io.boot_claim_calls)

    def test_no_phxdebug_plan_is_pure_and_complete(self):
        config = self.config()
        debug_arg = STARTUP.NO_PHXDEBUG_DEBUG_ARG
        plan = STARTUP.no_phxdebug_plan(config, "amfi=0x80 " + debug_arg + " phx_uma_vram=2")
        self.assertTrue(plan["had_debug_arg"])
        self.assertEqual("amfi=0x80 phx_uma_vram=2", plan["boot_args_after"])
        self.assertEqual([], plan["changes_by_tool"])
        self.assertFalse(plan["writes_nvram_or_efi"])
        self.assertEqual(128, plan["selector"])
        self.assertEqual(129, plan["fw_stage_selector"])
        self.assertEqual([129, 128], plan["selectors"])
        self.assertEqual(config["install_root"] + "/gpu/fw", plan["fw_dir"])
        self.assertEqual([config["install_root"] + "/startup/startup-config.m2.json",
                          config["install_root"] + "/startup/startup-config.trial.json"],
                         plan["sealed_configs"])
        self.assertIn("reseal", " ".join(plan["steps"]))
        self.assertIn("stage-fw --fw-dir " + config["install_root"] + "/gpu/fw", " ".join(plan["steps"]))
        self.assertEqual(STARTUP.sha256_text("amfi=0x80 phx_uma_vram=2"), plan["boot_args_sha256_after"])
        self.assertEqual(2, len(plan["reseal_commands"]))
        for command, path in zip(plan["reseal_commands"], plan["sealed_configs"]):
            self.assertIn(path, command)
            self.assertIn(plan["boot_args_sha256_after"], command)
        self.assertEqual(3, len(plan["rollback_steps"]))
        self.assertIn("phxdebug=1", plan["rollback"])
        clean = STARTUP.no_phxdebug_plan(config, "amfi=0x80")
        self.assertFalse(clean["had_debug_arg"])
        self.assertEqual("amfi=0x80", clean["boot_args_after"])

    def test_in_kernel_boot_config_type(self):
        with self.assertRaises(ValueError):
            self.config(in_kernel_boot="yes")

    # -- the merged M2 desktop schema (live M2 contract) beside Item #77 ---------------------------------------------
    def m2_config(self, **overrides):
        paths = STARTUP.install_paths(str(self.tmp / "install-root"))
        value = {"install_root": str(self.tmp / "install-root"), "journal": str(self.journal()),
                 "claim": True, "expect_build": 36, "desktop": "m2",
                 "m2": {"presence_s": 60.0, "hold_budget_s": 90.0, "arm_wait_s": 8.0,
                        "panel_wait_s": 20.0, "settle_s": 30.0,
                        "allow_file": "/Library/GPUBundles/nvmtl-allow.txt"},
                 "phxboot_off": str(self.tmp / "phxboot-off"), "poll_s": 1.0,
                 "mesboot": paths["mesboot"], "phxctl": paths["phxctl"], "full_sh": paths["full_sh"]}
        value.update(overrides)
        return STARTUP.normalize_config(value)

    def test_m2_config_schema_is_accepted_and_validated(self):
        config = self.m2_config()
        self.assertEqual("m2", config["desktop"])
        self.assertEqual(90.0, config["m2"]["hold_budget_s"])
        self.assertEqual("/Library/GPUBundles/nvmtl-allow.txt", config["m2"]["allow_file"])
        self.assertFalse(config["in_kernel_boot"])
        # The takeover is irreversible in a boot: build 36 and claim true are mandatory.
        with self.assertRaises(ValueError):
            self.m2_config(expect_build=None)
        with self.assertRaises(ValueError):
            self.m2_config(claim=False)
        with self.assertRaises(ValueError):
            self.m2_config(m2={"presence_s": 1})
        with self.assertRaises(ValueError):
            self.m2_config(m2=dict(self.m2_config()["m2"], hold_budget_s=120))
        with self.assertRaises(ValueError):
            self.m2_config(desktop="m2-takeover")
        # `auto` is still the default and never requires the m2 block to be meaningful.
        self.assertEqual("auto", self.config()["desktop"])

    def test_m2_and_in_kernel_boot_configs_compose(self):
        config = self.m2_config(in_kernel_boot=True)
        self.assertTrue(config["in_kernel_boot"])
        self.assertEqual("m2", config["desktop"])
        self.assertEqual(36, config["expect_build"])

    def test_m2_window_disposition_requires_explicit_authorisation(self):
        window = {"kill_switch": False, "framebuffer_read_ok": True, "mode": "phxamdfb",
                  "target_present": True, "target_panel_opened": False, "hold": 1,
                  "console_known": True, "desktop_busy": False}
        self.assertEqual(("ready", None, None), STARTUP.window_disposition(window, allow_m2=True))
        self.assertEqual(("refuse", "m2-supervised-path", None),
                         STARTUP.window_disposition(window))
        self.assertEqual(("refuse", "m2-panel-open", None),
                         STARTUP.window_disposition(dict(window, target_panel_opened=True),
                                                    allow_m2=True))

    def test_m2_plus_in_kernel_queues_use_the_kernel_selectors(self):
        io = FakeIO()
        config = self.m2_config(in_kernel_boot=True)
        runner = STARTUP.Startup(config, None, io, clock=FakeClock(), sleep=lambda seconds: None)
        bits, source = runner._queues(io.startup_bits())
        self.assertEqual(["stage-fw", "boot"], io.kernel_calls)
        self.assertEqual(0, io.bringup_calls)          # full.sh never ran
        self.assertEqual("contract-bits", source)
        self.assertTrue(bits & STARTUP.STARTUP_QUEUES == STARTUP.STARTUP_QUEUES)
        self.assertIn({"phase": "queues", "outcome": "in-kernel-fw-stage"}, runner.phases)

    # -- the measured order ------------------------------------------------------------------------------------------
    def test_measured_startup_order_and_dpm_readiness(self):
        io = FakeIO(service_after=2)
        result, journal = self.run_startup(io)
        self.assertEqual("started", result["status"], result)
        self.assertEqual([{"phase": "service", "outcome": "ok", "detail": "build 36 stage V2"},
                          {"phase": "sysctls", "outcome": "registered", "detail": "debug.phx_wait_timeouts=0"},
                          {"phase": "hidpi", "outcome": "ok", "detail": "off"},
                          {"phase": "desktop", "outcome": "ok", "detail": "firmware IONDRVFramebuffer"},
                          {"phase": "queues", "outcome": "bringup"},
                          {"phase": "queues", "outcome": "adopted", "detail": "contract-bits"},
                          {"phase": "pm", "outcome": "ready", "detail": "DPM 800..2700"},
                          {"phase": "claim", "outcome": "window",
                           "detail": "pre-login firmware framebuffer panel opened"},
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
        # The refusal belongs to the PM phase, not to the last phase that completed (queues).
        self.assertEqual("pm", self.journal_record(journal)["phase"])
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
        self.assertEqual(["service", "sysctls", "hidpi", "desktop", "queues", "queues", "pm",
                          "claim", "claim", "claim"],
                         [entry["phase"] for entry in result["phases"]])
        self.assertEqual("legacy-not-required", result["phases"][1]["outcome"])
        self.assertEqual("legacy-not-required", result["phases"][6]["outcome"])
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
        self.assertEqual(0, io.bringup_calls)          # the entry stops before any device action
        self.assertEqual(0, io.claim_calls)

    def test_claim_window_missed_refuses_instead_of_forcing(self):
        io = FakeIO(claim_window="missed")
        result, journal = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("claim-window-missed", result["reason"])
        self.assertEqual(0, io.claim_calls)
        self.assertEqual("failed", self.journal_record(journal)["outcome"])
        # A missed claim window is a claim failure, not a PM failure (PM was the last phase that completed).
        self.assertEqual("claim", self.journal_record(journal)["phase"])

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

    def test_another_framebuffers_client_is_not_the_firmware_window(self):
        # Only a bypass instance has a panel client; the target firmware framebuffer has none.
        io = FakeIO(window_mode="firmware", target_panel=False, bypass_panel=True)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("claim-window-missed", result["reason"])
        self.assertEqual(0, io.claim_calls)

    def test_unreadable_framebuffer_is_not_a_window(self):
        io = FakeIO(framebuffer_read_ok=False)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("claim-window-unknown", result["reason"])
        self.assertEqual(0, io.claim_calls)
        self.assertEqual("unknown", [entry["outcome"] for entry in result["phases"]
                                     if entry["phase"] == "desktop"][0])

    def test_unreadable_console_is_not_prelogin_evidence(self):
        # The old adapter read a failed `stat` as an empty console user and called that pre-login.
        io = FakeIO(console_known=False, console_user=None)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("claim-window-unknown", result["reason"])
        self.assertEqual(0, io.claim_calls)

    # -- the PhxAMDFB (M2) desktop is not this entry's path -----------------------------------------------------------
    def test_m2_desktop_is_refused_at_the_entry(self):
        io = FakeIO(window_mode="phxamdfb", target_panel=False, hold=1)
        result, journal = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("m2-supervised-path", result["reason"])
        self.assertEqual(0, io.bringup_calls)          # no queue adoption on the supervised M2 path
        self.assertEqual(0, io.claim_calls)
        self.assertEqual("failed", self.journal_record(journal)["outcome"])

    def test_m2_open_target_panel_is_refused(self):
        io = FakeIO(window_mode="phxamdfb", target_panel=True, hold=1)
        result, _ = self.run_startup(io)
        self.assertEqual("m2-panel-open", result["reason"])
        self.assertEqual(0, io.bringup_calls)
        self.assertEqual(0, io.claim_calls)

    def test_m2_released_hold_is_refused(self):
        io = FakeIO(window_mode="phxamdfb", target_panel=False, hold=0)
        result, _ = self.run_startup(io)
        self.assertEqual("m2-hold-released", result["reason"])
        self.assertEqual(0, io.bringup_calls)

    def test_m2_unreadable_hold_is_refused(self):
        io = FakeIO(window_mode="phxamdfb", target_panel=False, hold=None)
        result, _ = self.run_startup(io)
        self.assertEqual("m2-hold-unknown", result["reason"])
        self.assertEqual(0, io.bringup_calls)

    def test_m2_bypass_client_does_not_open_the_target_panel(self):
        # The firmware framebuffer's client belongs to another display; the PhxAMDFB target is closed.
        io = FakeIO(window_mode="phxamdfb", target_panel=False, bypass_panel=True, hold=1)
        result, _ = self.run_startup(io)
        self.assertEqual("m2-supervised-path", result["reason"])
        self.assertEqual(0, io.bringup_calls)
        self.assertEqual(0, io.claim_calls)

    def test_m2_appearing_after_the_entry_refuses_at_claim(self):
        class LateM2(FakeIO):
            def claim_window(self):
                if self.window_calls:
                    return super().claim_window()
                self.window_calls = 1
                record = super().claim_window()
                record.update({"mode": "firmware", "target_class": "IONDRVFramebuffer",
                               "target_present": True, "target_panel_opened": True, "hold": None})
                return record

        io = LateM2(window_mode="phxamdfb", target_panel=True, hold=1)
        result, _ = self.run_startup(io)
        self.assertEqual("failed", result["status"], result)
        self.assertEqual("m2-panel-open", result["reason"])
        self.assertEqual(0, io.claim_calls)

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
        self.assertEqual("already-adopted", result["phases"][4]["outcome"])

    def test_claim_disabled_stops_ready_unclaimed(self):
        journal = self.journal()
        io = FakeIO()
        result, _ = self.run_startup(io, journal=journal, claim=False)
        self.assertEqual("ready-unclaimed", result["status"], result)
        self.assertEqual(0, io.claim_calls)
        self.assertEqual(1, io.window_calls)           # the desktop gate ran; no claim window was needed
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

    # -- the PM daemon probes ----------------------------------------------------------------------------------------
    class PmStub:
        def __init__(self, bits, pm, build=None, fault=None):
            self.bits, self.pm_value, self.build, self.fault_record = bits, pm, build, fault

        def startup_bits(self):
            return self.bits

        def pm(self):
            return self.pm_value

        def fault(self):
            return self.fault_record

        def build_identity(self):
            return self.build

    def test_pm_ready_build36_requires_the_contract(self):
        both = STARTUP.STARTUP_QUEUES | STARTUP.STARTUP_PM
        cases = [
            (STARTUP.STARTUP_SERVICE | both, POST_PM, "pm-ready", None),
            (STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_PM, POST_PM, "pm-not-ready", "queues-not-adopted"),
            (STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_QUEUES, POST_PM, "pm-not-ready", "pm-bit-absent"),
            (STARTUP.STARTUP_SERVICE | both, PRE_PM, "pm-not-ready", "dpm-not-valid"),
            # The live 701B7D47 trial result: no contract property, a valid-looking DPM range. The trial
            # config must not take the missing-contract legacy path.
            (None, POST_PM, "pm-not-ready", "startup-contract-missing"),
            (None, PRE_PM, "pm-not-ready", "startup-contract-missing"),
        ]
        for bits, pm, status, reason in cases:
            with self.subTest(bits=bits, pm=pm):
                report = STARTUP.Startup(self.config(expect_build=36), None,
                                         self.PmStub(bits, pm, build=36)).pm_ready()
                self.assertEqual(status, report["status"])
                self.assertEqual(reason, report.get("reason"))
                self.assertEqual("contract-bits", report["source"])
                self.assertEqual(36, report["expected_build"])

    def test_pm_ready_build34_keeps_the_legacy_dpm_rule(self):
        for bits, pm, ready in [(None, POST_PM, True), (None, PRE_PM, False)]:
            with self.subTest(bits=bits):
                report = STARTUP.Startup(self.config(expect_build=34), None,
                                         self.PmStub(bits, pm, build=34)).pm_ready()
                self.assertEqual("pm-ready" if ready else "pm-not-ready", report["status"])
                self.assertEqual("legacy-dpm", report["source"])

    def test_pm_ready_without_expect_build_detects_the_running_build(self):
        config = self.config()
        report = STARTUP.Startup(config, None, self.PmStub(None, POST_PM, build=34)).pm_ready()
        self.assertEqual("pm-ready", report["status"])
        self.assertEqual("legacy-dpm", report["source"])
        report = STARTUP.Startup(config, None, self.PmStub(None, POST_PM, build=36)).pm_ready()
        self.assertEqual("pm-not-ready", report["status"])
        self.assertEqual("startup-contract-missing", report["reason"])
        report = STARTUP.Startup(config, None, self.PmStub(None, POST_PM, build=None)).pm_ready()
        self.assertEqual("pm-not-ready", report["status"])
        self.assertEqual("build-unknown", report["reason"])
        report = STARTUP.Startup(self.config(expect_build=36), None,
                                 self.PmStub(None, POST_PM, build=34)).pm_ready()
        self.assertEqual("build-not-expected", report["reason"])

    def test_pm_ready_fails_on_a_fault(self):
        stub = self.PmStub(STARTUP.STARTUP_SERVICE | STARTUP.STARTUP_FAULT, POST_PM,
                           build=36, fault={"valid": 1, "reason": 1, "pid": 9})
        with self.assertRaises(STARTUP.StartupRefused):
            STARTUP.Startup(self.config(), None, stub).pm_ready()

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

    def test_resealed_options_only_contract_is_admitted_on_a_later_boot(self):
        # The live ThinkBook boot is options-only (phxfb-hidpi=1, no phxfbhires). The documented resealed
        # alternative must work without touching boot-args, in both HiDPI-on modes: the digest and the
        # different prepared boot are the admission test.
        sealed = {"boot_args_sha256": STARTUP.sha256_text(BOOT_ARGS), "prepared_boot": OTHER_BOOT}
        for mode in ("auto", "explicit"):
            with self.subTest(mode=mode):
                io = FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1")
                result, _ = self.run_startup(io, hidpi=mode, sealed_contract=sealed)
                self.assertEqual("started", result["status"], result)
                self.assertEqual("options-only", result["observations"]["hidpi"])
                self.assertGreaterEqual(io.bringup_calls, 1)

    def test_resealed_options_only_still_refuses_every_unproven_case(self):
        sealed = {"boot_args_sha256": STARTUP.sha256_text(BOOT_ARGS), "prepared_boot": OTHER_BOOT}
        cases = [
            ("unsealed-auto", FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1"),
             {"hidpi": "auto"}, "stale-hidpi-contract"),
            ("unsealed-explicit", FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1"),
             {"hidpi": "explicit"}, "stale-hidpi-contract"),
            ("mismatched-digest", FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1"),
             {"hidpi": "auto", "sealed_contract": dict(
                 sealed, boot_args_sha256=STARTUP.sha256_text(BOOT_ARGS_EXPLICIT))},
             "hidpi-contract-digest-mismatch"),
            ("same-boot", FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1"),
             {"hidpi": "auto", "sealed_contract": dict(sealed, prepared_boot=BOOT)},
             "hidpi-contract-same-boot"),
            ("wrong-desktop-mode", FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1"),
             {"hidpi": "off", "sealed_contract": sealed}, "hidpi-unexpected"),
            ("explicit-without-arg", FakeIO(boot_args=BOOT_ARGS, dt_hidpi=None),
             {"hidpi": "explicit"}, "hidpi-missing-explicit-boot-arg"),
        ]
        for name, fake, overrides, reason in cases:
            with self.subTest(case=name):
                result, _ = self.run_startup(fake, **overrides)
                self.assertEqual(reason, result["reason"], result)
        # An unreadable boot-args read (nvram failed) must not be admitted by a digest of the empty string.
        empty = {"boot_args_sha256": STARTUP.sha256_text(""), "prepared_boot": OTHER_BOOT}
        result, _ = self.run_startup(FakeIO(boot_args="", dt_hidpi="1"), hidpi="auto",
                                     sealed_contract=empty)
        self.assertEqual("hidpi-input-unreadable", result["reason"])

    def test_staged_trial_config_admits_the_resealed_options_only_boot(self):
        # The trial config the package actually installs (expect_build 36, hidpi explicit) plus the
        # owner-supplied reseal for this options-only boot: the real Startup path must start.
        spec = importlib.util.spec_from_file_location("v2_startup_stage_for_hidpi",
                                                      ROOT / "tools/v2_startup_stage.py")
        stage = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = stage
        spec.loader.exec_module(stage)
        sealed = {"boot_args_sha256": STARTUP.sha256_text(BOOT_ARGS), "prepared_boot": OTHER_BOOT}
        journal = self.journal()
        config = STARTUP.normalize_config(dict(
            stage.startup_config(36), journal=str(journal),
            phxboot_off=str(self.tmp / "phxboot-off"), poll_s=1.0, sealed_contract=sealed,
            timeouts={"service_s": 5, "sysctl_s": 5, "bringup_s": 5, "pm_s": 5, "claim_s": 5}))
        self.assertEqual("explicit", config["hidpi"])
        self.assertEqual(36, config["expect_build"])
        io = FakeIO(boot_args=BOOT_ARGS, dt_hidpi="1")
        clock = FakeClock()
        result = STARTUP.Startup(config, STARTUP.BootJournal(str(journal)), io,
                                 clock=clock, sleep=clock.sleep).run()
        self.assertEqual("started", result["status"], result)
        self.assertEqual("options-only", result["observations"]["hidpi"])
        self.assertGreaterEqual(io.bringup_calls, 1)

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
        # Command paths are explicit absolute config values, never resolved through PATH or the environment.
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"commands": {"sysctl": "sysctl"}})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"commands": {"sysctl": "/usr/sbin/../bin/sysctl"}})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"commands": {"python": "/usr/bin/python3"}})
        with self.assertRaises(ValueError):
            STARTUP.normalize_config({"commands": "sysctl=/usr/sbin/sysctl"})
        merged = STARTUP.normalize_config({"commands": {"sysctl": "/fake/sysctl"}})
        self.assertEqual("/fake/sysctl", merged["commands"]["sysctl"])
        self.assertEqual("/usr/sbin/ioreg", merged["commands"]["ioreg"])


# Real ioreg tree shapes: each framebuffer is a root, and its panel clients are the children under it.
FIRMWARE_TREE = """+-o .Display_boot  <class IONDRVFramebuffer, id 0x1000002a0, registered, matched, active, busy 0, retain 9>
  {
    "IOClass" = "IONDRVFramebuffer"
    "IOUserClientClass" = "IOFramebufferUserClient"
  }

  +-o IOFramebufferUserClient  <class IOFramebufferUserClient, id 0x1000003b1, registered, matched, active, busy 0, retain 5>
    {
      "IOClass" = "IOFramebufferUserClient"
    }
  +-o IOFramebufferSharedUserClient  <class IOFramebufferSharedUserClient, id 0x1000003c2, registered, matched, active, busy 0, retain 5>
"""

M2_BYPASS_TREE = """+-o .Display_boot  <class IONDRVFramebuffer, id 0x1000002a0, registered, matched, active, busy 0, retain 9>
  {
    "IOClass" = "IONDRVFramebuffer"
  }

  +-o IOFramebufferUserClient  <class IOFramebufferUserClient, id 0x1000003b1, registered, matched, active, busy 0, retain 5>

+-o PhxAMDFB  <class PhxAMDFB, id 0x1000004c0, registered, matched, active, busy 0, retain 12>
  {
    "IOClass" = "PhxAMDFB"
  }
"""

M2_OPEN_TREE = """+-o PhxAMDFB  <class PhxAMDFB, id 0x1000004c0, registered, matched, active, busy 0, retain 12>
  {
    "IOClass" = "PhxAMDFB"
  }

  +-o IOFramebufferUserClient  <class IOFramebufferUserClient, id 0x1000005d3, registered, matched, active, busy 0, retain 5>
"""

UNKNOWN_TREE = """+-o .Display_external  <class AppleCLCD2, id 0x1000006e0, registered, matched, active, busy 0, retain 7>
  {
    "IOClass" = "AppleCLCD2"
  }

  +-o IOFramebufferUserClient  <class IOFramebufferUserClient, id 0x1000007f1, registered, matched, active, busy 0, retain 5>
"""


class FramebufferTreeTest(unittest.TestCase):
    """The parser that attributes a panel client to the framebuffer instance that owns it."""

    def test_firmware_framebuffer_with_its_panel_client(self):
        tree = STARTUP.parse_framebuffer_tree(FIRMWARE_TREE)
        self.assertTrue(tree["read_ok"])
        self.assertEqual("firmware", tree["mode"])
        self.assertEqual("IONDRVFramebuffer", tree["target_class"])
        self.assertTrue(tree["target_present"])
        self.assertTrue(tree["target_panel_opened"])
        self.assertFalse(tree["bypass_panel_opened"])

    def test_m2_bypass_client_is_not_the_target_panel(self):
        tree = STARTUP.parse_framebuffer_tree(M2_BYPASS_TREE)
        self.assertEqual("phxamdfb", tree["mode"])
        self.assertEqual("PhxAMDFB", tree["target_class"])
        self.assertTrue(tree["target_present"])
        self.assertFalse(tree["target_panel_opened"])
        self.assertTrue(tree["bypass_panel_opened"])   # the firmware display's client, not the target

    def test_m2_open_target_panel(self):
        tree = STARTUP.parse_framebuffer_tree(M2_OPEN_TREE)
        self.assertEqual("phxamdfb", tree["mode"])
        self.assertTrue(tree["target_panel_opened"])
        self.assertFalse(tree["bypass_panel_opened"])

    def test_another_framebuffer_class_is_an_unknown_desktop(self):
        tree = STARTUP.parse_framebuffer_tree(UNKNOWN_TREE)
        self.assertTrue(tree["read_ok"])
        self.assertIsNone(tree["mode"])
        self.assertFalse(tree["target_present"])
        self.assertFalse(tree["target_panel_opened"])

    def test_unreadable_or_empty_output_is_not_a_window(self):
        for text in (None, "", "   \n"):
            with self.subTest(text=text):
                tree = STARTUP.parse_framebuffer_tree(text)
                self.assertFalse(tree["read_ok"])
                self.assertIsNone(tree["mode"])
                self.assertFalse(tree["target_present"])

    def test_disposition_never_turns_an_unknown_into_a_window(self):
        firmware = {"kill_switch": False, "framebuffer_read_ok": True, "mode": "firmware",
                    "target_present": True, "target_panel_opened": True,
                    "console_known": True, "desktop_busy": False}
        self.assertEqual(("ready", None, None), STARTUP.window_disposition(firmware))
        for change, expected in [({"console_known": False}, "claim-window-unknown"),
                                 ({"framebuffer_read_ok": False}, "claim-window-unknown"),
                                 ({"target_panel_opened": False}, "claim-window-missed"),
                                 ({"kill_switch": True}, "phxboot-off")]:
            window = dict(firmware, **change)
            state, reason, wait_reason = STARTUP.window_disposition(window)
            if reason is not None:
                self.assertEqual(("refuse", expected), (state, reason))
            else:
                self.assertEqual(("wait", expected), (state, wait_reason))
        m2 = {"kill_switch": False, "framebuffer_read_ok": True, "mode": "phxamdfb",
              "target_present": True, "target_panel_opened": False, "hold": 1,
              "console_known": True, "desktop_busy": False}
        self.assertEqual(("refuse", "m2-supervised-path", None), STARTUP.window_disposition(m2))
        self.assertEqual(("refuse", "m2-panel-open", None),
                         STARTUP.window_disposition(dict(m2, target_panel_opened=True)))
        self.assertEqual(("refuse", "m2-hold-released", None),
                         STARTUP.window_disposition(dict(m2, hold=0)))
        self.assertEqual(("wait", None, "m2-hold-unknown"),
                         STARTUP.window_disposition(dict(m2, hold=None)))


class BootStateTest(unittest.TestCase):
    """The PM daemon's boot-state probe through the real CLI, a real journal and a fake boot-session read."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.journal = self.tmp / "journal"
        self.root = self.tmp / "root"
        paths = STARTUP.install_paths(str(self.root))
        self.fake = self.tmp / "sysctl"
        self.write_sysctl(BOOT)
        self.config_path = self.tmp / "config.json"
        self.config = STARTUP.normalize_config({
            "install_root": str(self.root), "journal": str(self.journal), "claim": False,
            "phxboot_off": str(self.tmp / "phxboot-off"),
            "mesboot": paths["mesboot"], "phxctl": paths["phxctl"], "full_sh": paths["full_sh"],
            "commands": {"sysctl": str(self.fake)},
        })
        self.config_path.write_text(json.dumps(self.config))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def write_sysctl(self, boot=None):
        body = "#!/bin/sh\n"
        if boot is not None:
            body += ('if [ "$1" = "-n" ] && [ "$2" = "kern.bootsessionuuid" ]; then\n'
                     '    echo "%s"\n    exit 0\nfi\n' % boot)
        body += "exit 1\n"
        self.fake.write_text(body)
        self.fake.chmod(0o755)

    def seed(self, boot, outcome, phase="claim"):
        journal = STARTUP.BootJournal(str(self.journal))
        self.assertIsNone(journal.begin(boot))
        journal.finish(boot, outcome, phase)

    def boot_state(self):
        output = stdio.StringIO()
        with redirect_stdout(output):
            code = STARTUP.main(["--config", str(self.config_path), "--boot-state"])
        return code, json.loads(output.getvalue())

    def test_started_boot_is_ready(self):
        self.seed(BOOT, "started")
        code, report = self.boot_state()
        self.assertEqual((0, "ready", True), (code, report["state"], report["ready"]))
        self.assertEqual("started", report["outcome"])

    def test_ready_unclaimed_is_ready(self):
        self.seed(BOOT, "ready-unclaimed")
        code, report = self.boot_state()
        self.assertEqual((0, "ready"), (code, report["state"]))

    def test_failed_startup_is_not_ready(self):
        self.seed(BOOT, "failed")
        code, report = self.boot_state()
        self.assertEqual((1, "failed", False), (code, report["state"], report["ready"]))
        self.assertEqual("startup-failed", report["reason"])

    def test_running_startup_is_pending(self):
        self.seed(BOOT, "running", phase="start")
        code, report = self.boot_state()
        self.assertEqual((2, "running"), (code, report["state"]))

    def test_no_record_and_another_boots_record_are_pending(self):
        code, report = self.boot_state()
        self.assertEqual((2, "pending", "no-record"), (code, report["state"], report["reason"]))
        self.seed(OTHER_BOOT, "started")
        code, report = self.boot_state()
        self.assertEqual((2, "pending", "other-boot"), (code, report["state"], report["reason"]))

    def test_unsafe_journal_is_pending_not_ready(self):
        self.journal.mkdir(mode=0o755)
        os.chmod(self.journal, 0o755)
        code, report = self.boot_state()
        self.assertEqual((2, "journal-unknown"), (code, report["state"]))

    def test_unreadable_boot_identity_is_boot_unknown(self):
        self.write_sysctl(None)
        self.seed(BOOT, "started")
        code, report = self.boot_state()
        self.assertEqual((3, "boot-unknown", False), (code, report["state"], report["ready"]))


PROTECTED_BRINGUP = """#!/bin/bash
[ ! -f "${PHX34_WATCHDOG_ACK:-}" ] && exit 75
[ -n "${PHX34_WATCHDOG_ACK:-}" ] || exit 75
exit 0
"""


class FakeRunner:
    """A subprocess.run stand-in for LiveIO: one (returncode, stdout) answer per command, recorded."""

    def __init__(self, answers):
        self.answers = answers
        self.calls = []

    def __call__(self, argv, **kwargs):
        self.calls.append(list(argv))
        answer = self.answers(argv)
        if answer is None:
            return subprocess.CompletedProcess(argv, 1, b"", b"unexpected command")
        rc, text = answer
        return subprocess.CompletedProcess(argv, rc, text.encode(), b"")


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

    def claim_io(self, answers, commands=None):
        runner = FakeRunner(answers)
        overrides = {"commands": commands} if commands else {}
        return STARTUP.LiveIO(self.config(**overrides), runner=runner), runner

    @staticmethod
    def window_answers(tree, console=("root\n", True), hold=None):
        def answers(argv):
            joined = " ".join(argv)
            if "-rc IOFramebuffer -d2" in joined:
                return (0, tree) if tree is not None else (1, "")
            if "-rc NMXAccel -d0" in joined:
                return 0, ""
            if "-f %Su /dev/console" in joined:
                text, ok = console
                return (0 if ok else 1), text
            if "debug.phxfb_hold" in joined:
                return (0, "%d\n" % hold) if hold is not None else (1, "")
            return None
        return answers

    def test_claim_window_reads_the_real_framebuffer_tree(self):
        io, runner = self.claim_io(self.window_answers(FIRMWARE_TREE))
        window = io.claim_window()
        self.assertTrue(window["framebuffer_read_ok"])
        self.assertEqual("firmware", window["mode"])
        self.assertTrue(window["target_panel_opened"])
        self.assertEqual("root", window["console_user"])
        self.assertTrue(window["console_known"])
        self.assertFalse(window["desktop_busy"])
        self.assertIsNone(window["hold"])
        # The firmware desktop never depends on the M2 busy hold: the sysctl is not even read.
        self.assertFalse(any("debug.phxfb_hold" in " ".join(call) for call in runner.calls))

    def test_claim_window_never_counts_another_displays_client(self):
        io, _ = self.claim_io(self.window_answers(M2_BYPASS_TREE, hold=1))
        window = io.claim_window()
        self.assertEqual("phxamdfb", window["mode"])
        self.assertFalse(window["target_panel_opened"])
        self.assertTrue(window["bypass_panel_opened"])
        self.assertEqual(1, window["hold"])

    def test_claim_window_empty_stat_output_is_not_prelogin(self):
        io, _ = self.claim_io(self.window_answers(FIRMWARE_TREE, console=("", True)))
        window = io.claim_window()
        self.assertIsNone(window["console_user"])
        self.assertFalse(window["console_known"])

    def test_claim_window_failed_reads_are_unknown_not_prelogin(self):
        io, _ = self.claim_io(self.window_answers(None, console=("", False)))
        window = io.claim_window()
        self.assertFalse(window["framebuffer_read_ok"])
        self.assertIsNone(window["mode"])
        self.assertFalse(window["console_known"])
        self.assertIsNone(window["hold"])

    def test_claim_window_uses_the_configured_command_paths(self):
        commands = {"sysctl": str(self.tmp / "fake-sysctl"), "ioreg": str(self.tmp / "fake-ioreg"),
                    "stat": str(self.tmp / "fake-stat"), "nvram": str(self.tmp / "fake-nvram"),
                    "bash": str(self.tmp / "fake-bash")}
        io, runner = self.claim_io(self.window_answers(M2_OPEN_TREE, hold=1), commands=commands)
        io.claim_window()
        called = {call[0] for call in runner.calls}
        self.assertIn(commands["ioreg"], called)
        self.assertIn(commands["stat"], called)
        self.assertIn(commands["sysctl"], called)

    def test_in_kernel_live_service_never_invokes_mesboot_or_phxctl(self):
        layout = ("mc_base=0x8000000000 fb_phys=0x780000000 fb_bytes=0x100000000 "
                  "aperture_bytes=0x10000000 table_phys=0x782400000 default_phys=0x782440000 "
                  "tmr_phys=0x788000000 geometry_valid=1 hello_abi=0xc0001 hello_build=36\n")
        ioreg = '  "phx-build" = 36\n  "phx-stage" = "V2"\n  "phx-startup" = 1\n'
        def answers(argv):
            tool = os.path.basename(argv[0])
            if tool == "phx_boot_bringup" and argv[1:] == ["layout"]:
                return 0, layout
            if tool == "ioreg":
                return 0, ioreg
            return None
        runner = FakeRunner(answers)
        io = STARTUP.LiveIO(self.config(in_kernel_boot=True), runner=runner)
        record = io.service()
        self.assertEqual(36, record["build"])
        self.assertEqual("V2", record["stage"])
        self.assertEqual(STARTUP.GEOMETRY["MC_base"], record["MC_base"])
        self.assertEqual(STARTUP.GEOMETRY["system_aperture_high"], record["system_aperture_high"])
        self.assertEqual(0, record["GPU_commands"])
        self.assertEqual(0xC0001, record["hello_abi"])
        self.assertEqual(36, record["hello_build"])
        self.assertFalse(any(os.path.basename(call[0]) in ("mesboot", "phxctl") for call in runner.calls),
                         runner.calls)
        self.assertTrue(any(os.path.basename(call[0]) == "phx_boot_bringup" for call in runner.calls))
        # On the in-kernel path the fault record comes from the kernel's read-only counters, never
        # from `phxctl fault`; an unreadable set of counters stays unknown (None).
        runner2 = FakeRunner(lambda argv: None)
        io2 = STARTUP.LiveIO(self.config(in_kernel_boot=True), runner=runner2)
        self.assertIsNone(io2.fault())
        self.assertEqual(1, len(runner2.calls))
        self.assertEqual(
            [STARTUP.DEFAULT_COMMANDS["sysctl"], "-n", "debug.phx_uma_vram_faults",
             "debug.phx_hang_kills", "debug.phx_soft_resets", "debug.phx_pm_errors"],
            runner2.calls[0])
        self.assertFalse(any(os.path.basename(call[0]) in ("mesboot", "phxctl") for call in runner2.calls))

    def test_in_kernel_live_fault_reads_the_kernel_counters(self):
        def answers(argv):
            if os.path.basename(argv[0]) == "sysctl":
                return 0, "0\n0\n0\n0\n"
            return None
        runner = FakeRunner(answers)
        io = STARTUP.LiveIO(self.config(in_kernel_boot=True), runner=runner)
        self.assertEqual({"valid": 0, "source": "kernel-sysctls",
                          "counters": {"phx_uma_vram_faults": 0, "phx_hang_kills": 0,
                                       "phx_soft_resets": 0, "phx_pm_errors": 0}},
                         io.fault())

        def faulted(argv):
            if os.path.basename(argv[0]) == "sysctl":
                return 0, "2\n0\n0\n1\n"
            return None
        runner3 = FakeRunner(faulted)
        record = STARTUP.LiveIO(self.config(in_kernel_boot=True), runner=runner3).fault()
        self.assertEqual(1, record["valid"])
        self.assertEqual("kernel-fault-counters", record["reason"])
        self.assertEqual(2, record["phx_uma_vram_faults"])
        self.assertEqual(1, record["phx_pm_errors"])
        self.assertFalse(any(os.path.basename(call[0]) in ("mesboot", "phxctl") for call in runner3.calls))

    def test_in_kernel_live_boot_fw_stage_uses_fixed_fw_dir(self):
        def answers(argv):
            if os.path.basename(argv[0]) == "phx_boot_bringup" and argv[1] == "stage-fw":
                return 0, "stage-fw: ok\n"
            return None
        runner = FakeRunner(answers)
        io = STARTUP.LiveIO(self.config(in_kernel_boot=True), runner=runner)
        result = io.boot_fw_stage()
        self.assertEqual(0, result["rc"], result)
        self.assertEqual([[str(self.root / "gpu/phxctl/phx_boot_bringup"), "stage-fw", "--fw-dir",
                           str(self.root / "gpu/fw")]], runner.calls)

    def test_claim_propagates_an_early_selector_failure(self):
        tools = self.root / "gpu/phxctl"
        tools.mkdir(parents=True)
        mesboot = tools / "mesboot"
        mesboot.write_text("#!/bin/bash\nexit 74\n")
        mesboot.chmod(0o755)
        self.assertEqual(74, STARTUP.LiveIO(self.config()).claim())
        mesboot.write_text("#!/bin/bash\nexit 0\n")
        self.assertEqual(0, STARTUP.LiveIO(self.config()).claim())


class InKernelCliTest(unittest.TestCase):
    """The CLI flags reach the normalized config: `--in-kernel-boot` enables, `--legacy-boot` reverts."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        paths = STARTUP.install_paths(str(self.tmp / "root"))
        config = STARTUP.normalize_config({
            "install_root": str(self.tmp / "root"), "journal": str(self.tmp / "journal"),
            "claim": True, "phxboot_off": str(self.tmp / "phxboot-off"),
            "mesboot": paths["mesboot"], "phxctl": paths["phxctl"], "full_sh": paths["full_sh"],
        })
        self.config_path = self.tmp / "config.json"
        self.config_path.write_text(json.dumps(config))
        self.captured = {}

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_flag(self, *flags):
        captured = self.captured

        class FakeLive:
            def __init__(self, config, runner=None):
                captured.clear()
                captured.update(config)

            def boot_args(self):
                return ""

        original = STARTUP.LiveIO
        STARTUP.LiveIO = FakeLive
        try:
            with redirect_stdout(stdio.StringIO()):
                return STARTUP.main(["--config", str(self.config_path), "--no-phxdebug-plan"] + list(flags))
        finally:
            STARTUP.LiveIO = original

    def test_in_kernel_boot_and_legacy_boot_flags(self):
        self.assertEqual(0, self.run_flag("--in-kernel-boot"))
        self.assertTrue(self.captured["in_kernel_boot"])
        self.assertEqual(0, self.run_flag("--in-kernel-fw-stage"))
        self.assertTrue(self.captured["in_kernel_boot"])
        self.assertEqual(0, self.run_flag("--legacy-boot"))
        self.assertFalse(self.captured["in_kernel_boot"])
        self.assertEqual(0, self.run_flag())
        self.assertFalse(self.captured["in_kernel_boot"])


if __name__ == "__main__":
    unittest.main()
