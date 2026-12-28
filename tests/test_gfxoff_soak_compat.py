#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline unit tests for phx_gfxoff_soak.sh & verify-gfxoff-soak.sh CPPC_EPP=160 compatibility
and fail-closed soak guards (Wave 7B / P12-3 / Item 202).

100% offline: uses temporary mock binaries, state JSON, and temp config files only.
Zero live sysctl writes, zero MMIO, zero host mutations.
"""

from __future__ import annotations

import ast
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOAK_SH = ROOT / "tools/power/phx_gfxoff_soak.sh"
VERIFY_SH = ROOT / "tools/verify-gfxoff-soak.sh"

MOCK_SYSCTL = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

sf = Path(os.environ["MOCK_STATE"])
wf = Path(os.environ["MOCK_WRITES"])
state = json.loads(sf.read_text())
args = sys.argv[1:]
if args[:1] == ["-w"]:
    for item in args[1:]:
        k, v = item.split("=", 1)
        state[k] = v
        if k == "debug.phx_gfxoff" and v == "1":
            state["debug.phx_gfxoff_state"] = "2"
        if k == "debug.phx_gfxoff" and v == "0":
            state["debug.phx_gfxoff_state"] = "0"
        with wf.open("a") as fh:
            fh.write(item + "\n")
    sf.write_text(json.dumps(state))
    sys.exit(0)
if args[:1] == ["-n"] and len(args) == 2:
    name = args[1]
    if name == "debug.phx_gfxoff_entries" and state.get("debug.phx_gfxoff") == "1":
        state[name] = str(int(state.get(name, "0")) + 1)
        sf.write_text(json.dumps(state))
    trip = os.environ.get("MOCK_TRIP_FAULT", "")
    if trip and name == trip and int(state.get("debug.phx_gfxoff_entries", "0")) >= 1:
        state[name] = "1"
        sf.write_text(json.dumps(state))
    if name in state:
        print(state[name])
        sys.exit(0)
    sys.exit(1)
sys.exit(1)
'''


def _make_exec(path: Path, body: str) -> Path:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class GfxoffSoakCompatTest(unittest.TestCase):
    def _setup_mock(
        self,
        tmp: Path,
        overrides: dict[str, str] | None = None,
        conf_text: str | None = None,
        trip_fault: str = "",
    ):
        bdir = tmp / "bin"
        bdir.mkdir(parents=True, exist_ok=True)
        sysctl = _make_exec(bdir / "sysctl", "#!" + sys.executable + "\n" + MOCK_SYSCTL)
        pgrep = _make_exec(bdir / "pgrep", "#!/bin/bash\necho 4242\n")
        ioreg = _make_exec(
            bdir / "ioreg",
            '#!/bin/bash\nprintf \'+-o PhxBringup\\n  {\\n    "phx-build" = 36\\n  }\\n\'\n',
        )
        sleep = _make_exec(bdir / "sleep", "#!/bin/bash\nexit 0\n")

        state = {
            "debug.phx_pm_errors": "0",
            "debug.phx_hang_kills": "0",
            "debug.phx_soft_resets": "0",
            "debug.phx_uma_vram_faults": "0",
            "debug.phxfb_zc_faults": "0",
            "debug.phx_vcn_errors": "0",
            "debug.phxfb_hwcur_errors": "0",
            "debug.phx_cppc_epp": "160",
            "debug.phx_pm_stapm_cur_mw": "50",
            "debug.phx_pm_throttler": "0",
            "debug.phx_gfxoff_sdma_ok": "1",
            "debug.phx_gfxoff_errors": "0",
            "debug.phx_gfxoff_state": "0",
            "debug.phx_gfxoff_entries": "0",
            "debug.phx_gfxoff_wakes": "0",
            "debug.phx_gfxoff_reason": "0",
            "debug.phx_pm_socket_mw": "4800",
            "debug.phx_pm_apu_mw": "11500",
            "debug.phx_pm_gfxclk": "800",
            "debug.phx_pm_busy": "0",
            "debug.phx_pm_gfx_temp": "4100",
            "debug.phxfb_zc_flips": "10",
            "debug.phxfb_vbl_late_us_sum": "0",
            "debug.phx_gfxoff": "0",
            "debug.phx_gfxoff_ms": "500",
        }
        if overrides:
            state.update(overrides)
        sf = tmp / "state.json"
        wf = tmp / "writes.log"
        sf.write_text(json.dumps(state), encoding="utf-8")
        wf.write_text("", encoding="utf-8")

        conf = tmp / "local.nullarc.phx-power-tune.conf"
        if conf_text is not None:
            conf.write_text(conf_text, encoding="utf-8")

        env = dict(
            os.environ,
            PHX_SOAK_SYSCTL_BIN=str(sysctl),
            PHX_SOAK_PGREP_BIN=str(pgrep),
            PHX_SOAK_IOREG_BIN=str(ioreg),
            PHX_SOAK_SLEEP_BIN=str(sleep),
            PHX_SOAK_PYTHON_BIN=sys.executable,
            PHX_SOAK_PHXCTL_BIN=str(tmp / "no-phxctl"),
            PHX_SOAK_TUNE_CONF=str(conf),
            PHX_SOAK_METAL_BIN=str(tmp / "no-metal"),
            PHX_SOAK_VCN_SCRIPT=str(tmp / "no-vcn"),
            PHX_VERIFY_SYSCTL_BIN=str(sysctl),
            PHX_VERIFY_PGREP_BIN=str(pgrep),
            PHX_VERIFY_IOREG_BIN=str(ioreg),
            PHX_VERIFY_SLEEP_BIN=str(sleep),
            PHX_VERIFY_PYTHON_BIN=sys.executable,
            PHX_VERIFY_KILL_SWITCH=str(tmp / "no-kill"),
            PHX_VERIFY_PENDING_MARK=str(tmp / "no-pending"),
            MOCK_STATE=str(sf),
            MOCK_WRITES=str(wf),
            MOCK_TRIP_FAULT=trip_fault,
        )
        return env, wf, conf

    def test_builtin_self_test_passes(self):
        r = subprocess.run(
            ["/bin/bash", str(SOAK_SH), "--self-test"],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("self-test OK", r.stdout)

    def test_soak_accepts_golden_epp_160_and_128_and_conf_value(self):
        cases = [
            ("epp160_no_conf", "160", None),
            ("epp128_no_conf", "128", None),
            ("epp160_with_conf160", "160", "CPPC_EPP=160 # ThinkBook golden\n"),
            ("epp128_with_conf160", "128", "CPPC_EPP=160\n"),
            ("epp144_matches_conf", "144", "CPPC_EPP=144\n"),
        ]
        for label, epp, conf_text in cases:
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    out = tmp / "out"
                    env, wf, _ = self._setup_mock(
                        tmp, overrides={"debug.phx_cppc_epp": epp}, conf_text=conf_text
                    )
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(SOAK_SH),
                            "--live",
                            "--duration",
                            "2",
                            "--sample-sec",
                            "1",
                            "--out-dir",
                            str(out),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    writes = wf.read_text().splitlines()
                    self.assertIn("debug.phx_gfxoff=1", writes)
                    self.assertEqual(writes[-1], "debug.phx_gfxoff=0")
                    summary = json.loads((out / "summary.json").read_text())
                    self.assertTrue(summary["pass"], summary)
                    self.assertEqual(summary["config"]["cppc_epp"], int(epp))

    def test_soak_rejects_unsafe_epp_64_and_bad_conf_and_stapm_cliff(self):
        bad_cases = [
            ("epp64", {"debug.phx_cppc_epp": "64"}, "CPPC_EPP=160\n", "unsafe"),
            ("epp95", {"debug.phx_cppc_epp": "95"}, None, "unsafe"),
            ("epp256", {"debug.phx_cppc_epp": "256"}, None, "unsafe"),
            ("conf_epp64", {"debug.phx_cppc_epp": "160"}, "CPPC_EPP=64\n", "unsafe CPPC_EPP='64'"),
            ("stapm_cliff_20w", {"debug.phx_pm_stapm_cur_mw": "20"}, "CPPC_EPP=160\n", "STAPM cliff"),
            ("throttler_active", {"debug.phx_pm_throttler": "1"}, "CPPC_EPP=160\n", "phx_pm_throttler=1"),
        ]
        for label, overrides, conf_text, expect_err in bad_cases:
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    out = tmp / "out"
                    env, wf, _ = self._setup_mock(tmp, overrides=overrides, conf_text=conf_text)
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(SOAK_SH),
                            "--live",
                            "--duration",
                            "2",
                            "--sample-sec",
                            "1",
                            "--out-dir",
                            str(out),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertNotEqual(r.returncode, 0, f"{label} unexpectedly passed")
                    self.assertIn(expect_err, r.stderr)
                    self.assertEqual(wf.read_text(), "", f"{label} must fail closed before writes")

    def test_soak_expect_epp_flag_validation(self):
        r = subprocess.run(
            ["/bin/bash", str(SOAK_SH), "--dry-run", "--expect-epp", "64"],
            capture_output=True,
            text=True,
            timeout=15,
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("--expect-epp", r.stderr)

    def test_soak_aborts_on_all_7_fault_counters(self):
        all_7 = (
            "debug.phx_pm_errors",
            "debug.phx_hang_kills",
            "debug.phx_soft_resets",
            "debug.phx_uma_vram_faults",
            "debug.phxfb_zc_faults",
            "debug.phx_vcn_errors",
            "debug.phxfb_hwcur_errors",
        )
        for counter in all_7:
            with self.subTest(counter=counter):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    out = tmp / "out"
                    env, wf, _ = self._setup_mock(
                        tmp, conf_text="CPPC_EPP=160\n", trip_fault=counter
                    )
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(SOAK_SH),
                            "--live",
                            "--duration",
                            "10",
                            "--sample-sec",
                            "1",
                            "--out-dir",
                            str(out),
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertNotEqual(r.returncode, 0, f"{counter} fault did not abort")
                    writes = wf.read_text().splitlines()
                    self.assertTrue(writes and writes[-1] == "debug.phx_gfxoff=0", writes)
                    summary = json.loads((out / "summary.json").read_text())
                    self.assertFalse(summary["pass"])
                    self.assertIn(counter, summary["abort_reason"])

    def test_verify_soak_accepts_epp160_and_rejects_epp64_and_stapm_cliff(self):
        # EPP=160 passes
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            out = tmp / "out"
            env, wf, _ = self._setup_mock(tmp, overrides={"debug.phx_cppc_epp": "160"})
            r = subprocess.run(
                [
                    "/bin/bash",
                    str(VERIFY_SH),
                    "--live",
                    "--baseline-sec",
                    "0",
                    "--idle-sec",
                    "2",
                    "--sample-sec",
                    "1",
                    "--out-dir",
                    str(out),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(wf.read_text().splitlines()[-1], "debug.phx_gfxoff=0")

        # EPP=64 and STAPM cliff fail closed
        for label, overrides in (
            ("epp64", {"debug.phx_cppc_epp": "64"}),
            ("stapm_20w", {"debug.phx_pm_stapm_cur_mw": "20"}),
        ):
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    env, wf, _ = self._setup_mock(tmp, overrides=overrides)
                    r = subprocess.run(
                        [
                            "/bin/bash",
                            str(VERIFY_SH),
                            "--live",
                            "--baseline-sec",
                            "0",
                            "--idle-sec",
                            "2",
                        ],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=20,
                    )
                    self.assertNotEqual(r.returncode, 0)
                    self.assertEqual(wf.read_text(), "")


POISON_CMD = '''#!/bin/bash
printf '%s\\n' "$0 $*" >> "${POISON_LOG:?}"
exit 99
'''


def _write_mix_standin(path: Path, tag: str, rc: int = 0) -> Path:
    """Harmless METAL/VCN stand-in: logs args/env and never touches hardware."""
    body = f'''#!/bin/bash
printf '%s|%s|%s|%s\\n' '{tag}' "$*" "${{NVMTL_COMPUTE_WAVE_SIZE:-}}" "${{RADV_PERFTEST:-}}" >> "${{STANDIN_LOG:?}}"
echo '{tag} invoked: $*'
exit {rc}
'''
    return _make_exec(path, body)


class SoakOfflineBoundaryTest(unittest.TestCase):
    """Prove the offline --live soak entry points are isolated by harmless mocks.

    The real script is not modified; these tests use only fake commands and
    temporary state. They check missing-injection refusal, accidental PATH
    fallback detection, and the normal mock simulation pass.
    """

    _setup_mock = GfxoffSoakCompatTest._setup_mock

    def _poison_bin(self, tmp: Path):
        bdir = tmp / "poison-bin"
        bdir.mkdir(parents=True, exist_ok=True)
        for name in ("sysctl", "pgrep", "ioreg", "sleep", "phxctl"):
            _make_exec(bdir / name, POISON_CMD)
        log = tmp / "poison.log"
        return bdir, log

    def test_live_missing_injected_fake_env_fails_closed_without_writes(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            poison_bin, poison_log = self._poison_bin(tmp)
            out = tmp / "out"
            env = {
                k: v for k, v in os.environ.items()
                if not k.startswith(("PHX_SOAK_", "PHX_VERIFY_", "SOAK_", "MOCK_"))
            }
            env["PATH"] = f"{poison_bin}:/usr/bin:/bin"
            env["POISON_LOG"] = str(poison_log)
            # No PHX_SOAK_* injection / authorization: the script falls back to
            # PATH commands, which are harmless poison fixtures in this test.
            r = subprocess.run(
                [
                    "/bin/bash",
                    str(SOAK_SH),
                    "--live",
                    "--duration",
                    "2",
                    "--sample-sec",
                    "1",
                    "--out-dir",
                    str(out),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("PREFLIGHT FAIL", r.stderr)
            self.assertFalse(out.exists(), "preflight failure must not create output artifacts")
            self.assertTrue(poison_log.exists(), "poison fixture was not the invoked command")
            lines = poison_log.read_text().splitlines()
            self.assertTrue(lines)
            # Only read-only preflight probes may happen; no sysctl write/arming.
            for line in lines:
                self.assertIn(" -n ", line)
                self.assertNotIn(" -w ", line)
                self.assertNotIn("debug.phx_gfxoff=", line)
            self.assertFalse((tmp / "writes.log").exists())

    def test_live_missing_fake_binary_path_fails_closed(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            poison_bin, poison_log = self._poison_bin(tmp)
            out = tmp / "out"
            env = {
                k: v for k, v in os.environ.items()
                if not k.startswith(("PHX_SOAK_", "PHX_VERIFY_", "SOAK_", "MOCK_"))
            }
            env["PATH"] = f"{poison_bin}:/usr/bin:/bin"
            env["POISON_LOG"] = str(poison_log)
            env["PHX_SOAK_SYSCTL_BIN"] = str(tmp / "missing-sysctl")
            r = subprocess.run(
                [
                    "/bin/bash",
                    str(SOAK_SH),
                    "--live",
                    "--duration",
                    "2",
                    "--sample-sec",
                    "1",
                    "--out-dir",
                    str(out),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("required command not found", r.stderr)
            self.assertFalse(out.exists())
            self.assertFalse(poison_log.exists(), "missing injected binary must not fall back to PATH")

    def test_live_mock_simulation_passes_with_poison_path_untouched(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            poison_bin, poison_log = self._poison_bin(tmp)
            out = tmp / "out"
            env, wf, _ = self._setup_mock(tmp, conf_text="CPPC_EPP=160\n")
            env = dict(env)
            env["PATH"] = f"{poison_bin}:/usr/bin:/bin"
            env["POISON_LOG"] = str(poison_log)
            r = subprocess.run(
                [
                    "/bin/bash",
                    str(SOAK_SH),
                    "--live",
                    "--duration",
                    "2",
                    "--sample-sec",
                    "1",
                    "--out-dir",
                    str(out),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertFalse(poison_log.exists(), "mock run unexpectedly invoked PATH fallback commands")
            writes = wf.read_text().splitlines()
            self.assertIn("debug.phx_gfxoff=1", writes)
            self.assertEqual(writes[-1], "debug.phx_gfxoff=0")
            summary = json.loads((out / "summary.json").read_text())
            self.assertTrue(summary["pass"], summary)

    def test_self_test_is_isolated_from_ambient_commands(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            poison_bin, poison_log = self._poison_bin(tmp)
            env = {
                k: v for k, v in os.environ.items()
                if not k.startswith(("PHX_SOAK_", "PHX_VERIFY_", "SOAK_", "MOCK_"))
            }
            env["PATH"] = f"{poison_bin}:{Path(sys.executable).parent}:/usr/bin:/bin"
            env["POISON_LOG"] = str(poison_log)
            env["PHX_SOAK_PYTHON_BIN"] = sys.executable
            env["PHX_SOAK_SYSCTL_BIN"] = str(poison_bin / "sysctl")
            env["PHX_SOAK_PGREP_BIN"] = str(poison_bin / "pgrep")
            env["PHX_SOAK_IOREG_BIN"] = str(poison_bin / "ioreg")
            env["PHX_SOAK_SLEEP_BIN"] = str(poison_bin / "sleep")
            env["PHX_SOAK_PHXCTL_BIN"] = str(poison_bin / "phxctl")
            env["PHX_SOAK_METAL_BIN"] = str(poison_bin / "phxctl")
            env["PHX_SOAK_VCN_SCRIPT"] = str(poison_bin / "phxctl")
            r = subprocess.run(
                ["/bin/bash", str(SOAK_SH), "--self-test"],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("self-test OK", r.stdout)
            self.assertFalse(poison_log.exists(), "self-test must use internal mocks, not PATH/ambient commands")

    def test_mix_missing_injection_fails_closed_without_writes(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            # Copy the real script into a temp root so its default
            # $ROOT/build/ai/phx_mtl_audit and $ROOT/tools/vcn/vcn_media_e2e.sh
            # do not exist; leaving both PHX_SOAK_* mix paths unset must fail closed.
            copied = tmp / "copy" / "tools" / "power" / "phx_gfxoff_soak.sh"
            copied.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(SOAK_SH, copied)
            poison_bin, poison_log = self._poison_bin(tmp)
            out = tmp / "out"
            env, wf, _ = self._setup_mock(tmp, conf_text="CPPC_EPP=160\n")
            env = dict(env)
            env.pop("PHX_SOAK_METAL_BIN", None)
            env.pop("PHX_SOAK_VCN_SCRIPT", None)
            env["PATH"] = f"{poison_bin}:/usr/bin:/bin"
            env["POISON_LOG"] = str(poison_log)
            r = subprocess.run(
                ["/bin/bash", str(copied), "--live", "--with-mix", "--duration", "2",
                 "--sample-sec", "1", "--out-dir", str(out)],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("--with-mix requires executable", r.stderr)
            self.assertFalse(out.exists(), "preflight failure must not create output artifacts")
            self.assertEqual(wf.read_text(), "", "preflight failure must not write sysctls")
            self.assertFalse(poison_log.exists(), "missing injection must not fall back to PATH commands")

    def test_offline_ci_live_invocations_use_mock_env_statically(self):
        # Static trace: every direct --live subprocess invocation in the offline
        # gfxoff test entry points passes an explicit injected env, never os.environ.
        files = [
            ROOT / "tests/test_gfxoff_soak_compat.py",
            ROOT / "tests/test_sip_and_gfxoff_soak.py",
            ROOT / "tests/test_p12_sdma6_gfxoff_soak.py",
            ROOT / "tests/test_gfxoff_sdma0_shell.py",
        ]
        for path in files:
            src = path.read_text(encoding="utf-8")
            tree = ast.parse(src, filename=str(path))
            live_runs = 0
            for node in ast.walk(tree):
                if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                        and node.func.attr == "run"):
                    continue
                seg = ast.get_source_segment(src, node) or ""
                if "--live" not in seg:
                    continue
                live_runs += 1
                kw = {k.arg: k.value for k in node.keywords if k.arg}
                self.assertIn("env", kw, f"{path}: --live call without env at line {node.lineno}")
                self.assertNotIsInstance(kw["env"], ast.Constant)
                env_seg = ast.get_source_segment(src, kw["env"]) or ""
                self.assertNotEqual(env_seg.strip(), "os.environ",
                                    f"{path}: --live call passes raw os.environ at line {node.lineno}")
            if path.name in ("test_gfxoff_soak_compat.py", "test_sip_and_gfxoff_soak.py"):
                self.assertGreater(live_runs, 0, f"{path}: expected mocked --live invocations")
            elif path.name == "test_p12_sdma6_gfxoff_soak.py":
                self.assertIn('"--live"', src)
                self.assertIn("env=env", src)
            self.assertIn("PHX_", src)
        sh = (ROOT / "tools/power/phx_gfxoff_soak.sh").read_text(encoding="utf-8")
        for tok in (
            "PHX_SOAK_SYSCTL_BIN=str(sysctl)",
            "PHX_SOAK_PGREP_BIN=str(pgrep)",
            "PHX_SOAK_IOREG_BIN=str(ioreg)",
            "PHX_SOAK_SLEEP_BIN=str(sleep)",
            "PHX_SOAK_PHXCTL_BIN=str(cdir / \"no-phxctl\")",
            "PHX_SOAK_TUNE_CONF=str(conf)",
            "MOCK_STATE",
            "MOCK_WRITES",
        ):
            self.assertIn(tok, sh)
        session_env = (ROOT / "tests/test_sip_and_gfxoff_soak.py").read_text(encoding="utf-8")
        for tok in ("PHX_SOAK_TUNE_CONF", "PHX_SOAK_METAL_BIN", "PHX_SOAK_VCN_SCRIPT"):
            self.assertIn(tok, session_env)
        p12 = (ROOT / "tests/test_p12_sdma6_gfxoff_soak.py").read_text(encoding="utf-8")
        for tok in ("PHX_SOAK_TUNE_CONF", "PHX_SOAK_METAL_BIN", "PHX_SOAK_VCN_SCRIPT"):
            self.assertIn(tok, p12)
        compat = (ROOT / "tests/test_gfxoff_soak_compat.py").read_text(encoding="utf-8")
        for tok in ("PHX_SOAK_METAL_BIN", "PHX_SOAK_VCN_SCRIPT", "STANDIN_LOG"):
            self.assertIn(tok, compat)


if __name__ == "__main__":
    unittest.main(verbosity=2)
