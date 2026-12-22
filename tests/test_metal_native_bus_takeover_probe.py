#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_native_bus_takeover_probe.m (W10-NM2 Blit/Sync TAKEOVER probe).

Everything here is strictly offline (zero Metal/GPU calls; --live is never invoked):
  * source contract: MIT SPDX header, every required MTLBlitCommandEncoder selector,
    MTLEvent/MTLFence, and the fail-closed CLI tokens;
  * clean compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` (zero warnings)
    and framework linkage without the live driver bundle;
  * --help/--dry-run/--self-test/--validate-source exit 0 with gpu_calls=0 under control,
    opt-in and kill-switch environments, and report the default-RADV / shadow-only /
    TAKEOVER contract transitions;
  * --live without --i-understand-live-gpu exits 3 with gpu_calls=0;
  * usage errors exit 2 without touching Metal.
"""

from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SRC = ROOT / "tools/metal_native_bus_takeover_probe.m"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalNativeBusTakeoverProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-native-bus-takeover-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_bus_takeover_probe"
        cls.source = PROBE_SRC.read_text(encoding="utf-8")
        cls.build = subprocess.run(
            nice_prefix()
            + [
                "xcrun", "clang", "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
                "-framework", "Metal", "-framework", "Foundation",
                str(PROBE_SRC), "-o", str(cls.binary),
            ],
            capture_output=True,
            text=True,
            timeout=120,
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
            "fillBuffer:range:value:",
            "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:",
            "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:",
            "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:",
            "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:",
            "copyFromTexture:toTexture:",
            "synchronizeResource:",
            "updateFence:",
            "waitForFence:",
            "encodeSignalEvent:value:",
            "encodeWaitForEvent:value:",
            "MTLEvent",
            "MTLFence",
            "MTLCreateSystemDefaultDevice",
            "newTextureWithDescriptor:offset:bytesPerRow:",
            "gpu_calls=0",
            "state=skipped",
            "state=refused",
            "reason=missing_i_understand_live_gpu",
            "--i-understand-live-gpu",
            "MODE=self-test",
            "MODE=validate-source",
            "takeover_mode",
            "default_radv",
            "native_shadow_only",
            "native_takeover",
            "radv_no_vmidb",
            "radv_mixed_unsupported",
            "fail_closed_reject",
            "native_bus_takeover",
        ):
            self.assertIn(token, src)

        device_expr = "id<MTLDevice> device = MTLCreateSystemDefaultDevice();"
        self.assertEqual(src.count(device_expr), 1)
        self.assertLess(src.index("static int live_main(void)"), src.index(device_expr))
        self.assertLess(src.index(device_expr), src.index("int main(int argc, char **argv)"))
        self.assertLess(src.index("int main(int argc, char **argv)"), src.index("if (!ack_live)"))
        self.assertLess(src.index("if (!ack_live)"), src.index("return live_main();"))

        for token in ("/Library/GPUBundles", "/System/Library", "/private/var/", "kmutil",
                      "renamex_np", "nvrm610.conf", "codesign"):
            self.assertNotIn(token, src)

    def test_compiles_cleanly_with_zero_warnings(self):
        self.assertEqual(self.build.returncode, 0, self.build.stderr)
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(self.binary.is_file())
        linkage = subprocess.check_output(["otool", "-L", str(self.binary)], text=True, timeout=30)
        self.assertIn("/Metal.framework/", linkage)
        self.assertIn("/Foundation.framework/", linkage)
        self.assertNotIn("NVMTLDriver", linkage)
        self.assertNotIn("libnullarc_air_nir", linkage)

    def test_offline_modes_never_touch_metal(self):
        for args, tokens in (
            (["--help"], ["--dry-run", "--self-test", "--validate-source", "--live",
                          "--i-understand-live-gpu", "--help"]),
            (["--dry-run"], ["MODE=dry-run", "gpu_calls=0", "state=skipped",
                             "scene=blit_sync_takeover", "blit_ops=fillBuffer",
                             "sync_ops=MTLEvent_signal_wait,MTLFence_update_wait",
                             "takeover_contract", "default_radv=", "native_shadow_only=",
                             "native_takeover=", "no_vmidb=", "mixed_unsupported=",
                             "strict_mixed="]),
            (["--self-test"], ["MODE=self-test", "gpu_calls=0", "state=ok", "checks="]),
            (["--validate-source"], ["MODE=validate-source", "gpu_calls=0", "state=ok", "tokens="]),
        ):
            run = subprocess.run([str(self.binary)] + args, capture_output=True, text=True,
                                 timeout=15, env=clean_env())
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stderr, "")
            for tok in tokens:
                self.assertIn(tok, run.stdout)
            self.assertNotIn("MODE=live", run.stdout)
            self.assertNotIn("gpu_calls=1", run.stdout)
        m = re.search(r"checks=(\d+) passed=(\d+)", subprocess.run(
            [str(self.binary), "--self-test"], capture_output=True, text=True, timeout=15,
            env=clean_env()).stdout)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), m.group(2))
        self.assertGreater(int(m.group(1)), 10)

    def test_dry_run_env_modes(self):
        control = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                 timeout=15, env=clean_env())
        self.assertEqual(control.returncode, 0, control.stderr)
        for tok in ("NVMTL_BACKEND=(unset)", "NVMTL_NATIVE_BUS_TAKEOVER=(unset)",
                    "takeover_mode=default_radv", "native_vmidb_hint=0", "current_expectation=radv"):
            self.assertIn(tok, control.stdout)

        optin = clean_env({
            "NVMTL_BACKEND": "native",
            "NVMTL_NATIVE_BUS_TAKEOVER": "1",
            "NVMTL_COMPUTE_BACKEND": "native",
        })
        dry_optin = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                   timeout=15, env=optin)
        self.assertEqual(dry_optin.returncode, 0, dry_optin.stderr)
        self.assertEqual(dry_optin.stderr, "")
        for tok in ("NVMTL_BACKEND=native", "NVMTL_NATIVE_BUS_TAKEOVER=1",
                    "NVMTL_COMPUTE_BACKEND=native", "takeover_mode=native_takeover",
                    "native_vmidb_hint=1", "current_expectation=native_bus_takeover"):
            self.assertIn(tok, dry_optin.stdout)

        # W11-NM2: NVMTL_BACKEND=native + NVMTL_NATIVE_BUS_TAKEOVER=1 alone enables VMID-B
        # _nativeBuf allocation without requiring NVMTL_COMPUTE_BACKEND=native.
        takeover_only = clean_env({
            "NVMTL_BACKEND": "native",
            "NVMTL_NATIVE_BUS_TAKEOVER": "1",
        })
        dry_takeover_only = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                           timeout=15, env=takeover_only)
        self.assertEqual(dry_takeover_only.returncode, 0, dry_takeover_only.stderr)
        self.assertEqual(dry_takeover_only.stderr, "")
        for tok in ("NVMTL_BACKEND=native", "NVMTL_NATIVE_BUS_TAKEOVER=1",
                    "NVMTL_COMPUTE_BACKEND=(unset)", "takeover_mode=native_takeover",
                    "native_vmidb_hint=1", "current_expectation=native_bus_takeover"):
            self.assertIn(tok, dry_takeover_only.stdout)

        shadow = dict(optin)
        shadow.pop("NVMTL_NATIVE_BUS_TAKEOVER", None)
        dry_shadow = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                    timeout=15, env=shadow)
        self.assertEqual(dry_shadow.returncode, 0, dry_shadow.stderr)
        self.assertIn("takeover_mode=native_shadow_only", dry_shadow.stdout)
        self.assertIn("current_expectation=radv_shadow_discarded", dry_shadow.stdout)

        kill = dict(optin)
        kill["NVMTL_BACKEND"] = "radv"
        dry_kill = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                  timeout=15, env=kill)
        self.assertEqual(dry_kill.returncode, 0, dry_kill.stderr)
        self.assertIn("takeover_mode=default_radv", dry_kill.stdout)
        self.assertIn("current_expectation=radv", dry_kill.stdout)

        strict = dict(optin)
        strict["NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED"] = "1"
        dry_strict = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                    timeout=15, env=strict)
        self.assertEqual(dry_strict.returncode, 0, dry_strict.stderr)
        self.assertIn("strict_mixed=fail_closed_reject", dry_strict.stdout)

    def test_live_requires_explicit_ack_and_usage_errors(self):
        refused = subprocess.run([str(self.binary), "--live"], capture_output=True, text=True,
                                 timeout=15, env=clean_env())
        self.assertEqual(refused.returncode, 3, refused.stderr)
        self.assertEqual(refused.stderr, "")
        self.assertIn("MODE=live", refused.stdout)
        self.assertIn("gpu_calls=0", refused.stdout)
        self.assertIn("state=refused", refused.stdout)
        self.assertIn("reason=missing_i_understand_live_gpu", refused.stdout)

        for argv in (["--live", "--dry-run"], ["--self-test", "--validate-source"],
                     ["--dry-run", "--i-understand-live-gpu"], ["--self-test", "--i-understand-live-gpu"],
                     [], ["--bogus"]):
            bad = subprocess.run([str(self.binary)] + argv, capture_output=True, text=True,
                                 timeout=15, env=clean_env())
            self.assertEqual(bad.returncode, 2, f"argv={argv} stderr={bad.stderr}")


if __name__ == "__main__":
    unittest.main()
