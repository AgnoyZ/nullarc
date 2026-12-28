#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_native_present_probe.m (W8-N2 drawable present probe).

All tests are strictly offline (zero Metal / GPU calls; the real framework module is only
built/static-checked and never executed):
  * Source contract: MIT SPDX header, CAMetalLayer/nextDrawable/presentDrawable: drawable path,
    synthetic MSL shader, present env telemetry tokens and fail-closed CLI flags.
  * Clean compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` (zero warnings)
    for the real framework module, which is build/static-check only and never run; its
    framework linkage is checked with otool (no live driver bundle linkage).
  * The pure-CPU CLI used for offline execution is built from
    tests/metal_native_present_probe_offline.c with no framework linkage; otool and dyld
    load records prove the offline process loads no Metal/AppKit/QuartzCore/Foundation.
  * Offline modes (`--help`, `--dry-run`, `--self-test`, `--validate-source`) exit 0 with
    `gpu_calls=0` under control, opt-in, and kill-switch environments.
  * `--live` without `--i-understand-live-gpu` exits 3 with `gpu_calls=0` and `state=refused`;
    the CPU-only binary also refuses an acknowledged `--live` (exit 4, no device path).
  * Usage errors exit 2 without touching Metal.
"""

from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SRC = ROOT / "tools/metal_native_present_probe.m"
PROBE_CPU_SRC = ROOT / "tests/metal_native_present_probe_offline.c"

FORBIDDEN_FRAMEWORK_TOKENS = (
    "metal.framework",
    "appkit.framework",
    "quartzcore.framework",
    "coregraphics.framework",
    "foundation.framework",
    "libobjc",
    "mtlcreate",
    "nsapplication",
    "nswindow",
    "cametallayer",
)
FORBIDDEN_LOAD_TOKENS = (
    "metal.framework",
    "metalperformanceshaders",
    "appkit.framework",
    "quartzcore.framework",
    "coregraphics.framework",
    "foundation.framework",
    "mtlcreate",
    "nsapplication",
    "nswindow",
    "cametallayer",
)


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalNativePresentProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-native-present-probe-")
        cls.real_binary = Path(cls._tmp.name) / "metal_native_present_probe_real"
        cls.binary = Path(cls._tmp.name) / "metal_native_present_probe_offline"
        cls.source = PROBE_SRC.read_text(encoding="utf-8")
        cls.cpu_source = PROBE_CPU_SRC.read_text(encoding="utf-8")
        # Real framework module: build/static-check only, never executed.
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
                "-framework",
                "QuartzCore",
                "-framework",
                "CoreGraphics",
                "-framework",
                "AppKit",
                str(PROBE_SRC),
                "-o",
                str(cls.real_binary),
            ],
            capture_output=True,
            text=True,
            timeout=120,
        )
        # Pure-CPU offline CLI: no ObjC runtime and no frameworks.
        cls.cpu_build = subprocess.run(
            nice_prefix()
            + [
                "xcrun",
                "clang",
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                str(PROBE_CPU_SRC),
                "-o",
                str(cls.binary),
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
        self.assertIn("#import <QuartzCore/QuartzCore.h>", src)
        self.assertIn("#import <AppKit/AppKit.h>", src)

        # Drawable-backed present path and synthetic MSL shader.
        self.assertIn("CAMetalLayer", src)
        self.assertIn("[CAMetalLayer layer]", src)
        self.assertIn("[layer nextDrawable]", src)
        self.assertIn("id<CAMetalDrawable> drawable", src)
        self.assertIn("[cb presentDrawable:drawable]", src)
        self.assertIn("MTLPixelFormatBGRA8Unorm", src)
        self.assertIn("present_vs", src)
        self.assertIn("present_fs", src)
        self.assertIn("vertex PresentOut present_vs", src)
        self.assertIn("device const PresentVertex *verts [[buffer(0)]]", src)
        self.assertIn("fragment float4 present_fs", src)
        self.assertIn("[[stage_in]]", src)
        self.assertIn("[[position]]", src)
        self.assertIn("newRenderPipelineStateWithDescriptor:", src)
        self.assertIn("renderCommandEncoderWithDescriptor:", src)
        self.assertIn("getBytes:", src)
        self.assertIn("present_requests=1", src)
        self.assertIn("expected=bgra_191_128_64_255", src)

        # Env telemetry and fail-closed CLI tokens.
        for key in (
            "NVMTL_RENDER_BACKEND",
            "NVMTL_RENDER_ALLOW_PROC",
            "NVMTL_NO_NATIVE_RENDER",
            "NVMTL_RENDER_G2",
            "NVMTL_RENDER_G2_AIR_NIR",
            "NVMTL_AIR_GRAPHICS_COMPILER",
            "NVMTL_RENDER_PRESENT",
        ):
            self.assertIn(key, src)
        for token in (
            "gpu_calls=0",
            "state=skipped",
            "state=refused",
            "reason=missing_i_understand_live_gpu",
            "--i-understand-live-gpu",
            "MODE=self-test",
            "MODE=validate-source",
            "present_gate",
            "headless_contract=",
            "windowed_contract=",
            "probe_present_contract",
            "--windowed",
            "NSWindow",
            "windowed_mode=",
            "windowed_contract_expected=",
            "windowed_native",
            "windowed_radv_fallback",
        ):
            self.assertIn(token, src)

        # Live device creation only inside live_main(), reached after the explicit ack gate.
        device_expr = "id<MTLDevice> device = MTLCreateSystemDefaultDevice();"
        self.assertEqual(src.count(device_expr), 1)
        live_def = src.index("static int live_main(")
        device_call = src.index(device_expr)
        main_def = src.index("int main(int argc, char **argv)")
        ack_gate = src.index("if (!ack_live)")
        main_live_call = src.index("return live_main(want_windowed);")
        self.assertLess(live_def, device_call)
        self.assertLess(device_call, main_def)
        self.assertLess(main_def, ack_gate)
        self.assertLess(ack_gate, main_live_call)

        # No live driver/system mutation paths or commands in the probe.
        for token in (
            "/Library/GPUBundles",
            "/System/Library",
            "/private/var/",
            "kmutil",
            "renamex_np",
            "nvrm610.conf",
            "codesign",
        ):
            self.assertNotIn(token, src)

        # The offline CLI is a separate pure-CPU translation unit: no ObjC or
        # framework imports, and it keeps the same pure contract/refusal tokens.
        cpu_src = self.cpu_source
        self.assertIn("SPDX-License-Identifier: MIT", cpu_src)
        for forbidden in (
            "#import",
            "#include <Metal",
            "#include <AppKit",
            "#include <QuartzCore",
            "#include <CoreGraphics",
            "#include <Foundation",
            "-framework",
            "MTLCreateSystemDefaultDevice",
            "[NSApplication",
            "[NSApp",
            "[NSWindow",
            "[CAMetalLayer",
            "@autoreleasepool",
            "id<MTL",
        ):
            self.assertNotIn(forbidden, cpu_src)
        for token in (
            "MODE=dry-run",
            "MODE=self-test",
            "MODE=validate-source",
            "gpu_calls=0",
            "state=refused",
            "reason=missing_i_understand_live_gpu",
            "reason=offline_cpu_probe_only",
            "--i-understand-live-gpu",
            "present_vs",
            "present_fs",
            "bgra_191_128_64_255",
        ):
            self.assertIn(token, cpu_src)

    def test_compiles_cleanly_with_zero_warnings(self):
        # Real Metal/AppKit module: compile + static linkage only (never run).
        self.assertEqual(self.build.returncode, 0, self.build.stderr)
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(self.real_binary.is_file())
        linkage = subprocess.check_output(
            ["otool", "-L", str(self.real_binary)], text=True, timeout=30
        )
        self.assertIn("/Metal.framework/", linkage)
        self.assertIn("/Foundation.framework/", linkage)
        self.assertIn("/QuartzCore.framework/", linkage)
        self.assertIn("/AppKit.framework/", linkage)
        self.assertNotIn("NVMTLDriver", linkage)
        self.assertNotIn("libnullarc_air_nir", linkage)

        # Pure-CPU offline CLI: clean build and zero forbidden framework links.
        self.assertEqual(self.cpu_build.returncode, 0, self.cpu_build.stderr)
        self.assertEqual(self.cpu_build.stderr.strip(), "")
        self.assertTrue(self.binary.is_file())
        self.assertNotEqual(self.binary, self.real_binary)
        cpu_linkage = subprocess.check_output(
            ["otool", "-L", str(self.binary)], text=True, timeout=30
        )
        low_linkage = cpu_linkage.lower()
        for bad in FORBIDDEN_FRAMEWORK_TOKENS:
            self.assertNotIn(bad, low_linkage)
        self.assertIn("/usr/lib/libSystem.B.dylib", cpu_linkage)
        cpu_undef = subprocess.check_output(
            ["nm", "-u", str(self.binary)], text=True, timeout=30
        ).lower()
        for bad in FORBIDDEN_FRAMEWORK_TOKENS + ("_dlopen", "_dlsym", "_objc_", "_cf", "_cg"):
            self.assertNotIn(bad, cpu_undef)

    def test_real_framework_module_is_build_only_and_never_executed(self):
        # Structural guard: the offline binary is the only probe executable
        # launched by this test file; the real framework module is referenced
        # only by the compiler and otool/nm static checks.
        test_src = Path(__file__).read_text(encoding="utf-8")
        self.assertIn("str(self.real_binary)", test_src)
        rb = "real" + "_binary"
        for pattern in (
            "[str(self." + rb + ")]",
            "[str(self." + rb + "),",
            "[str(self." + rb + ")] +",
            "str(self." + rb + "), \"",
        ):
            self.assertNotIn(pattern, test_src)
        self.assertTrue(self.real_binary.is_file())
        self.assertTrue(self.binary.is_file())

    def test_offline_process_load_records_have_no_metal_or_appkit(self):
        # Runtime dyld image load records for the actual offline process
        # (CPU-only binary): the image list must be non-empty, include
        # libSystem, and never include Metal/AppKit/QuartzCore/CoreGraphics/
        # Foundation or the Objective-C app framework classes.
        run = subprocess.run(
            [str(self.binary), "--load-record"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stderr, "")
        self.assertIn("MODE=load-record", run.stdout)
        self.assertIn("gpu_calls=0", run.stdout)
        self.assertIn("state=ok", run.stdout)
        load_lines = [
            ln.split("=", 1)[1]
            for ln in run.stdout.splitlines()
            if ln.startswith("load_record[")
        ]
        self.assertTrue(load_lines, run.stdout)
        low = "\n".join(load_lines).lower()
        for bad in FORBIDDEN_LOAD_TOKENS:
            self.assertNotIn(bad, low)
        self.assertIn("/usr/lib/libsystem.b.dylib", low)
        self.assertTrue(any("metal_native_present_probe_offline" in p for p in load_lines), load_lines)

    def test_offline_modes_never_touch_metal(self):
        for args, tokens in (
            (["--help"], ["--dry-run", "--self-test", "--validate-source", "--live",
                          "--i-understand-live-gpu", "--help"]),
            (["--dry-run"], ["MODE=dry-run", "gpu_calls=0", "state=skipped",
                             "scene=drawable_present", "layer=CAMetalLayer",
                             "drawable=nextDrawable", "present=presentDrawable:",
                             "present_requests=1", "present=NVMTL_RENDER_PRESENT=1",
                             "headless_contract=CAMetalLayer_no_window",
                             "windowed_contract=CAMetalLayer_attached",
                             "target=64x64", "pixels=4096"]),
            (["--self-test"], ["MODE=self-test", "gpu_calls=0", "state=ok", "checks="]),
            (["--validate-source"], ["MODE=validate-source", "gpu_calls=0", "state=ok"]),
            (["--dry-run", "--windowed"], ["MODE=dry-run", "gpu_calls=0", "state=skipped",
                                           "windowed=1", "windowed_mode=1",
                                           "windowed_contract_expected=windowed_radv_fallback",
                                           "window_size=64x64", "framebufferOnly=NO"]),
            (["--self-test", "--windowed"], ["MODE=self-test", "gpu_calls=0", "state=ok",
                                             "windowed=1", "checks="]),
        ):
            run = subprocess.run(
                [str(self.binary)] + args,
                capture_output=True,
                text=True,
                timeout=15,
                env=clean_env(),
            )
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stderr, "")
            for tok in tokens:
                self.assertIn(tok, run.stdout)
            self.assertNotIn("MODE=live", run.stdout)
            self.assertNotIn("gpu_calls=1", run.stdout)

        self_ok = re.search(r"checks=(\d+) passed=(\d+)", subprocess.run(
            [str(self.binary), "--self-test"], capture_output=True, text=True, timeout=15,
            env=clean_env()).stdout)
        self.assertIsNotNone(self_ok)
        self.assertEqual(self_ok.group(1), self_ok.group(2))
        self.assertGreater(int(self_ok.group(1)), 8)

    def test_dry_run_env_modes(self):
        dry_control = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True, text=True, timeout=15, env=clean_env(),
        )
        self.assertEqual(dry_control.returncode, 0, dry_control.stderr)
        for tok in (
            "NVMTL_RENDER_BACKEND=(unset)",
            "NVMTL_RENDER_ALLOW_PROC=(unset)",
            "NVMTL_NO_NATIVE_RENDER=(unset)",
            "NVMTL_RENDER_G2=(unset)",
            "NVMTL_RENDER_PRESENT=(unset)",
            "render_mode=control",
            "present_gate=off",
        ):
            self.assertIn(tok, dry_control.stdout)

        env_optin = clean_env(
            {
                "NVMTL_RENDER_BACKEND": "native",
                "NVMTL_RENDER_ALLOW_PROC": "metal_native_present_probe",
                "NVMTL_NO_NATIVE_RENDER": "0",
                "NVMTL_RENDER_G2": "1",
                "NVMTL_RENDER_G2_AIR_NIR": "1",
                "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
                "NVMTL_RENDER_PRESENT": "1",
            }
        )
        dry_optin = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True, text=True, timeout=15, env=env_optin,
        )
        self.assertEqual(dry_optin.returncode, 0, dry_optin.stderr)
        self.assertEqual(dry_optin.stderr, "")
        for tok in (
            "NVMTL_RENDER_BACKEND=native",
            "NVMTL_RENDER_ALLOW_PROC=metal_native_present_probe",
            "NVMTL_RENDER_G2=1",
            "NVMTL_AIR_GRAPHICS_COMPILER=nir",
            "NVMTL_RENDER_G2_AIR_NIR=1",
            "NVMTL_RENDER_PRESENT=1",
            "render_mode=optin",
            "present_gate=on",
        ):
            self.assertIn(tok, dry_optin.stdout)
        self.assertNotIn("MODE=live", dry_optin.stdout)

        env_kill = dict(env_optin)
        env_kill["NVMTL_NO_NATIVE_RENDER"] = "1"
        dry_kill = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True, text=True, timeout=15, env=env_kill,
        )
        self.assertEqual(dry_kill.returncode, 0, dry_kill.stderr)
        self.assertIn("NVMTL_NO_NATIVE_RENDER=1", dry_kill.stdout)
        self.assertIn("render_mode=control", dry_kill.stdout)

        env_gate_off = dict(env_optin)
        env_gate_off["NVMTL_RENDER_PRESENT"] = "yes"
        dry_gate_off = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True, text=True, timeout=15, env=env_gate_off,
        )
        self.assertEqual(dry_gate_off.returncode, 0, dry_gate_off.stderr)
        self.assertIn("present_gate=off", dry_gate_off.stdout)

        dry_win = subprocess.run(
            [str(self.binary), "--dry-run", "--windowed"],
            capture_output=True, text=True, timeout=15, env=env_optin,
        )
        self.assertEqual(dry_win.returncode, 0, dry_win.stderr)
        self.assertIn("windowed=1", dry_win.stdout)
        self.assertIn("windowed_contract_expected=windowed_native", dry_win.stdout)

        dry_win_off = subprocess.run(
            [str(self.binary), "--dry-run", "--windowed"],
            capture_output=True, text=True, timeout=15, env=clean_env(),
        )
        self.assertEqual(dry_win_off.returncode, 0, dry_win_off.stderr)
        self.assertIn("windowed_contract_expected=windowed_radv_fallback", dry_win_off.stdout)

    def test_live_requires_explicit_ack_and_usage_errors(self):
        refused = subprocess.run(
            [str(self.binary), "--live", "--windowed"],
            capture_output=True, text=True, timeout=15, env=clean_env(),
        )
        self.assertEqual(refused.returncode, 3, refused.stderr)
        self.assertEqual(refused.stderr, "")
        self.assertIn("MODE=live", refused.stdout)
        self.assertIn("gpu_calls=0", refused.stdout)
        self.assertIn("state=refused", refused.stdout)
        self.assertIn("reason=missing_i_understand_live_gpu", refused.stdout)
        self.assertNotIn("MODE=dry-run", refused.stdout)

        # Even with the explicit ack token, the pure-CPU offline binary must
        # fail closed without creating a Metal device or running the real module.
        acked = subprocess.run(
            [str(self.binary), "--live", "--i-understand-live-gpu", "--windowed"],
            capture_output=True, text=True, timeout=15, env=clean_env(),
        )
        self.assertEqual(acked.returncode, 4, acked.stderr)
        self.assertEqual(acked.stderr, "")
        self.assertIn("MODE=live", acked.stdout)
        self.assertIn("gpu_calls=0", acked.stdout)
        self.assertIn("state=refused", acked.stdout)
        self.assertIn("reason=offline_cpu_probe_only", acked.stdout)
        self.assertNotIn("state=starting", acked.stdout)
        self.assertNotIn("gpu_calls=1", acked.stdout)

        for argv in (
            ["--live", "--dry-run"],
            ["--self-test", "--validate-source"],
            ["--dry-run", "--i-understand-live-gpu"],
            ["--self-test", "--i-understand-live-gpu"],
            [],
            ["--bogus"],
        ):
            bad = subprocess.run(
                [str(self.binary)] + argv,
                capture_output=True, text=True, timeout=15, env=clean_env(),
            )
            self.assertEqual(bad.returncode, 2, f"argv={argv} stderr={bad.stderr}")


if __name__ == "__main__":
    unittest.main()
