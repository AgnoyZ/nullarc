#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/native_compute_metal_e2e.mm and compat_matrix discovery.

Strictly offline — zero Metal/GPU calls; live mode is NEVER invoked:
  * Compiles tools/native_compute_metal_e2e.mm with strict warnings (`-Wall -Wextra -Werror`)
    into build/tools/native_compute_metal_e2e (so compat_matrix discovers it cleanly).
  * Exercises `--help`, `--dry-run`, `--validate-source`, `--self-test`, and usage errors
    (`gpu_calls=0`, zero Metal device/queue/command-buffer calls).
  * Audits both embedded MSL libraries against the static MSL linter contract
    (including mixed scalar/vector thread position attribute checks).
  * Verifies `tools/nullarc_compat_matrix.py --dry-run` discovers `compute_metal_e2e_radv`,
    `compute_metal_e2e_native`, and `compute_metal_e2e_air_nir` as ready/available once built.
"""

from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SRC = ROOT / "tools/native_compute_metal_e2e.mm"
PROBE_BIN = ROOT / "build/tools/native_compute_metal_e2e"
COMPAT_MATRIX_PY = ROOT / "tools/nullarc_compat_matrix.py"
P3_TEST_PY = ROOT / "tests/test_metal_native_compute_p3_probe.py"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, str(path))
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def clean_env(extra=None):
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("NVMTL_") and k != "RADV_PERFTEST"
    }
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class NativeComputeMetalE2EOfflineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        PROBE_BIN.parent.mkdir(parents=True, exist_ok=True)
        cls.source = PROBE_SRC.read_text(encoding="utf-8")
        cls.build = subprocess.run(
            nice_prefix()
            + [
                "xcrun",
                "clang++",
                "-std=c++17",
                "-fobjc-arc",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Isrc/nmplugin",
                "-framework",
                "Metal",
                "-framework",
                "Foundation",
                str(PROBE_SRC),
                "-o",
                str(PROBE_BIN),
            ],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            timeout=180,
        )

    def test_clean_compile_zero_warnings(self):
        self.assertEqual(
            self.build.returncode,
            0,
            msg=f"clang++ failed:\nstdout:\n{self.build.stdout}\nstderr:\n{self.build.stderr}",
        )
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(PROBE_BIN.is_file())

    def test_embedded_msl_static_linter(self):
        p3 = _load_module("p3_msl_lint", P3_TEST_PY)
        sources = p3.extract_probe_msl_sources(PROBE_SRC)
        names = [n for n, _ in sources]
        self.assertIn("kKernelSource", names)
        self.assertIn("kTextureKernelSource", names)
        for name, msl in sources:
            errors = p3.check_msl_static_contract(msl)
            self.assertEqual(errors, [], msg=f"{name}: " + "; ".join(errors))

    def test_offline_help_and_usage_errors(self):
        r_help = subprocess.run(
            [str(PROBE_BIN), "--help"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_help.returncode, 0)
        for flag in ("--iters", "--dry-run", "--self-test", "--validate-source", "--help"):
            self.assertIn(flag, r_help.stdout)

        r_bad = subprocess.run(
            [str(PROBE_BIN), "--bogus"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_bad.returncode, 2)

        r_conflict = subprocess.run(
            [str(PROBE_BIN), "--dry-run", "--self-test"],
            capture_output=True,
            text=True,
            env=clean_env(),
        )
        self.assertEqual(r_conflict.returncode, 2)

        r_range = subprocess.run(
            [str(PROBE_BIN), "--dry-run", "--iters", "0"],
            capture_output=True,
            text=True,
            env=clean_env(),
        )
        self.assertEqual(r_range.returncode, 2)

    def test_offline_dry_run_validate_and_self_test(self):
        r_dry = subprocess.run(
            [str(PROBE_BIN), "--dry-run", "--iters", "20"],
            capture_output=True,
            text=True,
            env=clean_env({"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir"}),
        )
        self.assertEqual(r_dry.returncode, 0, msg=r_dry.stdout + r_dry.stderr)
        self.assertIn("MODE=dry-run gpu_calls=0 state=skipped iters=20", r_dry.stdout)
        self.assertIn("NVMTL_COMPUTE_BACKEND=native", r_dry.stdout)
        self.assertIn("NVMTL_AIR_COMPILER=nir", r_dry.stdout)
        self.assertIn("expected_native_dispatches=421", r_dry.stdout)

        r_val = subprocess.run(
            [str(PROBE_BIN), "--validate-source"],
            capture_output=True,
            text=True,
            env=clean_env(),
        )
        self.assertEqual(r_val.returncode, 0, msg=r_val.stdout + r_val.stderr)
        self.assertIn("MODE=validate-source gpu_calls=0", r_val.stdout)
        self.assertIn("validate: OK kernels=8", r_val.stdout)

        r_self = subprocess.run(
            [str(PROBE_BIN), "--self-test", "--iters", "20"],
            capture_output=True,
            text=True,
            env=clean_env(),
        )
        self.assertEqual(r_self.returncode, 0, msg=r_self.stdout + r_self.stderr)
        self.assertIn("MODE=self-test gpu_calls=0", r_self.stdout)
        self.assertIn("summary: mode=self-test checks=5 failed=0 gpu_calls=0", r_self.stdout)
        for check in (
            "vec_kernels",
            "matmul_128_tiled",
            "texture_16x16",
            "dispatch_budget",
            "msl_source_contract",
        ):
            self.assertIn(f"self_test: PASS check={check}", r_self.stdout)

    def test_wave32_interlock_refused_without_radv_perftest(self):
        # Calling live mode without RADV_PERFTEST must exit 2 before any Metal call.
        r_no_w32 = subprocess.run(
            [str(PROBE_BIN), "--iters", "1"],
            capture_output=True,
            text=True,
            env=clean_env(),
        )
        self.assertEqual(r_no_w32.returncode, 2)
        self.assertIn("RADV_PERFTEST", r_no_w32.stderr)

    def test_compat_matrix_discovers_compute_metal_e2e_cases(self):
        cm = _load_module("compat_matrix_e2e_check", COMPAT_MATRIX_PY)
        probe_dirs = cm.discover_default_probe_dirs(str(ROOT))
        runner = cm.CommandRunner(repo_root=str(ROOT), probe_dirs=probe_dirs)
        report = cm.build_dry_run_report(
            runner,
            suite="compute",
            case_ids=[
                "compute_metal_e2e_radv",
                "compute_metal_e2e_native",
                "compute_metal_e2e_air_nir",
            ],
        )
        self.assertEqual(report["live_gpu_submissions"], 0)
        by_id = {c["case_id"]: c for c in report["cases"]}
        for cid in (
            "compute_metal_e2e_radv",
            "compute_metal_e2e_native",
            "compute_metal_e2e_air_nir",
        ):
            self.assertIn(cid, by_id)
            self.assertTrue(
                by_id[cid]["available"],
                msg=f"{cid} missing prereqs: {by_id[cid]['missing_prereqs']}",
            )
            self.assertEqual(by_id[cid]["missing_prereqs"], [])


if __name__ == "__main__":
    unittest.main()
