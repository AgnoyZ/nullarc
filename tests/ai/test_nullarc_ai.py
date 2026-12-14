#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline safety tests for tools/ai/nullarc-ai.sh and tools/ai/bench_report.py.

These tests never touch the GPU.  They drive the wrapper with a fake RADV ICD,
a fake sysctl, a fake runtime audit binary and fake llama binaries so the
Wave32 interlocks, fail-closed behaviour and report parsing can be exercised in
CI or on any host.
"""
from __future__ import annotations

import importlib.util
import json
import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WRAPPER = ROOT / "tools" / "ai" / "nullarc-ai.sh"
BENCH_REPORT = ROOT / "tools" / "ai" / "bench_report.py"


def _load_bench_report():
    spec = importlib.util.spec_from_file_location("bench_report", BENCH_REPORT)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


def _write_exec(path: Path, text: str) -> Path:
    path.write_text(text)
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return path


GOOD_AUDIT = '{"device":"fake 780M","driver":"radv","driver_info":"Mesa fake",' \
    '"effective_wave_size":32,"max_subgroup_id":1,"max_lane":31,"wave32_ok":true}'
BAD_AUDIT = '{"device":"fake 780M","driver":"radv","driver_info":"Mesa fake",' \
    '"effective_wave_size":64,"max_subgroup_id":0,"max_lane":63,"wave32_ok":false}'


class WrapperHarness(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.build = self.tmp / "build"
        self.model = self.tmp / "model.gguf"
        self.model.write_bytes(b"GGUF" + b"\0" * 4096)

        self.driver = self.tmp / "libvulkan_radeon.dylib"
        self.driver.write_bytes(b"fake-radv")
        self.loader = self.tmp / "libvulkan.1.4.362.dylib"
        self.loader.write_bytes(b"fake-loader")
        self.icd = self.tmp / "radeon_icd.json"
        self.icd.write_text(json.dumps({"ICD": {"library_path": str(self.driver)}}))

        self.audit = _write_exec(self.tmp / "phx_vk_audit",
                                 "#!/bin/sh\nprintf '%s\\n' '" + GOOD_AUDIT + "'\n")
        self.audit_bad = _write_exec(self.tmp / "phx_vk_audit_bad",
                                     "#!/bin/sh\nprintf '%s\\n' '" + BAD_AUDIT + "'\nexit 3\n")

        self.sysctl = _write_exec(self.tmp / "sysctl", r"""#!/bin/sh
key="$2"
if [ -n "${FAKE_DIRTY_KEY:-}" ] && [ "$key" = "$FAKE_DIRTY_KEY" ]; then
    echo "${FAKE_DIRTY_VALUE:-0}"
    exit 0
fi
if [ -n "${FAKE_POST_FILE:-}" ] && [ -f "$FAKE_POST_FILE" ]; then
    cat "$FAKE_POST_FILE"
    exit 0
fi
if [ -n "${FAKE_SYSCTL_FAIL:-}" ]; then
    exit 1
fi
echo 0
""")

        self.llama = _write_exec(self.tmp / "llama-cli", r"""#!/bin/sh
if [ -n "${FAKE_ARGV_FILE:-}" ]; then
    printf '%s\n' "$@" > "$FAKE_ARGV_FILE"
fi
if [ -n "${FAKE_ENV_FILE:-}" ]; then
    env > "$FAKE_ENV_FILE"
fi
if [ -n "${FAKE_TOUCH:-}" ]; then
    echo 1 > "$FAKE_TOUCH"
