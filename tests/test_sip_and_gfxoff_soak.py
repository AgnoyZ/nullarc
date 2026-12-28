#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline tests for minimal-SIP trial tooling and GFXOFF/SDMA0 soak guards.

No test touches the live system: SIP parsing uses fake csrutil outputs, the
trial editor works on temporary plists, power-tune runs with trap PATH binaries
and temporary paths, and the soak/verify scripts are exercised in dry-run/help
or with fake commands in temporary directories.
"""

from __future__ import annotations

import hashlib
import json
import os
import plistlib
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/installer"))
sys.path.insert(0, str(ROOT / "tests"))

from nullarc_lib import model  # noqa: E402
import test_nullarc_installer as installer_base  # noqa: E402
import test_phx_power_tune as power_base  # noqa: E402

GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
TRIAL_TOOL = ROOT / "tools/security/sip_trial_tool.py"
VERIFY_SH = ROOT / "tools/security/verify_sip_trial.sh"
SOAK_SH = ROOT / "tools/power/phx_gfxoff_soak.sh"
POWER_TUNE_SCRIPTS = [
    ROOT / "tools/launchd/phx-power-tune.sh",
    ROOT / "tools/phx-power-tune/phx-power-tune.sh",
]

SIP_0X87F = "System Integrity Protection status: disabled.\n"
SIP_ENABLED = "System Integrity Protection status: enabled.\n"


def sip_custom(kext="disabled", fs="disabled", nvram="enabled", debug="enabled",
               dtrace="enabled", apple="disabled") -> str:
    return (
        "System Integrity Protection status: unknown (Custom Configuration).\n\n"
        "Configuration:\n"
        "    Apple Internal: %s\n"
        "    Kext Signing: %s\n"
        "    Filesystem Protections: %s\n"
        "    Debugging Restrictions: %s\n"
        "    DTrace Restrictions: %s\n"
        "    NVRAM Protections: %s\n"
        "    BaseSystem Verification: enabled\n"
    ) % (apple, kext, fs, debug, dtrace, nvram)


SIP_0X803 = sip_custom(nvram="enabled")
SIP_0X843 = sip_custom(nvram="disabled")


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class SipParserTest(unittest.TestCase):
    def test_legacy_disabled_is_relaxed(self):
        d = model.parse_csrutil_status(SIP_0X87F)
        self.assertEqual(d["status"], "disabled")
        self.assertTrue(d["relaxed"])
        self.assertEqual(d["nvram_protections"], "unknown")
        self.assertIsNone(d["nvram_protections_enabled"])

    def test_custom_minimal_masks_are_relaxed_with_bit_flags_and_nvram_state(self):
        d803 = model.parse_csrutil_status(SIP_0X803)
        self.assertEqual(d803["status"], "custom")
        self.assertTrue(d803["relaxed"])
        self.assertEqual(d803["kext_signing"], "disabled")
        self.assertEqual(d803["filesystem_protections"], "disabled")
        self.assertEqual(d803["nvram_protections"], "enabled")
        self.assertIs(d803["flags"]["nvram_protections"], True)
        self.assertIs(d803["flags"]["kext_signing"], False)
        self.assertIs(d803["flags"]["filesystem_protections"], False)
        self.assertIs(d803["flags"]["debugging_restrictions"], True)
        self.assertIs(d803["flags"]["dtrace_restrictions"], True)

        d843 = model.parse_csrutil_status(SIP_0X843)
        self.assertEqual(d843["status"], "custom")
        self.assertTrue(d843["relaxed"])
        self.assertEqual(d843["nvram_protections"], "disabled")
        self.assertIs(d843["flags"]["nvram_protections"], False)
        self.assertIs(d843["nvram_protections_enabled"], False)

    def test_enabled_and_partial_or_unknown_statuses_fail_closed(self):
        cases = {
            "enabled": SIP_ENABLED,
            "kext enabled": sip_custom(kext="enabled"),
            "filesystem enabled": sip_custom(fs="enabled"),
            "both missing": "System Integrity Protection status: unknown (Custom Configuration).\n",
            "one missing": "System Integrity Protection status: unknown (Custom Configuration).\n"
                           "    Kext Signing: disabled\n",
            "garbage": "not csrutil output\n",
            "empty": "",
            "contradictory disabled": SIP_0X87F + "    Kext Signing: enabled\n",
        }
        for name, text in cases.items():
            with self.subTest(name=name):
                d = model.parse_csrutil_status(text)
                self.assertFalse(d["relaxed"], (name, d))

    def test_require_sip_relaxed_accepts_all_three_and_refuses_bad(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        fake = Path(tmp.name) / "csrutil"
        fake.write_text("#!/bin/bash\ncat \"$FAKE_SIP_FILE\"\n")
        fake.chmod(0o755)
        sip_file = Path(tmp.name) / "status.txt"

        def check(text: str) -> None:
            sip_file.write_text(text)
            runner = model.Runner(str(tmp.name), env={"CSRUTIL_BIN": str(fake),
                                                      "FAKE_SIP_FILE": str(sip_file)})
            model.require_sip_relaxed(runner, "test operation")

        for text in (SIP_0X87F, SIP_0X803, SIP_0X843):
            check(text)
        for text in (SIP_ENABLED, sip_custom(kext="enabled"),
                     sip_custom(fs="enabled")):
            with self.subTest(text=text.splitlines()[0]):
                sip_file.write_text(text)
                runner = model.Runner(str(tmp.name), env={"CSRUTIL_BIN": str(fake),
                                                          "FAKE_SIP_FILE": str(sip_file)})
                with self.assertRaises(model.ToolError) as ctx:
                    model.require_sip_relaxed(runner, "test operation")
                self.assertIn("System Integrity Protection", str(ctx.exception))


class AuditSipDetailTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.env = installer_base.Env(self.base)
        # The audit also lists the two new opt-in kill switches.
        shared = self.env.root / "Users/Shared/gpu"
        (shared / "phxsdma-off").write_text("")
        (shared / "phxgfxoff-off").write_text("")

    def tearDown(self):
        self._tmp.cleanup()

    def audit(self, sip_text: str) -> dict:
        result = self.env.run("audit", "--root", str(self.env.root), "--json",
                              extra={"MOCK_SIP": sip_text})
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_audit_json_surfaces_custom_sip_flags_and_nvram_protections(self):
        for text, expected_status, nvram in (
            (SIP_0X803, "custom", "enabled"),
            (SIP_0X843, "custom", "disabled"),
        ):
            with self.subTest(nvram=nvram):
                data = self.audit(text)
                plat = data["platform"]
                self.assertEqual(plat["sip"], expected_status)
                self.assertTrue(plat["sip_relaxed"])
                self.assertEqual(plat["sip_nvram_protections"], nvram)
                self.assertEqual(plat["sip_detail"]["nvram_protections"], nvram)
                self.assertIs(plat["sip_detail"]["flags"]["kext_signing"], False)
                self.assertIs(plat["sip_detail"]["flags"]["filesystem_protections"], False)
                self.assertEqual(plat["sip_detail"]["flags"]["nvram_protections"],
                                 nvram == "enabled")
                self.assertTrue(data["kill_switches"]["phxsdma-off"])
                self.assertTrue(data["kill_switches"]["phxgfxoff-off"])

    def test_audit_json_legacy_disabled_and_enabled_flags(self):
        data = self.audit(SIP_0X87F)
        self.assertEqual(data["platform"]["sip"], "disabled")
        self.assertTrue(data["platform"]["sip_relaxed"])
        data = self.audit(SIP_ENABLED)
        self.assertEqual(data["platform"]["sip"], "enabled")
        self.assertFalse(data["platform"]["sip_relaxed"])


def make_opencore_config(mask: int = 0x87F) -> dict:
    return {
        "ACPI": {"Add": []},
        "NVRAM": {
            "Add": {
                GUID: {
                    "boot-args": "test-token phx_uma_vram=2",
                    "csr-active-config": mask.to_bytes(4, "little"),
                    "prev-lang:kbd": b"en-US:0",
                }
            },
            "Delete": {GUID: ["boot-args"]},
        },
        "Kernel": {"Add": []},
    }


class SipTrialToolTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.config = self.base / "config.plist"
        with self.config.open("wb") as fh:
            plistlib.dump(make_opencore_config(0x87F), fh)
        self.env = dict(os.environ, OCVALIDATE_BIN=str(self.base / "no-ocvalidate"))

    def tearDown(self):
        self._tmp.cleanup()

    def run_tool(self, *args: str, env_extra: dict | None = None):
        env = dict(self.env)
        if env_extra:
            env.update(env_extra)
        return subprocess.run([sys.executable, "-B", str(TRIAL_TOOL)] + list(args),
                              capture_output=True, text=True, env=env, timeout=30)

    def load(self) -> dict:
        with self.config.open("rb") as fh:
            return plistlib.load(fh)

    def test_dry_run_is_default_and_mutates_nothing(self):
        before = sha256(self.config)
        backup_dir = self.base / "backup"
        result = self.run_tool("--target", "0x803", "--config", str(self.config),
                               "--backup-dir", str(backup_dir))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("DRY-RUN", result.stdout)
        self.assertEqual(sha256(self.config), before)
        self.assertFalse(backup_dir.exists())
        data = self.load()
        self.assertEqual(data["NVRAM"]["Add"][GUID]["csr-active-config"],
                         b"\x7f\x08\x00\x00")
        self.assertNotIn("csr-active-config", data["NVRAM"]["Delete"][GUID])

    def test_dry_run_json_reports_exact_expected_encodings(self):
        result = self.run_tool("--target", "0x843", "--config", str(self.config), "--json")
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(report["mode"], "dry-run")
        self.assertFalse(report["applied"])
        self.assertEqual(report["expected_bytes"], "43080000")
        self.assertEqual(report["expected_base64"], "QwgAAA==")
        self.assertTrue(report["boot_args_unchanged"])
        self.assertEqual(report["validation"]["plutil"]["returncode"], 0)

    def test_apply_0x803_then_0x843_then_rollback_to_0x87f(self):
        original = self.config.read_bytes()
        boot_before = make_opencore_config(0x87F)["NVRAM"]["Add"][GUID]["boot-args"]
        backup_a = self.base / "backup-a"
        r803 = self.run_tool("--target", "0x803", "--config", str(self.config),
                             "--backup-dir", str(backup_a), "--apply", "--json")
        self.assertEqual(r803.returncode, 0, r803.stderr + r803.stdout)
        rep803 = json.loads(r803.stdout)
        self.assertTrue(rep803["applied"])
        self.assertEqual(rep803["expected_base64"], "AwgAAA==")
        d = self.load()
        self.assertEqual(d["NVRAM"]["Add"][GUID]["csr-active-config"], b"\x03\x08\x00\x00")
        self.assertEqual(d["NVRAM"]["Add"][GUID]["boot-args"], boot_before)
        self.assertEqual(d["NVRAM"]["Add"][GUID]["prev-lang:kbd"], b"en-US:0")
        self.assertIn("csr-active-config", d["NVRAM"]["Delete"][GUID])
        self.assertIn("boot-args", d["NVRAM"]["Delete"][GUID])
        self.assertEqual(len(d["NVRAM"]["Delete"][GUID]),
                         len(set(d["NVRAM"]["Delete"][GUID])))
        backup_files = [p for p in backup_a.iterdir() if p.name.endswith(".bak")]
        self.assertEqual(len(backup_files), 1)
        self.assertEqual(backup_files[0].read_bytes(), original)
        rollback_a = backup_a / "rollback-sip-087f.sh"
        self.assertTrue(rollback_a.is_file())
        self.assertTrue(os.access(rollback_a, os.X_OK))
        bash_n = subprocess.run(["bash", "-n", str(rollback_a)], capture_output=True, text=True)
        self.assertEqual(bash_n.returncode, 0, bash_n.stderr)

        backup_b = self.base / "backup-b"
        r843 = self.run_tool("--target", "0x843", "--config", str(self.config),
                             "--backup-dir", str(backup_b), "--apply", "--json")
        self.assertEqual(r843.returncode, 0, r843.stderr + r843.stdout)
        rep843 = json.loads(r843.stdout)
        self.assertEqual(rep843["expected_base64"], "QwgAAA==")
        d = self.load()
        self.assertEqual(d["NVRAM"]["Add"][GUID]["csr-active-config"], b"\x43\x08\x00\x00")
        self.assertEqual(d["NVRAM"]["Add"][GUID]["boot-args"], boot_before)
        self.assertEqual(d["NVRAM"]["Delete"][GUID].count("csr-active-config"), 1)
        # backup-b captured the 0x803 config before replacing it with 0x843.
        bfiles = [p for p in backup_b.iterdir() if p.name.endswith(".bak")]
        self.assertEqual(len(bfiles), 1)
        with bfiles[0].open("rb") as fh:
            self.assertEqual(plistlib.load(fh)["NVRAM"]["Add"][GUID]["csr-active-config"],
                             b"\x03\x08\x00\x00")

        # Roll back with the first backup's generated script -> exact 0x87F original.
        rb = subprocess.run(["bash", str(rollback_a)], capture_output=True, text=True)
        self.assertEqual(rb.returncode, 0, rb.stderr)
        self.assertEqual(self.config.read_bytes(), original)
        d = self.load()
        self.assertEqual(d["NVRAM"]["Add"][GUID]["csr-active-config"], b"\x7f\x08\x00\x00")
        self.assertEqual(d["NVRAM"]["Add"][GUID]["boot-args"], boot_before)

    def test_failed_ocvalidate_leaves_config_untouched_and_no_backup(self):
        fake = self.base / "ocvalidate-fail"
        fake.write_text("#!/bin/bash\necho 'fake ocvalidate failure' >&2\nexit 1\n")
        fake.chmod(0o755)
        before = sha256(self.config)
        backup_dir = self.base / "backup"
        result = self.run_tool("--target", "0x803", "--config", str(self.config),
                               "--backup-dir", str(backup_dir), "--apply",
                               env_extra={"OCVALIDATE_BIN": str(fake)})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ocvalidate failed", result.stderr)
        self.assertEqual(sha256(self.config), before)
        self.assertFalse(backup_dir.exists())

    def test_invalid_target_and_malformed_config_fail_closed(self):
        before = sha256(self.config)
        r = self.run_tool("--target", "0x123", "--config", str(self.config))
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(sha256(self.config), before)
        bad = self.base / "bad.plist"
        bad.write_text("not a plist")
        r = self.run_tool("--target", "0x803", "--config", str(bad), "--apply")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("cannot parse", r.stderr)


PHXCTL_FAKE = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
state_file = Path(os.environ["PHXCTL_STATE"])
log_file = Path(os.environ["PHXCTL_LOG"])
pending = os.environ.get("PHXCTL_PENDING", "")
exists = Path(pending).exists() if pending else False
with log_file.open("a") as fh:
    fh.write(" ".join(sys.argv[1:]) + " pending_exists=%d\n" % (1 if exists else 0))
state = json.loads(state_file.read_text()) if state_file.exists() else \
    {"0xf89a": 0x08084001, "0x127c": 0, "0x12bc": 0}
args = sys.argv[1:]
if not args:
    sys.exit(1)
if args[0] == "regs" and len(args) == 2:
    print("%s: 0x%08x" % (args[1], state.get(args[1].lower(), 0)))
    sys.exit(0)
if args[0] == "wreg" and len(args) == 3:
    reg = args[1].lower()
    if os.environ.get("PHXCTL_FAIL_WRITE", "").lower() == reg:
        sys.stderr.write("fake phxctl write refused\n")
        sys.exit(1)
    val = int(args[2], 0)
    state[reg] = val
    state_file.write_text(json.dumps(state))
    print("wreg %s = 0x%08x -> kr 0x00000000 readback 0x%08x" % (args[1], val, val))
    sys.exit(0)
sys.exit(1)
'''


class PowerTuneOptinTest(unittest.TestCase):
    OPTIN_KEYS = {
        "debug.phx_soft_resets": "0",
        "debug.phx_uma_vram_faults": "0",
        "debug.phxfb_zc_faults": "0",
        "debug.phx_gfxoff_ms": "500",
        "debug.phx_gfxoff": "0",
        "debug.phx_gfxoff_state": "0",
        "debug.phx_gfxoff_entries": "0",
        "debug.phx_gfxoff_wakes": "0",
        "debug.phx_gfxoff_errors": "0",
        "debug.phx_gfxoff_reason": "0",
    }

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.sandbox = power_base.Sandbox(self.base)
        self.off = self.sandbox.off
        self.mark = self.sandbox.mark
        self.log = self.sandbox.log
        self.conf = self.sandbox.conf
        for path in (self.off, self.mark, self.log, self.conf):
            path.parent.mkdir(parents=True, exist_ok=True)
        self.sdma_off = self.base / "Users/Shared/gpu/phxsdma-off"
        self.gfxoff_off = self.base / "Users/Shared/gpu/phxgfxoff-off"
        self.pending = self.base / "var/db/phxgfxoff.pending"
        self.pending.parent.mkdir(parents=True, exist_ok=True)
        self.phxctl = self.base / "phxctl"
        self.phxctl.write_text("#!" + sys.executable + "\n" + PHXCTL_FAKE)
        self.phxctl.chmod(0o755)
        self.phx_state = self.base / "phxctl-state.json"
        self.phx_log = self.base / "phxctl-log.txt"
        self.phx_log.write_text("")

    def tearDown(self):
        self._tmp.cleanup()

    def run_tune(self, conf=None, dry_run=False, extra_args=None, extra_env=None):
        self.sandbox.sysctl(**self.OPTIN_KEYS)
        self.sandbox.conf.unlink(missing_ok=True)
        if conf is not None:
            self.sandbox.conf.write_text(conf)
        s = self.sandbox
        s.writes.write_text("")
        s.log.unlink(missing_ok=True)
        env = dict(
            s.env, FAKE_UID="0", PHX_TUNE_DRY_RUN="1" if dry_run else "0",
            PHX_TUNE_WAIT_MAX="2", PHX_TUNE_GUARD_S="0",
            PHX_TUNE_CONF=str(s.conf), PHX_TUNE_OFF=str(s.off),
            PHX_TUNE_MARK=str(s.mark), PHX_TUNE_LOG=str(s.log),
            PHX_TUNE_SDMA_OFF=str(self.sdma_off),
            PHX_TUNE_GFXOFF_OFF=str(self.gfxoff_off),
            PHX_TUNE_GFXOFF_PENDING=str(self.pending),
            PHX_TUNE_GFXOFF_SETTLE_S="0",
            PHX_TUNE_PHXCTL=str(self.phxctl),
            PHXCTL_STATE=str(self.phx_state), PHXCTL_LOG=str(self.phx_log),
            PHXCTL_PENDING=str(self.pending), FAKE_SLEEP_KILL="")
        if extra_env:
            env.update(extra_env)
        cmd = ["bash", str(power_base.KIT / "phx-power-tune.sh")] + list(extra_args or [])
        result = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
        log = s.log.read_text()
        self.assertEqual(result.stderr, "")
        return result, s.writes.read_text().splitlines(), log

    def test_default_opt_in_is_off_with_zero_behavior_change(self):
        result, writes, log = self.run_tune()
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, power_base.DEFAULT_WRITES)
        self.assertEqual(self.phx_log.read_text(), "")
        self.assertFalse(self.pending.exists())
        self.assertNotIn("debug.phx_gfxoff", "\n".join(writes))
        self.assertNotIn("opt-in requested", log)

    def test_dry_run_with_opt_in_writes_no_sysctl_mmio_or_marker(self):
        result, writes, log = self.run_tune(
            conf="PHX_SDMA_UNHALT=1\nPHX_GFXOFF=1\n", dry_run=True, extra_args=["--dry-run"])
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, [])
        self.assertEqual(self.phx_log.read_text(), "")
        self.assertFalse(self.pending.exists())
        self.assertIn("DRY_RUN: opt-in requested", log)
        self.assertIn("DRY_RUN: would write", log)
        self.assertIn("dry-run complete", log)

    def test_kill_switches_refuse_opt_in_without_writes_or_marker(self):
        for sw in (self.sdma_off, self.gfxoff_off):
            with self.subTest(switch=sw.name):
                sw.parent.mkdir(parents=True, exist_ok=True)
                sw.touch()
                try:
                    result, writes, log = self.run_tune(
                        conf="PHX_SDMA_UNHALT=1\nPHX_GFXOFF=0\n")
                    self.assertEqual(result.returncode, 0, log)
                    self.assertEqual(writes, power_base.DEFAULT_WRITES)
                    self.assertIn("kill switch present", log)
                    self.assertEqual(self.phx_log.read_text(), "")
                    self.assertFalse(self.pending.exists())
                finally:
                    sw.unlink(missing_ok=True)

    def test_existing_boot_loop_marker_refuses_and_is_not_cleared(self):
        self.pending.write_text("previous-boot\n")
        result, writes, log = self.run_tune(conf="PHX_SDMA_UNHALT=1\nPHX_GFXOFF=1\n")
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, power_base.DEFAULT_WRITES)
        self.assertIn("boot-loop marker", log)
        self.assertEqual(self.phx_log.read_text(), "")
        self.assertEqual(self.pending.read_text(), "previous-boot\n")

    def test_nonzero_fifth_fault_counter_skips_opt_in(self):
        self.sandbox.conf.write_text("PHX_SDMA_UNHALT=1\nPHX_GFXOFF=1\n")
        ready = dict(self.OPTIN_KEYS)
        ready["debug.phx_soft_resets"] = "1"
        self.sandbox.sysctl(**ready)
        s = self.sandbox
        s.writes.write_text("")
        s.log.unlink(missing_ok=True)
        env = dict(
            s.env, FAKE_UID="0", PHX_TUNE_DRY_RUN="0", PHX_TUNE_WAIT_MAX="2",
            PHX_TUNE_GUARD_S="0", PHX_TUNE_CONF=str(s.conf), PHX_TUNE_OFF=str(s.off),
            PHX_TUNE_MARK=str(s.mark), PHX_TUNE_LOG=str(s.log),
            PHX_TUNE_SDMA_OFF=str(self.sdma_off),
            PHX_TUNE_GFXOFF_OFF=str(self.gfxoff_off),
            PHX_TUNE_GFXOFF_PENDING=str(self.pending),
            PHX_TUNE_GFXOFF_SETTLE_S="0", PHX_TUNE_PHXCTL=str(self.phxctl),
            PHXCTL_STATE=str(self.phx_state), PHXCTL_LOG=str(self.phx_log),
            PHXCTL_PENDING=str(self.pending), FAKE_SLEEP_KILL="")
        result = subprocess.run(["bash", str(power_base.KIT / "phx-power-tune.sh")],
                                env=env, capture_output=True, text=True, timeout=30)
        writes = s.writes.read_text().splitlines()
        log = s.log.read_text()
        self.assertEqual(result.returncode, 0, log)
        self.assertIn("fault counter debug.phx_soft_resets=1", log)
        self.assertNotIn("debug.phx_gfxoff=1", writes)
        self.assertEqual(self.phx_log.read_text(), "")
        self.assertFalse(self.pending.exists())

    def test_cppc_epp_guard_refuses_below_96_unless_unsafe_flag(self):
        result, writes, log = self.run_tune(conf="CPPC_EPP=64\n")
        self.assertEqual(result.returncode, 0, log)
        self.assertIn("refusing CPPC_EPP=64", log)
        self.assertIn("debug.phx_cppc_epp=128", writes)
        self.assertNotIn("debug.phx_cppc_epp=64", writes)

        result, writes, log = self.run_tune(conf="CPPC_EPP=64\n", extra_args=["--unsafe-epp"])
        self.assertEqual(result.returncode, 0, log)
        self.assertIn("debug.phx_cppc_epp=64", writes)

    def test_positive_opt_in_unhalts_sdma_arms_gfxoff_and_clears_marker(self):
        result, writes, log = self.run_tune(
            conf="PHX_SDMA_UNHALT=1\nPHX_GFXOFF=1\n")
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, power_base.DEFAULT_WRITES +
                         ["debug.phx_gfxoff_ms=500", "debug.phx_gfxoff=1"])
        self.assertIn("SDMA0 unhalt OK", log)
        self.assertIn("GFXOFF/SDMA stable", log)
        self.assertIn("cleared", log)
        self.assertFalse(self.pending.exists())
        lines = [l for l in self.phx_log.read_text().splitlines() if l.strip()]
        self.assertTrue(lines)
        self.assertTrue(all("pending_exists=1" in l for l in lines), lines)
        state = json.loads(self.phx_state.read_text())
        self.assertEqual(state["0xf89a"] & 1, 0)
        self.assertNotEqual(state["0x127c"] & 0x10000000, 0)
        self.assertNotEqual(state["0x12bc"] & 2, 0)
        self.assertTrue(any("wreg 0xF89A" in l for l in lines), lines)

    def test_opt_in_unhalt_failure_restores_sdma_and_leaves_marker(self):
        result, writes, log = self.run_tune(
            conf="PHX_SDMA_UNHALT=1\nPHX_GFXOFF=1\n",
            extra_env={"PHXCTL_FAIL_WRITE": "0x127c"})
        self.assertEqual(result.returncode, 1, log)
        self.assertIn("SDMA0 unhalt write CNTL failed", log)
        self.assertIn("restored SDMA0 registers", log)
        self.assertIn("marker left", log)
        self.assertTrue(self.pending.exists())
        self.assertNotIn("debug.phx_gfxoff=1", writes)
        lines = [l for l in self.phx_log.read_text().splitlines() if l.strip()]
        self.assertTrue(all("pending_exists=1" in l for l in lines), lines)
        # Restore wrote F32 back with the halt bit set.
        restore_writes = [l for l in lines if l.startswith("wreg 0xF89A")]
        self.assertGreaterEqual(len(restore_writes), 2)
        self.assertIn("0x08084001", restore_writes[-1])


POISON = r'''#!/bin/bash
printf '%s %s\n' "$0" "$*" >> "$POISON_LOG"
exit 99
'''


class SoakAndVerifyScriptsTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def test_all_new_shell_scripts_parse(self):
        for script in [VERIFY_SH, SOAK_SH] + POWER_TUNE_SCRIPTS:
            with self.subTest(script=script.name):
                r = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)
        for plist in sorted((ROOT / "tools/launchd").glob("*.plist")):
            r = subprocess.run(["plutil", "-lint", str(plist)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = subprocess.run([sys.executable, "-B", "-c",
                            "compile(open(%r).read(), %r, 'exec')"
                            % (str(TRIAL_TOOL), str(TRIAL_TOOL))],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_soak_dry_run_is_offline_with_zero_live_calls(self):
        poison_bin = self.base / "poison-bin"
        poison_bin.mkdir()
        poison = poison_bin / "poison"
        poison.write_text(POISON)
        poison.chmod(0o755)
        for name in ("sysctl", "ioreg", "pgrep", "phxctl", "sleep", "sysctl"):
            link = poison_bin / name
            if not link.exists():
                link.symlink_to(poison)
        marker = self.base / "poison.log"
        env = dict(os.environ, POISON_LOG=str(marker),
                   PATH=str(poison_bin) + ":/usr/bin:/bin")
        for args in (["--dry-run"],
                     ["--dry-run", "--duration", "1800", "--idle-ms", "500",
                      "--sample-sec", "5", "--with-mix"]):
            with self.subTest(args=args):
                r = subprocess.run(["/bin/bash", str(SOAK_SH)] + args,
                                   env=env, capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn("DRY-RUN", r.stdout)
                self.assertIn("dry-run OK", r.stdout)
                if "--with-mix" in args:
                    self.assertIn("NVMTL_COMPUTE_WAVE_SIZE=32", r.stdout)
                    self.assertIn("RADV_PERFTEST=", r.stdout)
                self.assertFalse(marker.exists(), marker.read_text() if marker.exists() else "")
        # Bad arguments fail cleanly without touching anything.
        r = subprocess.run(["/bin/bash", str(SOAK_SH), "--dry-run", "--duration", "0"],
                           env=env, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(r.returncode, 0)
        self.assertFalse(marker.exists())
        r = subprocess.run(["/bin/bash", str(SOAK_SH), "--help"],
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0)
        self.assertIn("--with-mix", r.stdout)

    def test_verify_script_help_and_argument_validation(self):
        r = subprocess.run(["/bin/bash", str(VERIFY_SH), "--help"],
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0)
        self.assertIn("--test-nvram-rearm", r.stdout)
        self.assertIn("0x803", r.stdout)
        self.assertIn("0x843", r.stdout)
        r = subprocess.run(["/bin/bash", str(VERIFY_SH)],
                           capture_output=True, text=True, timeout=30)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--expect", r.stderr)
        r = subprocess.run(["/bin/bash", str(VERIFY_SH), "--expect", "0x123"],
                           capture_output=True, text=True, timeout=30)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("unsupported", r.stderr)

    def _make_verify_fakes(self, csr_bytes="%03%08%00%00", nvram_allow=True):
        bindir = self.base / "verify-bin"
        bindir.mkdir()
        state = self.base / "verify-state"
        state.mkdir()
        csrutil = bindir / "csrutil"
        csrutil.write_text(
            "#!/bin/bash\n"
            "if [ \"$1\" = \"status\" ]; then\n"
            "  if [ \"${FAKE_SIP_LEGACY:-0}\" = \"1\" ]; then\n"
            "    echo 'System Integrity Protection status: disabled.'\n"
            "  else\n"
            "    echo 'System Integrity Protection status: unknown (Custom Configuration).'\n"
            "    echo '    Kext Signing: disabled'\n"
            "    echo '    Filesystem Protections: disabled'\n"
            "    echo '    NVRAM Protections: enabled'\n"
            "  fi\n"
            "elif [ \"$1\" = \"authenticated-root\" ]; then\n"
            "  echo 'Authenticated Root status: disabled'\n"
            "else exit 2; fi\n")
        nvram = bindir / "nvram"
        nvram.write_text(
            "#!/bin/bash\n"
            "echo \"$*\" >> \"$STATE/nvram.log\"\n"
            "if [ \"$1\" = \"csr-active-config\" ]; then\n"
            "  printf 'csr-active-config\\t%s\\n' \"$CSR_BYTES\"\n"
            "  exit 0\n"
            "fi\n"
            "if [ \"$1\" = \"phxfb-boot\" ]; then\n"
            "  if [ -f \"$STATE/boot\" ]; then printf 'phxfb-boot\\t1\\n'; exit 0; fi\n"
            "  exit 1\n"
            "fi\n"
            "if [ \"$1\" = \"IONVRAM-FORCESYNCNOW-PROPERTY\" ]; then exit 1; fi\n"
            "if [ \"$1\" = \"-d\" ]; then rm -f \"$STATE/boot\" \"$STATE/force\"; exit 0; fi\n"
            "case \"$1\" in\n"
            "  phxfb-boot=1) if [ \"$ALLOW\" = \"1\" ]; then touch \"$STATE/boot\"; exit 0; fi; exit 36 ;;\n"
            "  IONVRAM-FORCESYNCNOW-PROPERTY=phxfb) if [ \"$ALLOW\" = \"1\" ]; then touch \"$STATE/force\"; exit 0; fi; exit 36 ;;\n"
            "esac\n"
            "exit 1\n")
        sysctl = bindir / "sysctl"
        sysctl.write_text(
            "#!/bin/bash\n"
            "if [ \"$1\" = \"-n\" ]; then\n"
            "  case \"$2\" in\n"
            "    debug.nmtrust_routed) echo 2 ;;\n"
            "    debug.nmtrust_elsewhere) echo 0 ;;\n"
            "    debug.phx_hang_kills|debug.phx_soft_resets|debug.phx_uma_vram_faults|debug.phxfb_zc_faults|debug.phx_pm_errors) echo 0 ;;\n"
            "    *) echo 0 ;;\n"
            "  esac\n"
            "  exit 0\n"
            "fi\n"
            "exit 1\n")
        ioreg = bindir / "ioreg"
        ioreg.write_text(
            "#!/bin/bash\n"
            "printf '+-o PhxBringup\\n  {\\n    \"phx-build\" = 36\\n"
            "    \"phx-vcn-arena-pool-bytes\" = 134217728\\n  }\\n'\n")
        kextstat = bindir / "kextstat"
        kextstat.write_text(
            "#!/bin/bash\necho '  153 0 0x0 0x0 com.luuumi.PhxAccel (0.3)'\n")
        ctl = bindir / "nullarc-ctl"
        ctl.write_text("#!/bin/bash\necho '{\"ok\": true, \"issues\": []}'\n")
        for p in (csrutil, nvram, sysctl, ioreg, kextstat, ctl):
            p.chmod(0o755)
        env = dict(os.environ,
                   PHX_VERIFY_CSRUTIL=str(csrutil),
                   PHX_VERIFY_NVRAM=str(nvram),
                   PHX_VERIFY_SYSCTL=str(sysctl),
                   PHX_VERIFY_IOREG=str(ioreg),
                   PHX_VERIFY_KEXTSTAT=str(kextstat),
                   PHX_VERIFY_NULLARC_CTL=str(ctl),
                   PHX_VERIFY_PYTHON=sys.executable,
                   STATE=str(state), CSR_BYTES=csr_bytes,
                   ALLOW="1" if nvram_allow else "0")
        return env, state

    def test_verify_script_read_only_checks_and_nvram_rearm_verdicts(self):
        env, state = self._make_verify_fakes(csr_bytes="%03%08%00%00", nvram_allow=True)
        r = subprocess.run(["/bin/bash", str(VERIFY_SH), "--expect", "0x803"],
                           env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("RESULT: PASS (0x803)", r.stdout)
        self.assertIn("PhxBringup phx-build = 36", r.stdout)
        self.assertIn("VCN arena pool bytes = 134217728", r.stdout)
        log = (state / "nvram.log").read_text()
        self.assertNotIn("phxfb-boot=1", log)          # read-only default

        r = subprocess.run(["/bin/bash", str(VERIFY_SH), "--expect", "0x803",
                            "--test-nvram-rearm"],
                           env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("VERDICT: 0x803 PASS", r.stdout)
        log = (state / "nvram.log").read_text()
        self.assertIn("phxfb-boot=1", log)
        self.assertIn("-d phxfb-boot", log)

        env["ALLOW"] = "0"
        env["CSR_BYTES"] = "%43%08%00%00"
        (state / "boot").unlink(missing_ok=True)
        (state / "force").unlink(missing_ok=True)
        r = subprocess.run(["/bin/bash", str(VERIFY_SH), "--expect", "0x843",
                            "--test-nvram-rearm"],
                           env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("VERDICT: NEEDS_0x843 (NVRAM write refused)", r.stdout)

    def test_verify_script_catches_wrong_csr_bytes_and_legacy_sip(self):
        env, _ = self._make_verify_fakes(csr_bytes="%7f%08%00%00", nvram_allow=True)
        env["FAKE_SIP_LEGACY"] = "1"
        r = subprocess.run(["/bin/bash", str(VERIFY_SH), "--expect", "0x803"],
                           env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("nvram csr-active-config = '7f080000' expected 03080000", r.stdout)
        self.assertIn("csrutil status: disabled (legacy)", r.stdout)

        r = subprocess.run(["/bin/bash", str(VERIFY_SH), "--expect", "0x87f"],
                           env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("RESULT: PASS (0x87f)", r.stdout)


SOAK_SYSCTL_FAKE = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
sf = Path(os.environ["SOAK_STATE"])
state = json.loads(sf.read_text()) if sf.exists() else {}
if not state:
    state = {
        "debug.phx_pm_errors": "0", "debug.phx_hang_kills": "0",
        "debug.phx_soft_resets": "0", "debug.phx_uma_vram_faults": "0",
        "debug.phxfb_zc_faults": "0", "debug.phx_cppc_epp": "128",
        "debug.phx_gfxoff_sdma_ok": "1", "debug.phx_gfxoff_errors": "0",
        "debug.phx_gfxoff_state": "0", "debug.phx_gfxoff_entries": "0",
        "debug.phx_gfxoff_wakes": "0", "debug.phx_gfxoff_reason": "0",
        "debug.phx_pm_socket_mw": "5000", "debug.phx_pm_apu_mw": "12000",
        "debug.phx_pm_gfxclk": "800", "debug.phx_pm_busy": "1",
        "debug.phx_pm_gfx_temp": "4200", "debug.phxfb_zc_flips": "10",
        "debug.phxfb_vbl_late_us_sum": "0", "debug.phx_gfxoff": "0",
        "debug.phx_gfxoff_ms": "500",
    }
args = sys.argv[1:]
if args[:1] == ["-w"]:
    for item in args[1:]:
        k, v = item.split("=", 1)
        state[k] = v
        if k == "debug.phx_gfxoff" and v == "1":
            state["debug.phx_gfxoff_state"] = "2"
        if k == "debug.phx_gfxoff" and v == "0":
            state["debug.phx_gfxoff_state"] = "0"
        with Path(os.environ["SOAK_WRITES"]).open("a") as fh:
            fh.write(item + "\n")
    sf.write_text(json.dumps(state))
    sys.exit(0)
if args[:1] == ["-n"] and len(args) == 2:
    name = args[1]
    if name == "debug.phx_gfxoff_entries" and state.get("debug.phx_gfxoff") == "1":
        state[name] = str(int(state.get(name, "0")) + 1)
        sf.write_text(json.dumps(state))
    if (name == "debug.phx_pm_errors" and os.environ.get("SOAK_TRIP_FAULT") == "1"
            and int(state.get("debug.phx_gfxoff_entries", "0")) >= 2):
        state[name] = "1"
        sf.write_text(json.dumps(state))
    print(state.get(name, "0"))
    sys.exit(0)
sys.exit(1)
'''


class SoakLiveMockTest(unittest.TestCase):
    """Live-mode soak harness against fake sysctl/pgrep/ioreg in a temp tree."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.bin = self.base / "bin"
        self.bin.mkdir()
        fake = self.base / "fake.py"
        fake.write_text(SOAK_SYSCTL_FAKE)
        fake.chmod(0o755)
        for name in ("sysctl",):
            (self.bin / name).symlink_to(fake)
        pgrep = self.bin / "pgrep"
        pgrep.write_text("#!/bin/bash\necho 4242\n")
        pgrep.chmod(0o755)
        ioreg = self.bin / "ioreg"
        ioreg.write_text(
            "#!/bin/bash\n"
            "printf '+-o PhxBringup\\n  {\\n    \"phx-build\" = 36\\n  }\\n'\n")
        ioreg.chmod(0o755)
        self.state = self.base / "state.json"
        self.writes = self.base / "writes.log"
        self.writes.write_text("")
        self.out = self.base / "out"

    def tearDown(self):
        self._tmp.cleanup()

    def env(self, **extra):
        env = dict(os.environ,
                   PHX_SOAK_SYSCTL_BIN=str(self.bin / "sysctl"),
                   PHX_SOAK_PGREP_BIN=str(self.bin / "pgrep"),
                   PHX_SOAK_IOREG_BIN=str(self.bin / "ioreg"),
                   PHX_SOAK_PYTHON_BIN=sys.executable,
                   PHX_SOAK_PHXCTL_BIN=str(self.base / "no-phxctl"),
                   PHX_SOAK_TUNE_CONF=str(self.base / "no-tune.conf"),
                   PHX_SOAK_METAL_BIN=str(self.base / "no-metal"),
                   PHX_SOAK_VCN_SCRIPT=str(self.base / "no-vcn"),
                   SOAK_STATE=str(self.state), SOAK_WRITES=str(self.writes))
        env.update(extra)
        return env

    def test_live_mock_soak_writes_csv_json_and_restores_gate(self):
        # The soak loop breaks as soon as wall-clock seconds since START_EPOCH reach
        # --duration. With --duration 1 a preflight/arming pass that straddles a second
        # boundary (common under nice -n 15) exits before the first sample row, leaving
        # only the CSV header. A 5s window keeps the same assertions deterministic.
        r = subprocess.run(
            ["/bin/bash", str(SOAK_SH), "--live", "--duration", "5",
             "--idle-ms", "500", "--sample-sec", "1", "--out-dir", str(self.out)],
            env=self.env(), capture_output=True, text=True, timeout=20)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        writes = self.writes.read_text().splitlines()
        self.assertIn("debug.phx_gfxoff_ms=500", writes)
        self.assertIn("debug.phx_gfxoff=1", writes)
        self.assertEqual(writes[-1], "debug.phx_gfxoff=0")
        csv_text = (self.out / "soak.csv").read_text()
        header = csv_text.splitlines()[0].split(",")
        for required in ("gfxoff_entries", "gfxoff_refusals", "gfxoff_errors",
                         "gfxoff_active", "socket_mw", "apu_mw", "gfxclk", "busy",
                         "gfx_temp", "zc_flips", "vbl_late_us", "windowserver_pid",
                         "phx_pm_errors", "phx_hang_kills", "phx_soft_resets",
                         "phx_uma_vram_faults", "phxfb_zc_faults"):
            self.assertIn(required, header)
        self.assertGreaterEqual(len(csv_text.splitlines()), 2)
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertTrue(summary["pass"], summary)
        self.assertEqual(summary["abort_reason"], "")
        self.assertGreater(summary["gfxoff"]["entries_delta"], 0)
        self.assertTrue(summary["windowserver_pid_stable"])

    def test_live_mock_fault_increment_aborts_restores_and_writes_failure_json(self):
        r = subprocess.run(
            ["/bin/bash", str(SOAK_SH), "--live", "--duration", "15",
             "--idle-ms", "500", "--sample-sec", "1", "--out-dir", str(self.out)],
            env=self.env(SOAK_TRIP_FAULT="1"), capture_output=True, text=True, timeout=30)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("ABORT", r.stderr + r.stdout)
        writes = self.writes.read_text().splitlines()
        self.assertEqual(writes[-1], "debug.phx_gfxoff=0")
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertFalse(summary["pass"])
        self.assertIn("debug.phx_pm_errors", summary["abort_reason"])
        self.assertFalse(summary["fault_counters"]["phx_pm_errors"]["all_zero"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
