#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline tests for tools/launchd/phx-vcn.sh (Wave 7C / P12-2b / Item 208).

Validates the controlled `debug.phx_vcn_gpuvm=1` opt-in path:
  1. `--self-test` passes (default OFF, opt-in ON with guards, fail-closed on faults/kill switch).
  2. A full DRY-RUN with mock sysctl/ioreg/pgrep/sleep/shasum binaries:
       - default (no opt-in) keeps debug.phx_vcn_gpuvm=0 and never writes it to 1;
       - the flag file / PHX_VCN_GPUVMB=1 opts in only when build 36, the sysctl, and all 7 fault
         counters (+ debug.phx_vcn_gpuvm_faults) are clean;
       - any non-zero fault, a missing sysctl, or the kill switch fails closed to 0 while standard
         VCN bring-up (debug.phx_vcn_vt=1) still completes.

100% offline: temporary mock binaries, temp marker/log/switch paths, PHX_VCN_DRY_RUN=1.
Zero live sysctl writes, zero IOKit calls, zero host mutations.
"""

from __future__ import annotations

import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/launchd/phx-vcn.sh"

FAULT_SYSCTLS = (
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_vcn_errors",
    "debug.phx_vcn_resets",
)

# A mock sysctl: reads come from $MOCK_STATE; -w appends to $MOCK_WRITES and updates state.
MOCK_SYSCTL = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
sf = Path(os.environ["MOCK_STATE"])
wf = Path(os.environ["MOCK_WRITES"])
state = json.loads(sf.read_text())
args = sys.argv[1:]
if args[:1] == ["-w"]:
    for item in args[1:]:
        key, value = item.split("=", 1)
        if key not in state:
            sys.stderr.write("sysctl: unknown oid\n")
            sys.exit(1)
        state[key] = value
        with wf.open("a") as fh:
            fh.write(item + "\n")
    sf.write_text(json.dumps(state))
    sys.exit(0)
if args[:1] == ["-n"] and len(args) == 2:
    key = args[1]
    if key in state and state[key] is not None:
        print(state[key])
        sys.exit(0)
    sys.exit(1)
sys.exit(1)
'''


def _make_exec(path: Path, body: str) -> Path:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class PhxVcnLaunchdGpuvmTest(unittest.TestCase):
    def _setup(self, tmp: Path, *, build: str = "36", gpuvm_present: bool = True,
               backing: str = '"uma-wb-chunk"', pool: str = "134217728",
               overrides: dict | None = None):
        bdir = tmp / "bin"
        bdir.mkdir(parents=True, exist_ok=True)
        sysctl = _make_exec(bdir / "sysctl", "#!" + sys.executable + "\n" + MOCK_SYSCTL)
        pgrep = _make_exec(bdir / "pgrep", "#!/bin/bash\necho 4242\n")
        ioreg = _make_exec(
            bdir / "ioreg",
            "#!/bin/bash\n"
            'printf \'+-o PhxBringup\\n  {\\n    "phx-build" = %s\\n'
            '    "phx-vcn-fw-loaded" = Yes\\n'
            '    "phx-vcn-arena-backing" = %s\\n'
            '    "phx-vcn-arena-pool-bytes" = %s\\n  }\\n\'\n'
            % (build, backing, pool),
        )
        shasum = _make_exec(
            bdir / "shasum",
            "#!/bin/bash\n"
            "echo '5633a5212d41e1f3932c1e7e630b1f2c8c4d27bc53ce8149c3be75d1d832053c  x'\n",
        )
        sleep = _make_exec(bdir / "sleep", "#!/bin/bash\nexit 0\n")
        stage = _make_exec(bdir / "phx-vcnstage", "#!/bin/bash\nexit 0\n")

        state = {key: "0" for key in FAULT_SYSCTLS}
        state["debug.phx_vcn_gpuvm_faults"] = "0"
        state["debug.phx_vcn_vt"] = "0"
        state["debug.phx_vcn_powerdown_mode"] = "0"
        state["debug.phx_vcn_arena_source"] = "1"
        if gpuvm_present:
            state["debug.phx_vcn_gpuvm"] = "0"
        if overrides:
            state.update(overrides)
        sf = tmp / "state.json"
        wf = tmp / "writes.log"
        sf.write_text(json.dumps(state), encoding="utf-8")
        wf.write_text("", encoding="utf-8")

        fw = tmp / "vcn_4_0_2.bin"
        fw.write_bytes(b"fw")

        env = dict(
            os.environ,
            # Real writes against the mock sysctl (a temp state file), so the test can assert the
            # exact sysctl -w lines the script issues. No host sysctl/IOKit is ever touched.
            PHX_VCN_DRY_RUN="0",
            PHX_VCN_SYSCTL_BIN=str(sysctl),
            PHX_VCN_IOREG_BIN=str(ioreg),
            PHX_VCN_PGREP_BIN=str(pgrep),
            PHX_VCN_SHASUM_BIN=str(shasum),
            PHX_VCN_SLEEP_BIN=str(sleep),
            PHX_VCN_SYNC_BIN="/bin/true",
            PHX_VCN_LOG=str(tmp / "phx-vcn.log"),
            PHX_VCN_MARK=str(tmp / "phx-vcn.pending"),
            PHX_VCN_PHXBOOT_MARK=str(tmp / "no-phxboot.pending"),
            PHX_VCN_V2_GATE=str(tmp / "no-gate.conf"),
            PHX_VCN_STAGE_BIN=str(stage),
            PHX_VCN_FW_PATH=str(fw),
            PHX_VCN_OFF=str(tmp / "no-kill"),
            PHX_VCN_GPUVMB_SWITCH=str(tmp / "no-gpuvm-off"),
            PHX_VCN_GPUVMB_ON_SWITCH=str(tmp / "no-gpuvm-on"),
            MOCK_STATE=str(sf),
            MOCK_WRITES=str(wf),
        )
        env.pop("PHX_VCN_GPUVMB", None)
        return env, sf, wf

    def _run(self, env, *args):
        return subprocess.run(["/bin/bash", str(SCRIPT), *args], env=env,
                              capture_output=True, text=True, timeout=60)

    def _gpuvm_write(self, wf: Path) -> str:
        for line in wf.read_text().splitlines():
            if line.startswith("debug.phx_vcn_gpuvm="):
                return line.split("=", 1)[1]
        return ""

    def _vt_write(self, wf: Path) -> str:
        for line in wf.read_text().splitlines():
            if line.startswith("debug.phx_vcn_vt="):
                return line.split("=", 1)[1]
        return ""

    def test_self_test_passes(self):
        res = subprocess.run(["/bin/bash", str(SCRIPT), "--self-test"],
                             capture_output=True, text=True, timeout=30)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("--self-test: OK", res.stdout)

    def test_default_ioreg_bin_is_usr_sbin_not_usr_bin(self):
        # Regression: macOS ships ioreg at /usr/sbin/ioreg; the old /usr/bin/ioreg
        # default silently returned empty PhxBringup properties and broke GPUVM opt-in.
        src = SCRIPT.read_text(encoding="utf-8")
        self.assertNotIn("/usr/bin/ioreg", src)
        self.assertIn("/usr/sbin/ioreg", src)
        env = dict(os.environ)
        env.pop("PHX_VCN_IOREG_BIN", None)
        res = subprocess.run(["/bin/bash", str(SCRIPT), "--self-test"], env=env,
                             capture_output=True, text=True, timeout=30)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("phx-vcn --self-test: ioreg=/usr/sbin/ioreg", res.stdout)
        if sys.platform == "darwin":
            self.assertTrue(os.access("/usr/sbin/ioreg", os.X_OK))
            self.assertFalse(os.path.exists("/usr/bin/ioreg"))

    def test_nonexistent_ioreg_override_fails_clearly(self):
        bad = "/nonexistent/nullarc-ioreg"
        env = dict(os.environ, PHX_VCN_IOREG_BIN=bad)
        res = subprocess.run(["/bin/bash", str(SCRIPT), "--self-test"], env=env,
                             capture_output=True, text=True, timeout=30)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("IOREG_BIN not executable", res.stderr)
        self.assertIn(bad, res.stderr)

    def test_nonexistent_ioreg_override_warns_and_refuses_gpuvm(self):
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(Path(td))
            bad = "/nonexistent/nullarc-ioreg"
            env["PHX_VCN_IOREG_BIN"] = bad
            env["PHX_VCN_GPUVMB"] = "1"
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn(f"WARN: ioreg binary not executable: {bad}", res.stderr)
            self.assertIn(
                "VCN GPUVM opt-in refused (fail-closed): kernel build unknown (need 36)",
                res.stdout,
            )
            self.assertEqual(self._gpuvm_write(wf), "")

    def test_default_off_never_writes_gpuvm_one(self):
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(Path(td))
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(self._gpuvm_write(wf), "")
            state = json.loads(sf.read_text())
            self.assertEqual(state["debug.phx_vcn_gpuvm"], "0")
            # Standard bring-up still completes.
            self.assertEqual(self._vt_write(wf), "1")
            self.assertIn("gpuvm=0", res.stdout)

    def test_flag_file_opts_in_when_guards_pass(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, sf, wf = self._setup(tmp)
            (tmp / "gpuvm-on").touch()
            env["PHX_VCN_GPUVMB_ON_SWITCH"] = str(tmp / "gpuvm-on")
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(self._gpuvm_write(wf), "1")
            state = json.loads(sf.read_text())
            self.assertEqual(state["debug.phx_vcn_gpuvm"], "1")
            self.assertIn("VCN GPUVM opt-in accepted", res.stdout)
            self.assertEqual(self._vt_write(wf), "1")

    def test_env_opt_in_when_guards_pass(self):
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(Path(td))
            env["PHX_VCN_GPUVMB"] = "1"
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(self._gpuvm_write(wf), "1")
            self.assertEqual(self._vt_write(wf), "1")

    def test_each_fault_counter_fails_closed(self):
        # The pre-flight health gate already skips standard bring-up on five of the counters; the
        # GPUVM readiness guard is the additional gate for the remaining ones (pm_errors,
        # soft_resets) and debug.phx_vcn_gpuvm_faults. Both paths must leave debug.phx_vcn_gpuvm
        # untouched (never 1).
        preflight = {
            "debug.phx_hang_kills",
            "debug.phx_uma_vram_faults",
            "debug.phxfb_zc_faults",
            "debug.phx_vcn_errors",
            "debug.phx_vcn_resets",
        }
        for counter in FAULT_SYSCTLS + ("debug.phx_vcn_gpuvm_faults",):
            with self.subTest(counter=counter):
                with tempfile.TemporaryDirectory() as td:
                    tmp = Path(td)
                    env, sf, wf = self._setup(tmp, overrides={counter: "1"})
                    env["PHX_VCN_GPUVMB"] = "1"
                    res = self._run(env)
                    self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                    self.assertEqual(self._gpuvm_write(wf), "")
                    state = json.loads(sf.read_text())
                    self.assertEqual(state["debug.phx_vcn_gpuvm"], "0")
                    if counter in preflight:
                        # Step 5 refuses the whole bring-up before the GPUVM decision.
                        self.assertIn("non-zero pre-existing faults", res.stdout)
                        self.assertEqual(self._vt_write(wf), "")
                    else:
                        self.assertIn("opt-in refused (fail-closed)", res.stdout)
                        # VCN bring-up still completes: the guard only gates the dynamic mode.
                        self.assertEqual(self._vt_write(wf), "1")

    def test_kill_switch_overrides_opt_in(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, sf, wf = self._setup(tmp)
            (tmp / "gpuvm-on").touch()
            (tmp / "gpuvm-off").touch()
            env["PHX_VCN_GPUVMB_ON_SWITCH"] = str(tmp / "gpuvm-on")
            env["PHX_VCN_GPUVMB_SWITCH"] = str(tmp / "gpuvm-off")
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(self._gpuvm_write(wf), "")
            self.assertIn("kill switch present", res.stdout)
            self.assertEqual(self._vt_write(wf), "1")

    def test_missing_sysctl_or_wrong_build_fails_closed(self):
        # Older kernel without debug.phx_vcn_gpuvm.
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(Path(td), gpuvm_present=False)
            env["PHX_VCN_GPUVMB"] = "1"
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(self._gpuvm_write(wf), "")
            self.assertIn("debug.phx_vcn_gpuvm absent", res.stdout)
        # Kernel build 37: the startup contract refuses it; the opt-in must too.
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(Path(td), build="37")
            env["PHX_VCN_GPUVMB"] = "1"
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(self._gpuvm_write(wf), "")
            self.assertIn("opt-in refused (fail-closed)", res.stdout)

    def test_global_kill_switch_still_short_circuits(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, sf, wf = self._setup(tmp)
            (tmp / "vcn-off").touch()
            env["PHX_VCN_OFF"] = str(tmp / "vcn-off")
            env["PHX_VCN_GPUVMB"] = "1"
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertEqual(wf.read_text(), "")

    def test_quoted_uma_backing_no_spurious_warn_and_vcn_ok_contract(self):
        # Regression (Item 220 / KI-12): ioreg prints string properties wrapped in
        # double quotes. The old case matcher compared `"uma-wb-chunk"` against
        # `uma-*`, emitting a false "high-UMA arena unavailable" WARN even though
        # backing=uma-wb-chunk and pool=134217728 are the expected 128 MiB slice.
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(Path(td))
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertNotIn("WARN: high-UMA arena unavailable", res.stdout)
            self.assertNotIn("WARN: high-UMA arena degraded", res.stdout)
            self.assertNotIn("arena pool was already initialized", res.stdout)
            self.assertNotIn('backing="uma-wb-chunk"', res.stdout)
            ok_lines = [ln for ln in res.stdout.splitlines() if "VCN OK:" in ln]
            self.assertEqual(len(ok_lines), 1, res.stdout)
            line = ok_lines[0]
            self.assertIn(
                "VCN OK: gate=1 powerdown_mode=0 fw_loaded=Yes arena_source=1 "
                "gpuvm=0 backing=uma-wb-chunk pool=134217728 ws=4242",
                line,
            )

    def test_real_bar0_fallback_still_warns(self):
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(
                Path(td), backing='"bar0"', pool="60817408"
            )
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn(
                "WARN: high-UMA arena unavailable; kernel fell back to bar0 "
                "pool=60817408 (graceful 58 MiB BAR0)",
                res.stdout,
            )
            ok_lines = [ln for ln in res.stdout.splitlines() if "VCN OK:" in ln]
            self.assertEqual(len(ok_lines), 1, res.stdout)
            self.assertIn("backing=bar0", ok_lines[0])
            self.assertIn("pool=60817408", ok_lines[0])

    def test_unquoted_bar0_and_degraded_uma_pool_still_warn(self):
        # Real fallback with a bare (unquoted) value must still match the fallback arm.
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(Path(td), backing="bar0", pool="60817408")
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("WARN: high-UMA arena unavailable", res.stdout)
        # Correct backing but short pool must still warn about degradation.
        with tempfile.TemporaryDirectory() as td:
            env, sf, wf = self._setup(
                Path(td), backing='"uma-wb-chunk"', pool="67108864"
            )
            res = self._run(env)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn(
                "WARN: high-UMA arena degraded to 67108864 bytes "
                "(backing=uma-wb-chunk); 128 MiB slice unavailable",
                res.stdout,
            )
            self.assertNotIn("kernel fell back to", res.stdout)


if __name__ == "__main__":
    unittest.main()