fi
echo "[ Prompt: 100.0 t/s | Generation: 50.0 t/s ]"
exit "${FAKE_EXIT:-0}"
""")

        self.bench_json = json.dumps([
            {"model_type": "fake", "model_size": 4096, "n_gpu_layers": 99,
             "n_prompt": 128, "n_gen": 0, "avg_ts": 4000.0, "stddev_ts": 1.0,
             "backends": "Vulkan,BLAS", "gpu_info": "fake", "build_commit": "x"},
            {"model_type": "fake", "model_size": 4096, "n_gpu_layers": 99,
             "n_prompt": 0, "n_gen": 64, "avg_ts": 180.0, "stddev_ts": 1.0,
             "backends": "Vulkan,BLAS", "gpu_info": "fake", "build_commit": "x"},
        ])
        self.bench = _write_exec(self.tmp / "llama-bench",
                                 "#!/bin/sh\ncat <<'EOF'\n" + self.bench_json + "\nEOF\n")

        self.base_env = {
            "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME": str(self.tmp),
            "NULLARC_AI_BUILD_DIR": str(self.build),
            "NULLARC_AI_ICD": str(self.icd),
            "NULLARC_AI_VULKAN_LOADER": str(self.loader),
            "NULLARC_AI_AUDIT_BIN": str(self.audit),
            "NULLARC_AI_SYSCTL": str(self.sysctl),
            "NULLARC_AI_LLAMA_CLI": str(self.llama),
            "NULLARC_AI_LLAMA_BENCH": str(self.bench),
            "NULLARC_AI_REQUIRE_PHX": "1",
        }

    def tearDown(self):
        self._tmp.cleanup()

    def run_wrapper(self, *args: str, env: dict[str, str] | None = None,
                    timeout: int = 60) -> subprocess.CompletedProcess:
        merged = dict(self.base_env)
        merged.pop("RADV_PERFTEST", None)
        merged.pop("NVMTL_COMPUTE_WAVE_SIZE", None)
        merged.pop("NVMTL_ALLOW_NN", None)
        if env:
            merged.update(env)
        return subprocess.run(
            [str(WRAPPER), *args],
            env=merged,
            cwd=str(self.tmp),
            text=True,
            capture_output=True,
            timeout=timeout,
        )

    def assert_refused(self, result: subprocess.CompletedProcess, needle: str):
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        haystack = (result.stdout + result.stderr).lower()
        self.assertIn(needle.lower(), haystack)


class Wave32Interlocks(WrapperHarness):
    def test_injects_cswave32_when_unset(self):
        result = self.run_wrapper("run", "--model", str(self.model), "--dry-run")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("RADV_PERFTEST=cswave32", result.stdout)
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE=32", result.stdout)

    def test_refuses_radv_perftest_without_cswave32(self):
        result = self.run_wrapper("preflight", env={"RADV_PERFTEST": "nogtt"})
        self.assert_refused(result, "cswave32")

    def test_refuses_empty_radv_perftest(self):
        result = self.run_wrapper("preflight", env={"RADV_PERFTEST": ""})
        self.assert_refused(result, "cswave32")

    def test_refuses_wave64_override(self):
        result = self.run_wrapper("preflight", env={"RADV_PERFTEST": "cswave64"})
        self.assert_refused(result, "wave64")

    def test_refuses_non32_nvmtl_wave_size(self):
        result = self.run_wrapper("preflight", env={"NVMTL_COMPUTE_WAVE_SIZE": "64"})
        self.assert_refused(result, "must be 32")

    def test_refuses_unguarded_nvmtl_allow_nn(self):
        result = self.run_wrapper("preflight", env={"NVMTL_ALLOW_NN": "1"})
        self.assert_refused(result, "nvmtl_allow_nn")

    def test_allows_scoped_nvmtl_allow_nn(self):
        result = self.run_wrapper("preflight", env={"NVMTL_ALLOW_NN": "Preview,qlmanage"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("WARN", result.stderr)

    def test_refuses_wave64_runtime_audit(self):
        result = self.run_wrapper(
            "run", "--model", str(self.model), "--dry-run",
            env={"NULLARC_AI_AUDIT_BIN": str(self.audit_bad)},
        )
        self.assert_refused(result, "wave32")
        self.assert_refused(result, "64")


class IcdInterlocks(WrapperHarness):
    def test_rejects_moltenvk_icd(self):
        molten = self.tmp / "libMoltenVK.dylib"
        molten.write_bytes(b"fake")
        bad_icd = self.tmp / "molten_icd.json"
        bad_icd.write_text(json.dumps({"ICD": {"library_path": str(molten)}}))
        result = self.run_wrapper("preflight", env={"NULLARC_AI_ICD": str(bad_icd)})
        self.assert_refused(result, "non-radv")

    def test_rejects_swiftshader_icd_override(self):
        sw = self.tmp / "libvk_swiftshader.dylib"
        sw.write_bytes(b"fake")
        bad_icd = self.tmp / "swift_icd.json"
        bad_icd.write_text(json.dumps({"ICD": {"library_path": str(sw)}}))
        result = self.run_wrapper("preflight", env={"VK_ICD_FILENAMES": str(bad_icd)})
        self.assert_refused(result, "non-radv")

    def test_rejects_missing_icd(self):
        result = self.run_wrapper("preflight", env={"NULLARC_AI_ICD": str(self.tmp / "nope.json")})
        self.assert_refused(result, "not readable")

    def test_rejects_non_radeon_library(self):
        other = self.tmp / "libvulkan_lvp.dylib"
        other.write_bytes(b"fake")
        bad_icd = self.tmp / "lvp_icd.json"
        bad_icd.write_text(json.dumps({"ICD": {"library_path": str(other)}}))
        result = self.run_wrapper("preflight", env={"NULLARC_AI_ICD": str(bad_icd)})
        self.assert_refused(result, "icd")


class HealthInterlocks(WrapperHarness):
    def test_dirty_counter_blocks_preflight(self):
        result = self.run_wrapper(
            "preflight",
            env={"FAKE_DIRTY_KEY": "debug.phx_hang_kills", "FAKE_DIRTY_VALUE": "1"},
        )
        self.assert_refused(result, "not clean")

    def test_missing_sysctl_fails_closed(self):
        result = self.run_wrapper("preflight", env={"FAKE_SYSCTL_FAIL": "1"})
        self.assert_refused(result, "missing or non-numeric")

    def test_post_run_counter_increment_detected(self):
        state = self.tmp / "post_state"
        argv = self.tmp / "argv.txt"
        result = self.run_wrapper(
            "run", "--model", str(self.model), "--report-dir", str(self.tmp / "run"),
            "-n", "8",
            env={"FAKE_TOUCH": str(state), "FAKE_POST_FILE": str(state),
                 "FAKE_ARGV_FILE": str(argv)},
        )
        self.assertEqual(result.returncode, 4, result.stdout + result.stderr)
        self.assertIn("changed during the run", result.stderr)


class CommandGeneration(WrapperHarness):
    def test_dry_run_uses_requested_parameters(self):
        result = self.run_wrapper(
            "run", "--model", str(self.model), "--dry-run",
            "--ngl", "50", "--ctx-size", "512", "-n", "7", "--temp", "0.2", "-s", "7",
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        plan = result.stdout
        self.assertIn("-ngl 50", plan)
        self.assertIn("-c 512", plan)
        self.assertIn("-n 7", plan)
        self.assertIn("-s 7", plan)
        self.assertIn("--temp 0.2", plan)
        self.assertIn(str(self.model), plan)

    def test_run_passes_enforced_environment(self):
        env_file = self.tmp / "child-env.txt"
        result = self.run_wrapper(
            "run", "--model", str(self.model), "--report-dir", str(self.tmp / "run"),
            "-n", "4", env={"FAKE_ENV_FILE": str(env_file)},
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        child = env_file.read_text()
        self.assertIn("RADV_PERFTEST=cswave32", child)
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE=32", child)
        self.assertIn("VK_ICD_FILENAMES=" + str(self.icd), child)
        self.assertIn("VK_DRIVER_FILES=" + str(self.icd), child)

    def test_ngl_out_of_range_refused(self):
        result = self.run_wrapper("run", "--model", str(self.model), "--ngl", "100", "--dry-run")
        self.assert_refused(result, "between 0 and 99")

    def test_vram_budget_refuses_oversize_model(self):
        big = self.tmp / "big.gguf"
        with big.open("wb") as handle:
            handle.truncate(300 * 1024 * 1024)  # sparse, no real disk use
        result = self.run_wrapper(
            "run", "--model", str(big), "--max-gpu-mb", "512", "--dry-run",
        )
        self.assert_refused(result, "exceeds cap")
        ok = self.run_wrapper(
            "run", "--model", str(big), "--max-gpu-mb", "512", "--ngl", "0", "--dry-run",
        )
        self.assertEqual(ok.returncode, 0, ok.stderr)


class BenchParsing(unittest.TestCase):
    def setUp(self):
        self.mod = _load_bench_report()

    def _entries(self, pp: float, tg: float, ngl: int):
        return [
            {"model_type": "m", "model_size": 1, "n_gpu_layers": ngl,
             "n_prompt": 128, "n_gen": 0, "avg_ts": pp, "stddev_ts": 1.0,
             "backends": "Vulkan,BLAS", "gpu_info": "g", "build_commit": "c"},
            {"model_type": "m", "model_size": 1, "n_gpu_layers": ngl,
             "n_prompt": 0, "n_gen": 64, "avg_ts": tg, "stddev_ts": 1.0,
             "backends": "Vulkan,BLAS", "gpu_info": "g", "build_commit": "c"},
        ]

    def test_build_report_computes_speedups(self):
        report = self.mod.build_report(
            self._entries(4000.0, 180.0, 99),
            self._entries(500.0, 150.0, 0),
            "model.gguf",
        )
        self.assertEqual(report["gpu"]["pp_ts"], 4000.0)
        self.assertEqual(report["gpu"]["tg_ts"], 180.0)
        self.assertEqual(report["cpu"]["pp_ts"], 500.0)
        self.assertAlmostEqual(report["speedup"]["pp"], 8.0)
        self.assertAlmostEqual(report["speedup"]["tg"], 1.2)
        self.assertTrue(report["verdict"]["gpu_pp_at_least_cpu"])
        markdown = self.mod.render_markdown(report)
        self.assertIn("pp t/s", markdown)
        self.assertIn("8.00x", markdown)

    def test_build_report_without_cpu(self):
        report = self.mod.build_report(self._entries(4000.0, 180.0, 99), None, "m")
        self.assertIsNone(report["cpu"])
        self.assertIsNone(report["speedup"]["pp"])

    def test_load_rejects_empty_array(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "empty.json"
            path.write_text("[]")
            with self.assertRaises(self.mod.BenchReportError):
                self.mod.load_bench(path)

    def test_cli_writes_json_and_markdown(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmpdir = Path(tmp)
            gpu = tmpdir / "gpu.json"
            cpu = tmpdir / "cpu.json"
            gpu.write_text(json.dumps(self._entries(4000.0, 180.0, 99)))
            cpu.write_text(json.dumps(self._entries(500.0, 150.0, 0)))
            out = tmpdir / "summary.json"
            md = tmpdir / "report.md"
            result = subprocess.run(
                [str(BENCH_REPORT), "--gpu", str(gpu), "--cpu", str(cpu),
                 "--model", "m", "--out", str(out), "--markdown", str(md)],
                text=True, capture_output=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(out.exists())
            self.assertTrue(md.exists())
            parsed = json.loads(out.read_text())
            self.assertAlmostEqual(parsed["speedup"]["pp"], 8.0)
            self.assertIn("GPU/CPU speedup", md.read_text())


if __name__ == "__main__":
    unittest.main()