#!/usr/bin/env python3
"""Offline shell-guard and soak-harness tests for Item #123 (GFXOFF + SDMA0)."""
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERIFY_SH = ROOT / "tools/verify-gfxoff-soak.sh"
TUNE_SH = ROOT / "tools/phx-power-tune/phx-power-tune.sh"
LAUNCHD_TUNE_SH = ROOT / "tools/launchd/phx-power-tune.sh"


def make_exec(path: Path, content: str) -> Path:
    path.write_text(content)
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class VerifyGfxoffSoakTest(unittest.TestCase):
    def test_bash_syntax_all_scripts(self):
        for p in (VERIFY_SH, TUNE_SH, LAUNCHD_TUNE_SH):
            res = subprocess.run(["bash", "-n", str(p)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"{p}: {res.stderr}")

    def test_dry_run_is_offline_and_zero_mutations(self):
        res = subprocess.run(
            ["bash", str(VERIFY_SH), "--dry-run", "--with-mix", "--unhalt-sdma"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("DRY-RUN (offline", res.stdout)
        self.assertIn("dry-run OK", res.stdout)

    def _make_mocks(self, tmp: Path, extra_state=None, fault_on_read=None):
        state = {
            "debug.phx_pm_errors": "0",
            "debug.phx_hang_kills": "0",
            "debug.phx_soft_resets": "0",
            "debug.phx_uma_vram_faults": "0",
            "debug.phxfb_zc_faults": "0",
            "debug.phx_gfxoff": "0",
            "debug.phx_gfxoff_ms": "500",
            "debug.phx_gfxoff_state": "0",
            "debug.phx_gfxoff_entries": "0",
            "debug.phx_gfxoff_wakes": "0",
            "debug.phx_gfxoff_errors": "0",
            "debug.phx_gfxoff_reason": "0",
            "debug.phx_gfxoff_sdma_ok": "0",
            "debug.phx_gfxoff_sdma_unhalt": "0",
            "debug.phx_cppc_epp": "128",
            "debug.phx_pm_socket_mw": "15000",
            "debug.phx_pm_apu_mw": "12000",
            "debug.phx_pm_gfxclk": "800",
            "debug.phx_pm_busy": "5",
            "debug.phx_pm_gfx_temp": "4000",
            "debug.phxfb_zc_flips": "100",
        }
        if extra_state:
            state.update(extra_state)
        state_file = tmp / "state.json"
        writes_file = tmp / "writes.log"
        state_file.write_text(json.dumps(state))
        writes_file.write_text("")

        sysctl_py = make_exec(
            tmp / "sysctl",
            f"""#!/usr/bin/env python3
import json, sys
from pathlib import Path
sf = Path({str(state_file)!r})
wf = Path({str(writes_file)!r})
st = json.loads(sf.read_text())
args = sys.argv[1:]
if args[0] == "-w":
    k, v = args[1].split("=", 1)
    with wf.open("a") as f:
        f.write(f"{{k}}={{v}}\\n")
    st[k] = v
    if k == "debug.phx_gfxoff_sdma_unhalt" and v == "1":
        st["debug.phx_gfxoff_sdma_ok"] = "1"
    if k == "debug.phx_gfxoff" and v == "1":
        st["debug.phx_gfxoff_state"] = "2"
        st["debug.phx_pm_socket_mw"] = "12000"
    if k == "debug.phx_gfxoff" and v == "0":
        st["debug.phx_gfxoff_state"] = "0"
    sf.write_text(json.dumps(st))
    print(f"{{k}}: {{v}}")
elif args[0] == "-n":
    k = args[1]
    if k == "debug.phx_gfxoff_entries" and st.get("debug.phx_gfxoff") == "1":
        st[k] = str(int(st[k]) + 1)
        sf.write_text(json.dumps(st))
    fault_key = {fault_on_read!r}
    if fault_key and k == fault_key and int(st.get("debug.phx_gfxoff_entries", "0")) >= 1:
        st[k] = "1"
        sf.write_text(json.dumps(st))
    if k in st:
        print(st[k])
    else:
        sys.exit(1)
""",
        )
        pgrep_sh = make_exec(tmp / "pgrep", "#!/bin/bash\necho 4242\n")
        ioreg_sh = make_exec(tmp / "ioreg", '#!/bin/bash\necho \'"phx-build" = 36\'\n')
        sleep_sh = make_exec(tmp / "sleep", "#!/bin/bash\nexit 0\n")
        env = dict(os.environ)
        env.update(
            {
                "PHX_VERIFY_SYSCTL_BIN": str(sysctl_py),
                "PHX_VERIFY_PGREP_BIN": str(pgrep_sh),
                "PHX_VERIFY_IOREG_BIN": str(ioreg_sh),
                "PHX_VERIFY_SLEEP_BIN": str(sleep_sh),
                "PHX_VERIFY_PYTHON_BIN": sys.executable,
                "PHX_VERIFY_METAL_BIN": str(tmp / "no-metal"),
                "PHX_VERIFY_VCN_SCRIPT": str(tmp / "no-vcn"),
                "PHX_VERIFY_KILL_SWITCH": str(tmp / "kill-switch"),
                "PHX_VERIFY_PENDING_MARK": str(tmp / "pending.mark"),
            }
        )
        return env, writes_file

    def test_kill_switch_and_pending_marker_refuse_live(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            env, writes = self._make_mocks(tmp)
            Path(env["PHX_VERIFY_KILL_SWITCH"]).touch()
            res = subprocess.run(
                ["bash", str(VERIFY_SH), "--live", "--baseline-sec", "0", "--idle-sec", "2"],
                env=env, capture_output=True, text=True,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("kill switch present", res.stderr)
            self.assertEqual(writes.read_text(), "")
            Path(env["PHX_VERIFY_KILL_SWITCH"]).unlink()

            Path(env["PHX_VERIFY_PENDING_MARK"]).touch()
            res2 = subprocess.run(
                ["bash", str(VERIFY_SH), "--live", "--baseline-sec", "0", "--idle-sec", "2"],
                env=env, capture_output=True, text=True,
            )
            self.assertNotEqual(res2.returncode, 0)
            self.assertIn("pending boot-loop marker", res2.stderr)
            self.assertEqual(writes.read_text(), "")

    def test_live_mock_unhalt_soak_pass_and_residency_delta(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            out = tmp / "out"
            env, writes = self._make_mocks(tmp)
            res = subprocess.run(
                [
                    "bash", str(VERIFY_SH), "--live",
                    "--baseline-sec", "2", "--idle-sec", "4", "--sample-sec", "2",
                    "--unhalt-sdma", "--out-dir", str(out),
                ],
                env=env, capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            wlines = writes.read_text().splitlines()
            self.assertIn("debug.phx_gfxoff_sdma_unhalt=1", wlines)
            self.assertIn("debug.phx_gfxoff=1", wlines)
            self.assertEqual(wlines[-1], "debug.phx_gfxoff=0")
            summary = json.loads((out / "summary.json").read_text())
            self.assertTrue(summary["pass"], summary)
            self.assertEqual(summary["idle_residency_pct"], 100.0)
            self.assertGreater(summary["entries_delta"], 0)
            self.assertEqual(summary["delta_idle_minus_off"]["socket_mw"], -3000.0)

    def test_live_with_mix_missing_injection_fails_closed_before_writes(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            out = tmp / "out"
            env, writes = self._make_mocks(tmp)
            env["PHX_VERIFY_METAL_BIN"] = str(tmp / "missing-metal")
            res = subprocess.run(
                [
                    "bash", str(VERIFY_SH), "--live",
                    "--baseline-sec", "0", "--idle-sec", "2",
                    "--with-mix", "--out-dir", str(out),
                ],
                env=env, capture_output=True, text=True, timeout=20,
            )
            self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("--with-mix requires executable", res.stderr)
            self.assertEqual(writes.read_text(), "")
            self.assertFalse(out.exists())

    def test_live_mock_fault_aborts_and_disables_gfxoff(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            out = tmp / "out"
            env, writes = self._make_mocks(
                tmp,
                extra_state={"debug.phx_gfxoff_sdma_ok": "1"},
                fault_on_read="debug.phx_hang_kills",
            )
            res = subprocess.run(
                [
                    "bash", str(VERIFY_SH), "--live",
                    "--baseline-sec", "0", "--idle-sec", "4", "--sample-sec", "2",
                    "--out-dir", str(out),
                ],
                env=env, capture_output=True, text=True,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("ABORTED: debug.phx_hang_kills=1", res.stderr)
            wlines = writes.read_text().splitlines()
            self.assertEqual(wlines[-1], "debug.phx_gfxoff=0")
            summary = json.loads((out / "summary.json").read_text())
            self.assertFalse(summary["pass"])
            self.assertEqual(summary["abort_reason"], "debug.phx_hang_kills=1")

    def test_power_tune_accepts_pm_gfxoff_alias_in_dry_run(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            conf = tmp / "tune.conf"
            conf.write_text("PM_GFXOFF=1\nPHX_SDMA_UNHALT=1\n")
            env = dict(os.environ)
            env.update(
                {
                    "PHX_TUNE_CONF": str(conf),
                    "PHX_TUNE_LOG": str(tmp / "tune.log"),
                    "PHX_TUNE_DRY_RUN": "1",
                    "PHX_TUNE_OFF": str(tmp / "off"),
                    "PHX_TUNE_SDMA_OFF": str(tmp / "sdma-off"),
                    "PHX_TUNE_GFXOFF_OFF": str(tmp / "gfxoff-off"),
                    "PHX_TUNE_GFXOFF_PENDING": str(tmp / "gfxoff.pending"),
                    "PHX_TUNE_V2_GATE": str(tmp / "absent-gate"),
                }
            )
            res = subprocess.run(["bash", str(TUNE_SH), "--dry-run"], env=env, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("PHX_SDMA_UNHALT=1 PHX_GFXOFF=1", res.stdout)
            self.assertNotIn("unknown config key PM_GFXOFF", res.stdout)


if __name__ == "__main__":
    unittest.main()
