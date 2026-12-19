#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_native_compute_p3_probe.m (Item 180 P6-3 compute probe).

Strictly offline - zero Metal/GPU calls; `--live --i-understand-live-gpu` is NEVER invoked:
  * Source contract: MIT SPDX header, synthetic MSL compute kernels for all 4 P3 ML/LLM workloads
    (dynamic-LDS RMSNorm/Softmax reduction, 2D quantized GEMV, 4-stage MoE indirect batch with
    buffer atomics, 2D-Array sampled input + writable storage texture UAV filter).
  * Clean compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` (zero warnings)
    and framework linkage check (Metal + Foundation only).
  * Offline modes (`--help`, `--dry-run`, `--self-test`, `--validate-source`) exit 0 with
    `gpu_calls=0` under control, opt-in, and kill-switch environments.
  * `--live` without `--i-understand-live-gpu` exits 3 with `gpu_calls=0` and `state=refused`.
  * Usage errors exit 2 without touching Metal.
"""

from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SRC = ROOT / "tools/metal_native_compute_p3_probe.m"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalNativeComputeP3ProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-native-compute-p3-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_compute_p3_probe"
        cls.source = PROBE_SRC.read_text(encoding="utf-8")
        cls.build = subprocess.run(
            nice_prefix()
            + [
                "xcrun",
                "clang",
                "-fobjc-arc",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-framework",
                "Metal",
                "-framework",
                "Foundation",
                str(PROBE_SRC),
                "-o",
                str(cls.binary),
            ],
            capture_output=True,
            text=True,
            timeout=180,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_source_contract_and_license(self):
        src = self.source
        self.assertIn("SPDX-License-Identifier: MIT", src)
        self.assertIn("#import <Metal/Metal.h>", src)
        self.assertIn("#import <Foundation/Foundation.h>", src)

        for token in (
            "kernel void p3_rmsnorm_softmax",
            "threadgroup float shared[256]",
            "setThreadgroupMemoryLength:",
            "kernel void p3_quant_matmul_gemv",
            "kernel void p3_moe_indirect_stage",
            "atomic_fetch_add_explicit",
            "kernel void p3_uav_image_filter",
            "texture2d_array<float, access::sample>",
            "texture2d_array<float, access::write>",
            "dispatchThreadgroupsWithIndirectBuffer:",
            "NVMTL_COMPUTE_BACKEND",
            "NVMTL_COMPUTE_P3",
            "NVMTL_NO_NATIVE_COMPUTE",
            "NVMTL_COMPUTE_WAVE_SIZE",
            "gpu_calls=0",
            "state=refused",
            "reason=missing_i_understand_live_gpu",
            "--i-understand-live-gpu",
        ):
            self.assertIn(token, src)

        # Ensure MTLCreateSystemDefaultDevice() appears only once inside live_main().
        self.assertEqual(src.count("MTLCreateSystemDefaultDevice()"), 2)  # comment + live_main()

    def test_clean_compile_zero_warnings(self):
        self.assertEqual(
            self.build.returncode,
            0,
            msg=f"clang failed:\nstdout:\n{self.build.stdout}\nstderr:\n{self.build.stderr}",
        )
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(self.binary.exists())

    def test_help_and_usage_errors(self):
        res = subprocess.run([str(self.binary), "--help"], capture_output=True, text=True, env=clean_env())
        self.assertEqual(res.returncode, 0)
        for flag in ("--self-test", "--dry-run", "--validate-source", "--live"):
            self.assertIn(flag, res.stdout)

        bad = subprocess.run([str(self.binary), "--bogus-flag"], capture_output=True, text=True, env=clean_env())
        self.assertEqual(bad.returncode, 2)

        no_args = subprocess.run([str(self.binary)], capture_output=True, text=True, env=clean_env())
        self.assertEqual(no_args.returncode, 2)

        ack_only = subprocess.run(
            [str(self.binary), "--dry-run", "--i-understand-live-gpu"],
            capture_output=True,
            text=True,
            env=clean_env(),
        )
        self.assertEqual(ack_only.returncode, 2)

    def test_offline_dry_run_env_modes(self):
        r_ctrl = subprocess.run(
            [str(self.binary), "--dry-run"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_ctrl.returncode, 0)
        self.assertIn("MODE=dry-run gpu_calls=0 state=skipped", r_ctrl.stdout)
        self.assertIn("compute_p3_mode=control", r_ctrl.stdout)
        for workload in ("rmsnorm_softmax", "quant_matmul_gemv", "moe_indirect_batch", "uav_image_filter"):
            self.assertIn(f"workload={workload}", r_ctrl.stdout)

        r_opt = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            env=clean_env(
                {
                    "NVMTL_COMPUTE_BACKEND": "native",
                    "NVMTL_COMPUTE_P3": "1",
                    "NVMTL_COMPUTE_WAVE_SIZE": "32",
                }
            ),
        )
        self.assertEqual(r_opt.returncode, 0)
        self.assertIn("compute_p3_mode=optin", r_opt.stdout)

        r_kill = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            env=clean_env(
                {
                    "NVMTL_COMPUTE_BACKEND": "native",
                    "NVMTL_COMPUTE_P3": "1",
                    "NVMTL_NO_NATIVE_COMPUTE": "1",
                }
            ),
        )
        self.assertEqual(r_kill.returncode, 0)
        self.assertIn("compute_p3_mode=control", r_kill.stdout)

    def test_offline_self_test_and_validate_source(self):
        r_self = subprocess.run(
            [str(self.binary), "--self-test"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_self.returncode, 0, msg=r_self.stdout + r_self.stderr)
        self.assertIn("MODE=self-test gpu_calls=0", r_self.stdout)
        self.assertIn("summary: mode=self-test checks=6 failed=0 gpu_calls=0", r_self.stdout)
        for check in (
            "env_gate_matrix",
            "rmsnorm_softmax",
            "quant_matmul_gemv",
            "moe_indirect_batch",
            "uav_image_filter",
            "lds_boundary_64k",
        ):
            self.assertIn(f"self_test: PASS check={check}", r_self.stdout)

        r_val = subprocess.run(
            [str(self.binary), "--validate-source"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_val.returncode, 0, msg=r_val.stdout + r_val.stderr)
        self.assertIn("validate: OK kernels=4", r_val.stdout)
        self.assertIn("gpu_calls=0", r_val.stdout)

    def test_live_refused_without_ack(self):
        r_live = subprocess.run(
            [str(self.binary), "--live"],
            capture_output=True,
            text=True,
            env=clean_env({"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_COMPUTE_P3": "1"}),
        )
        self.assertEqual(r_live.returncode, 3)
        self.assertIn(
            "MODE=live gpu_calls=0 state=refused reason=missing_i_understand_live_gpu", r_live.stdout
        )


if __name__ == "__main__":
    unittest.main()
