#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 13 W13-NM2 (Item 244) offline simulation, load guard & contract tests.

Verifies:
  1. The shared header nvmtl_present_window_attach.h keeps the production
     classification order (WindowServer, superlayer/delegate, main-thread-only
     NSApp window/NSView ownership, non-AppKit CGWindowList fallback) and only
     exposes optional test hooks under NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS.
  2. Driver wiring/commit re-check in NVMTLObjects.m/h + NVMTLEventSync.m is
     unchanged and kKextBuild stays 36.
  3. The offline test is a pure-CPU simulation that reuses the production
     classification with fake runtime objects and injected queries: no AppKit,
     QuartzCore, CoreGraphics, Foundation, CoreFoundation, or Metal linkage and
     no real NSWindow/CAMetalLayer/WindowServer process name.
  4. The original real-window AppKit/QuartzCore test exists only as a
     module behind a pure-libSystem launcher that refuses before resolving or
     loading frameworks. It is not wired into the default target, the offline
     target, NATIVE_METAL_ALL_TARGETS, or the offline CI catalog. A harmless
     stand-in module proves missing/wrong/correct token handling and missing
     module failures without executing the real AppKit payload.
  5. Static link/entry preflight (otool -L + nm) rejects forbidden direct or
     transitive framework links and missing detection data; the simulated
     binary has a runtime dyld load-record guard for itself and a child process
     plus harmless violation/missing fixtures that must fail.
  6. The Python preflight evaluator, simulated binaries, CLI variants, and
     contract assertions all pass without executing old GPU/WindowServer paths.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def _make_assignment(text: str, name: str) -> str:
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if "=" in line and line.split("=", 1)[0].strip() == name:
            out = [line]
            j = i
            while out and out[-1].rstrip().endswith("\\"):
                j += 1
                if j >= len(lines):
                    break
                out.append(lines[j])
            return "\n".join(out)
    return ""


HEADER = "src/nmplugin/nvmtl_present_window_attach.h"
OBJC_M = "src/nmplugin/NVMTLObjects.m"
OBJC_H = "src/nmplugin/NVMTLObjects.h"
EVENT_SYNC = "src/nmplugin/NVMTLEventSync.m"
TEST_M = "tests/test_wave13_nm2_window_attach.m"
TEST_MANUAL_MODULE = "tests/test_wave13_nm2_window_attach_real_window.m"
TEST_MANUAL_LAUNCHER = "tests/test_wave13_nm2_window_attach_manual.c"
MAKEFILE = "Makefile"
CI = "tools/nullarc_offline_ci.py"
DOC = "docs/wave13-nm2-windowed-present-attach-fix.md"

SIM_BIN = "build/tests/test_wave13_nm2_window_attach"
SIM_CLI_BIN = "build/tests/test_wave13_nm2_window_attach_cli"
MANUAL_LAUNCHER_BIN = "build/tests/test_wave13_nm2_window_attach_manual"
MANUAL_MODULE_BIN = "build/tests/test_wave13_nm2_window_attach_real_window.dylib"
OLD_MANUAL_PAYLOAD_BIN = "build/tests/test_wave13_nm2_window_attach_manual_payload"
MANUAL_MODULE_SYMBOL = "w13_real_window_module_main"

AUTH_TOKEN = "--i-authorize-real-window-test"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


# Direct-link preflight policy for simulated pure-CPU binaries.
ALLOWED_DIRECT_LIBS = (
    "/usr/lib/libSystem.B.dylib",
    "/usr/lib/libobjc.A.dylib",
    "/usr/lib/libc++.1.dylib",
    "/usr/lib/libc++abi.dylib",
)
ALLOWED_RPATH_LIB_PREFIXES = (
    "@rpath/libclang_rt.",
)
FORBIDDEN_LINK_TOKENS = (
    "appkit",
    "quartzcore",
    "coregraphics",
    "corefoundation",
    "foundation",
    "metal",
    "metalkit",
    "metalperformanceshaders",
    "iokit",
    "ioaccelerator",
    "opengl",
    "opencl",
    "iosurface",
    "videotoolbox",
    "corevideo",
    "coremedia",
    "coreimage",
    "coreaudio",
    "skylight",
    "coredisplay",
    "coreservices",
    "security.framework",
    "systemconfiguration",
    "cfnetwork",
    "accelerate",
    "gpucompiler",
    "nvmtldriver",
    "phxaccel",
    "phxbringup",
    "libphx",
    "vulkan",
    "turnip",
    "radv",
    "llvm",
    "nvrm",
)
FORBIDDEN_SYMBOL_TOKENS = (
    "nsapplication",
    "nswindow",
    "nsview",
    "nsrunloop",
    "nsdate",
    "nsapp",
    "cametallayer",
    "cgwindow",
    "cgsession",
    "cgdisplay",
    "cgcontext",
    "mtlcreate",
    "mtldevice",
    "mtlcommand",
    "mtltexture",
    "quartzcore",
    "appkit",
    "cfarray",
    "cfdictionary",
    "cfnumber",
    "cfrelease",
    "cfgettypeid",
    "cfstring",
    "cfrunloop",
    "nvmtldriver",
    "phxaccel",
    "phxbringup",
    "vulkan",
    "turnip",
    "radv",
    "llvm",
    "dlopen",
)


def _ci_contains(text: str, token: str) -> bool:
    return token.lower() in text.lower()


def is_allowed_direct_lib(lib_path: str) -> bool:
    p = lib_path.strip()
    if p in ALLOWED_DIRECT_LIBS:
        return True
    return any(p.startswith(prefix) for prefix in ALLOWED_RPATH_LIB_PREFIXES)


def evaluate_preflight(
    linked_libs: list[str] | None,
    undefined_symbols: list[str] | None,
    defined_symbols: list[str] | None,
    allow_dynamic_loader: bool = False,
) -> list[str]:
    """Evaluate parsed link/entry records; return a list of refusal reasons.

    Missing/empty detection data is an error: silent passes are never allowed.
    The simulated pure-CPU binaries must not use dlopen; only the explicitly
    authorized libSystem-only manual launcher may resolve its adjacent module
    after token confirmation (allow_dynamic_loader=True).
    """
    allowed_loader_symbols = {"_dlopen", "_dlsym", "_dlerror", "_dlclose"}
    errors: list[str] = []
    if not linked_libs:
        errors.append("missing otool -L direct-link records")
    else:
        for lib in linked_libs:
            if not lib:
                errors.append("empty direct-link record")
                continue
            if any(_ci_contains(lib, tok) for tok in FORBIDDEN_LINK_TOKENS):
                errors.append(f"forbidden direct framework/library link: {lib}")
                continue
            if not is_allowed_direct_lib(lib):
                errors.append(f"unexpected direct linked library (allowlist): {lib}")
        if not any(lib.strip() == "/usr/lib/libSystem.B.dylib" for lib in linked_libs):
            errors.append("missing /usr/lib/libSystem.B.dylib direct link")

    if undefined_symbols is None:
        errors.append("missing nm -u undefined-symbol records")
    elif len(undefined_symbols) == 0:
        errors.append("empty nm -u undefined-symbol records")
    else:
        for sym in undefined_symbols:
            if not sym:
                errors.append("empty undefined-symbol record")
                continue
            low = sym.lower()
            if low.startswith("_objc_class_$_") or low == "_nsapp":
                errors.append(f"forbidden Objective-C framework class symbol: {sym}")
                continue
            if any(tok in low for tok in FORBIDDEN_SYMBOL_TOKENS):
                if allow_dynamic_loader and low in allowed_loader_symbols:
                    continue
                errors.append(f"forbidden framework/driver symbol: {sym}")
                continue
            if low.startswith("_cf") or low.startswith("_cg") or low.startswith("_mtl"):
                errors.append(f"forbidden CoreFoundation/CoreGraphics/Metal symbol: {sym}")

    if defined_symbols is None:
        errors.append("missing nm -gU defined-entry records")
    elif "_main" not in defined_symbols:
        errors.append("missing _main entry symbol")
    return errors


def parse_otool_l(path: Path) -> list[str] | None:
    proc = subprocess.run(
        ["nice", "-n", "15", "otool", "-L", str(path)],
        capture_output=True, text=True, timeout=30, cwd=str(ROOT),
    )
    if proc.returncode != 0 or not proc.stdout.strip():
        return None
    lines = proc.stdout.splitlines()[1:]
    libs: list[str] = []
    for line in lines:
        stripped = line.strip()
        if not stripped:
            continue
        # "<path> (compatibility version ...)" -> take first token.
        token = stripped.split(" ", 1)[0].rstrip(":")
        if token:
            libs.append(token)
    return libs


def parse_nm(path: Path, flags: list[str]) -> list[str] | None:
    proc = subprocess.run(
        ["nice", "-n", "15", "nm", *flags, str(path)],
        capture_output=True, text=True, timeout=30, cwd=str(ROOT),
    )
    if proc.returncode != 0 or not proc.stdout.strip():
        return None
    syms: list[str] = []
    for line in proc.stdout.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        parts = stripped.split()
        token = parts[-1]
        if token.startswith("_"):
            syms.append(token)
    return syms


def preflight_binary(path: Path, allow_dynamic_loader: bool = False) -> list[str]:
    if not path.is_file():
        return [f"missing binary: {path}"]
    linked = parse_otool_l(path)
    undef = parse_nm(path, ["-u"])
    defined = parse_nm(path, ["-gU"])
    return evaluate_preflight(linked, undef, defined, allow_dynamic_loader=allow_dynamic_loader)


def assert_preflight_ok(
    testcase: unittest.TestCase, path: Path, allow_dynamic_loader: bool = False
) -> None:
    errors = preflight_binary(path, allow_dynamic_loader=allow_dynamic_loader)
    testcase.assertEqual(errors, [], f"preflight failed for {path}:\n" + "\n".join(errors))


def ensure_built(target: str) -> None:
    proc = subprocess.run(
        ["nice", "-n", "15", "make", "-j1", target],
        capture_output=True, text=True, timeout=180, cwd=str(ROOT), env=clean_env(),
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"make -j1 {target} failed (rc={proc.returncode})\n{proc.stdout}\n{proc.stderr}"
        )


class Wave13Nm2Tests(unittest.TestCase):
    def test_header_classification_order_and_safety(self) -> None:
        h = read(HEADER)
        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", h)
        self.assertIn("#pragma once", h)
        # The driver bundle must not import or link AppKit; NSApp is resolved dynamically.
        self.assertNotIn("#import <AppKit", h)
        self.assertNotIn("#include <AppKit", h)
        self.assertIn("NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS", h)
        self.assertIn("nvmtl_present_test_lookup_class", h)
        self.assertIn("nvmtl_present_test_cg_window_owner_pid", h)
        self.assertIn("pthread_main_np", h)
        # Production-only dynamic resolution tokens remain intact.
        self.assertIn('nvmtl_present_lookup_class("NSApplication")', h)
        self.assertIn('dlsym(RTLD_DEFAULT, "NSApp")', h)
        self.assertIn("objc_getClass(name)", h)
        self.assertIn("__atomic_load_n", h)
        self.assertIn('getprogname()', h)
        # Fast path 1: WindowServer.
        self.assertIn('strcmp(pn, "WindowServer") == 0', h)
        # Fast path 2: superlayer chain + delegate NSView.window (main thread only).
        self.assertIn('sel_registerName("superlayer")', h)
        self.assertIn('nvmtl_present_msg_id(del, "window")', h)
        # Fast path 3: NSApp windows -> contentView/subviews -> NSView.layer pointer identity.
        for tok in (
            'nvmtl_present_msg_id(app, "windows")',
            'nvmtl_present_msg_id(win, "contentView")',
            'nvmtl_present_msg_id(view, "layer")',
            'nvmtl_present_msg_id(view, "subviews")',
            '"isVisible"',
            '"windowNumber"',
        ):
            self.assertIn(tok, h)
        # NSApp exists => authoritative per-layer result; CGWindowList only for non-AppKit hosts.
        self.assertIn("if (app_holds > 0) return 1;", h)
        self.assertIn("if (app_holds == 0) return 0;", h)
        self.assertIn("CGWindowListCopyWindowInfo", h)
        self.assertIn("kCGWindowOwnerPID", h)
        # Off-main thread must not query AppKit: fail closed.
        self.assertIn("if (!nvmtl_present_on_main_thread()) return 0;", h)

    def test_driver_wiring_and_commit_recheck(self) -> None:
        m = read(OBJC_M)
        h = read(OBJC_H)
        ev = read(EVENT_SYNC)
        self.assertIn('#include "nvmtl_present_window_attach.h"', m)
        self.assertIn("_presentDrawableLayer", h)
        self.assertIn("_presentDrawableLayer = nvmtl_present_drawable_layer(drawable);", m)
        self.assertIn("_presentWindowAttached = nvmtl_present_drawable_window_attached(drawable) ? YES : NO;", m)
        self.assertIn("nvmtl_present_layer_window_attached(_presentDrawableLayer)", m)
        self.assertIn("_presentDrawableLayer = nil;", m)
        self.assertIn("_presentDrawableLayer = nil;", ev)
        self.assertIn("_presentWindowAttached = NO;", ev)
        # Native present still routes through the window-attached gate.
        self.assertIn(
            "nvmtl_present_native_execute_ex(&pt, &d, _presentFenceVa, _presentFenceSeq, 0, window_attached,", m
        )
        self.assertIn("const int window_attached = _presentWindowAttached ? 1 : 0;", m)
        self.assertIn("headless_rejects=%llu", m)
        # Commit re-check happens on the opt-in native-present path only.
        commit = m[m.index("- (void)commit {"):]
        self.assertIn("if (_hasPresentDesc && !_presentWindowAttached && _presentDrawableLayer)", commit[:800])

    def test_simulated_test_reuses_production_logic_on_cpu(self) -> None:
        t = read(TEST_M)
        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", t)
        self.assertIn('#include "../src/nmplugin/nvmtl_present_window_attach.h"', t)
        self.assertIn("#define NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS 1", t)
        for tok in (
            "nvmtl_present_drawable_window_attached",
            "nvmtl_present_layer_window_attached",
            "nvmtl_present_on_main_thread",
            "nvmtl_present_appkit_windows_hold_layer",
            "nvmtl_present_test_progname",
            "nvmtl_present_test_lookup_class",
            "nvmtl_present_test_nsapp",
            "nvmtl_present_test_cg_window_owner_pid",
            "test_headless_before_appkit",
            "test_headless_with_appkit_simulated",
            "test_unrelated_window_no_false_positive",
            "test_first_frame_and_after_runloop",
            "test_cli_fallback",
            "test_window_server_simulated_identity",
            "test_rejection_negative_cases",
            "pthread_create",
            "pthread_main_np",
            "W13_CLI_ONLY",
            "--emit-load-records",
            "--load-fixture-harmless",
            "--load-fixture-violation",
            "--load-fixture-missing",
            "--load-fixture-child-error",
            "_dyld_image_count",
            "_dyld_get_image_name",
            "w13_load_records_verdict",
            "W13_LOAD_FORBIDDEN",
            "W13_LOAD_MISSING",
        ):
            self.assertIn(tok, t)
        # No framework headers/classes/real-window initialization in the offline test.
        for forbidden in (
            "#import <AppKit",
            "#import <QuartzCore",
            "#import <CoreGraphics",
            "#import <Foundation",
            "#import <Metal",
            "#include <AppKit",
            "[NSApplication",
            "[NSApp",
            "[NSWindow",
            "[NSView",
            "[CAMetalLayer",
            "orderFront",
            "CGSessionCopyCurrentDictionary",
            "dlopen(",
            "-framework",
        ):
            self.assertNotIn(forbidden, t)

    def test_manual_real_window_entry_is_authorized_and_isolated(self) -> None:
        launcher = read(TEST_MANUAL_LAUNCHER)
        module = read(TEST_MANUAL_MODULE)
        mk = read(MAKEFILE)
        ci = read(CI)

        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", launcher)
        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", module)
        self.assertIn(AUTH_TOKEN, launcher)
        self.assertIn(AUTH_TOKEN, module)
        # Launcher refuses before any path resolution/dlopen and never execs.
        self.assertLess(launcher.index(AUTH_TOKEN), launcher.index("_NSGetExecutablePath"))
        self.assertLess(launcher.index("REFUSED before loading"), launcher.index("_NSGetExecutablePath"))
        self.assertLess(launcher.index(AUTH_TOKEN), launcher.index("dlopen("))
        self.assertIn("test_wave13_nm2_window_attach_real_window.dylib", launcher)
        self.assertNotIn("execv(", launcher)
        self.assertNotIn("execve(", launcher)
        self.assertNotIn("posix_spawn", launcher)

        # Module retains the real AppKit/QuartzCore scenarios, is not an
        # executable, exports a module entry, and gates entry before AppKit.
        self.assertIn("#import <AppKit/AppKit.h>", module)
        self.assertIn("#import <QuartzCore/QuartzCore.h>", module)
        self.assertIn("[NSApplication sharedApplication]", module)
        self.assertIn("orderFront:nil", module)
        self.assertIn(MANUAL_MODULE_SYMBOL, module)
        self.assertNotIn("int main(", module)
        self.assertLess(module.index(AUTH_TOKEN), module.index("[NSApplication sharedApplication]"))
        self.assertLess(module.index("REFUSED (missing explicit"), module.index("[NSApplication sharedApplication]"))

        # Default target/test deps, offline target, aggregate and CI may only
        # select the simulated test; manual targets are unreachable.
        self.assertIn("all: test", mk)
        self.assertRegex(mk, r"(?m)^test:\s")
        self.assertNotIn("test_wave13_nm2_window_attach_manual", _make_assignment(mk, "TESTS"))
        self.assertNotIn("test_wave13_nm2_window_attach_real_window", _make_assignment(mk, "TESTS"))
        start = mk.index("NATIVE_METAL_ALL_TARGETS =")
        end = mk.index(".PHONY: test-native-all")
        aggregate = mk[start:end]
        self.assertIn("test-wave13-nm2", aggregate)
        self.assertNotIn("test-wave13-nm2-real-window-manual", aggregate)
        for forbidden in (
            "test_wave13_nm2_window_attach_manual",
            "test_wave13_nm2_window_attach_real_window",
            "manual_payload",
        ):
            self.assertNotIn(forbidden, aggregate)
            self.assertNotIn(forbidden, ci)
        self.assertNotIn("manual_payload", mk)
        self.assertNotIn(OLD_MANUAL_PAYLOAD_BIN, ci)

        target_block = mk[mk.index(".PHONY: test-wave13-nm2\n"):mk.index(".PHONY: test-wave13-nm2-real-window-manual")]
        self.assertIn("--preflight-linkage ./$(TEST_BIN_DIR)/test_wave13_nm2_window_attach", target_block)
        self.assertIn("--preflight-linkage ./$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_cli", target_block)
        self.assertNotIn("manual", target_block)
        self.assertNotIn("real_window", target_block)
        self.assertNotIn("--i-authorize-real-window-test\"", target_block)
        for framework in ("AppKit", "QuartzCore", "CoreGraphics", "Foundation", "Metal"):
            self.assertNotIn(f"-framework {framework}", target_block)

        self.assertIn("test-wave13-nm2-real-window-manual", mk)
        manual_block = mk[mk.index(".PHONY: test-wave13-nm2-real-window-manual"):]
        manual_block = manual_block[:manual_block.index("\n\n", 0) if "\n\n" in manual_block else len(manual_block)]
        # Manual target is build-only: no direct execution recipe line.
        for line in manual_block.splitlines():
            if line.startswith("\t") and not line.lstrip().startswith(("@echo", "echo")):
                self.fail(f"manual target must be build-only, found recipe: {line!r}")

        module_target = mk[mk.index("$(TEST_BIN_DIR)/test_wave13_nm2_window_attach_real_window.dylib:"):]
        module_target = module_target[:module_target.index("\n\n", 0) if "\n\n" in module_target else len(module_target)]
        self.assertIn("-dynamiclib", module_target)
        for framework in ("AppKit", "QuartzCore", "CoreGraphics", "Foundation"):
            self.assertIn(f"-framework {framework}", module_target)
        for forbidden in ("vulkan", "turnip", "radv", "llvm", "nvmtldriver", "phxaccel", "phxbringup", "libphx"):
            self.assertNotIn(forbidden, module_target.lower())

        self.assertIn("wave13-nm2-windowed-present-attach-fix", ci)
        self.assertIn('command=("make", "-j1", "test-wave13-nm2")', ci)
        self.assertNotIn(MANUAL_LAUNCHER_BIN, ci)
        self.assertNotIn(MANUAL_MODULE_BIN, ci)

    def test_offline_target_and_aggregate_selection(self) -> None:
        mk = read(MAKEFILE)
        self.assertIn("test-wave13-nm2", mk)
        self.assertIn("test_wave13_nm2_window_attach.m", mk)
        self.assertIn("test_wave13_nm2_window_attach_cli", mk)
        self.assertIn("test_wave13_nm2_window_attach_fix.py", mk)
        self.assertIn("test-wave13-nm2", mk[mk.index("NATIVE_METAL_ALL_TARGETS ="):])
        ci = read(CI)
        self.assertIn("wave13-nm2-windowed-present-attach-fix", ci)
        self.assertIn("test-wave13-nm2", ci)
        self.assertIn("wave12-nm1", ci)

    def test_doc_and_no_kernel_change(self) -> None:
        doc = read(DOC)
        for tok in (
            "NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE",
            "0x200000",
            "orderFront",
            "superlayer",
            "NSApp",
            "CGWindowListCopyWindowInfo",
            "window_attached=1",
            "headless_rejects=1",
            "false positive",
            "kKextBuild=36",
            "NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS",
            "test-wave13-nm2-real-window-manual",
            "--i-authorize-real-window-test",
            "offline load-record guard",
            "PhxAccel",
            "test_wave13_nm2_window_attach_real_window.dylib",
            "w13_real_window_module_main",
            "dlopen",
            "stand-in",
            "PHX_SOAK_METAL_BIN",
            "PHX_SOAK_VCN_SCRIPT",
        ):
            self.assertIn(tok, doc)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")

    def test_preflight_evaluator_rejects_violations_and_missing_data(self) -> None:
        harmless_libs = [
            "/usr/lib/libSystem.B.dylib",
            "/usr/lib/libobjc.A.dylib",
            "@rpath/libclang_rt.asan_osx_dynamic.dylib",
        ]
        harmless_undef = ["_main", "_objc_msgSend", "_dyld_image_count", "_pthread_main_np"]
        harmless_defined = ["__mh_execute_header", "_main"]
        self.assertEqual(evaluate_preflight(harmless_libs, harmless_undef, harmless_defined), [])

        # Simulated forbidden links (harmless fixture data only).
        for bad_lib in (
            "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit",
            "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore",
            "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation",
            "/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics",
            "/System/Library/Frameworks/Metal.framework/Versions/A/Metal",
            "/Library/GPUBundles/nvmtl/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
            "/System/Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel",
            "/opt/local/lib/libvulkan.dylib",
        ):
            with self.subTest(bad_lib=bad_lib):
                errs = evaluate_preflight(harmless_libs + [bad_lib], harmless_undef, harmless_defined)
                self.assertTrue(errs, f"expected preflight rejection for {bad_lib}")

        for bad_sym in (
            "_OBJC_CLASS_$_NSWindow",
            "_OBJC_CLASS_$_CAMetalLayer",
            "_MTLCreateSystemDefaultDevice",
            "_CGWindowListCopyWindowInfo",
            "_CFArrayGetCount",
            "_CFRelease",
            "_dlopen",
            "_PhxAccelOpen",
            "radv_foo",
        ):
            with self.subTest(bad_sym=bad_sym):
                errs = evaluate_preflight(harmless_libs, harmless_undef + [bad_sym], harmless_defined)
                self.assertTrue(errs, f"expected preflight rejection for {bad_sym}")

        # Missing detection data must fail closed.
        self.assertTrue(evaluate_preflight(None, harmless_undef, harmless_defined))
        self.assertTrue(evaluate_preflight([], harmless_undef, harmless_defined))
        self.assertTrue(evaluate_preflight(harmless_libs, None, harmless_defined))
        self.assertTrue(evaluate_preflight(harmless_libs, [], harmless_defined))
        self.assertTrue(evaluate_preflight(harmless_libs, harmless_undef, None))
        self.assertTrue(evaluate_preflight(harmless_libs, harmless_undef, ["__mh_execute_header"]))
        self.assertTrue(evaluate_preflight(harmless_libs + ["/custom/unknown.dylib"], harmless_undef, harmless_defined))

        # The libSystem-only manual launcher may resolve its adjacent module
        # with dlopen after token confirmation; simulation still rejects dlopen
        # and the launcher still rejects forbidden framework symbols.
        loader_syms = harmless_undef + ["_dlopen", "_dlsym", "_dlerror", "_dlclose"]
        self.assertTrue(evaluate_preflight(harmless_libs, loader_syms, harmless_defined))
        self.assertEqual(
            evaluate_preflight(harmless_libs, loader_syms, harmless_defined, allow_dynamic_loader=True),
            [],
        )
        self.assertTrue(
            evaluate_preflight(
                harmless_libs, loader_syms + ["_OBJC_CLASS_$_NSWindow"], harmless_defined,
                allow_dynamic_loader=True,
            )
        )

    def test_simulated_binaries_preflight_and_run(self) -> None:
        for target in (f"{SIM_BIN}", f"{SIM_CLI_BIN}"):
            if not (ROOT / target).is_file():
                ensure_built(target)
        for bin_rel in (SIM_BIN, SIM_CLI_BIN):
            path = ROOT / bin_rel
            assert_preflight_ok(self, path)
            run = subprocess.run(
                ["nice", "-n", "15", str(path)],
                capture_output=True, text=True, timeout=60, env=clean_env(),
                cwd=str(ROOT),
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("test_wave13_nm2_window_attach: ", run.stdout)
            self.assertIn("0 failed", run.stdout)
            self.assertNotIn("SKIP", run.stdout)
            if bin_rel == SIM_CLI_BIN:
                self.assertIn("CLI-only simulated variant", run.stdout)

    def test_manual_launcher_refuses_before_loading_frameworks(self) -> None:
        ensure_built(MANUAL_LAUNCHER_BIN)
        assert_preflight_ok(self, ROOT / MANUAL_LAUNCHER_BIN, allow_dynamic_loader=True)
        undef = parse_nm(ROOT / MANUAL_LAUNCHER_BIN, ["-u"]) or []
        self.assertIn("_dlopen", undef)
        for forbidden_exec in ("_execv", "_execve", "_execvp", "_execvpe", "_posix_spawn", "_fork"):
            self.assertNotIn(forbidden_exec, undef)
        for args in ([], ["--help"], ["--authorize"], ["--i-authorize-real-window"]):
            with self.subTest(args=args):
                run = subprocess.run(
                    ["nice", "-n", "15", str(ROOT / MANUAL_LAUNCHER_BIN), *args],
                    capture_output=True, text=True, timeout=30, env=clean_env(),
                    cwd=str(ROOT),
                )
                self.assertEqual(run.returncode, 3, run.stdout + run.stderr)
                self.assertEqual(run.stdout, "")
                self.assertIn("REFUSED before loading", run.stderr)
                self.assertIn(AUTH_TOKEN, run.stderr)

    def test_manual_launcher_standin_module_missing_wrong_correct_and_no_module(self) -> None:
        ensure_built(MANUAL_LAUNCHER_BIN)
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            launcher = tmp / "test_wave13_nm2_window_attach_manual"
            shutil.copy2(ROOT / MANUAL_LAUNCHER_BIN, launcher)
            marker = tmp / "standin.log"
            src = tmp / "standin.c"
            src.write_text(
                "/* Harmless stand-in module: no AppKit/QuartzCore/Metal. */\n"
                "#include <stdio.h>\n"
                "#include <stdlib.h>\n"
                f"int {MANUAL_MODULE_SYMBOL}(int argc, char **argv) {{\n"
                "    const char *log = getenv(\"W13_STANDIN_LOG\");\n"
                "    if (!log) return 9;\n"
                "    FILE *f = fopen(log, \"a\");\n"
                "    if (!f) return 9;\n"
                "    fprintf(f, \"argc=%d\\n\", argc);\n"
                "    for (int i = 0; i < argc; i++) fprintf(f, \"argv%d=%s\\n\", i, argv[i]);\n"
                "    fclose(f);\n"
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            module = tmp / "test_wave13_nm2_window_attach_real_window.dylib"
            build = subprocess.run(
                [
                    "nice", "-n", "15", "xcrun", "clang", "-dynamiclib",
                    "-Wall", "-Wextra", "-Werror", "-O0", "-g",
                    str(src), "-o", str(module),
                ],
                capture_output=True, text=True, timeout=60, cwd=str(ROOT),
            )
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            env = clean_env({"W13_STANDIN_LOG": str(marker)})

            # Missing/wrong confirmation: refuse before dlopen and never invoke stand-in.
            for args in ([], ["--help"], ["--i-authorize-real-window"], [AUTH_TOKEN + "-typo"]):
                with self.subTest(refusal=args):
                    run = subprocess.run(
                        ["nice", "-n", "15", str(launcher), *args],
                        capture_output=True, text=True, timeout=30, env=env, cwd=str(tmp),
                    )
                    self.assertEqual(run.returncode, 3, run.stdout + run.stderr)
                    self.assertEqual(run.stdout, "")
                    self.assertIn("REFUSED before loading", run.stderr)
                    self.assertFalse(marker.exists(), "refusal must not load/invoke the module")

            # Correct confirmation: libSystem launcher dlopens the harmless
            # stand-in module next to itself (never the real AppKit module).
            run = subprocess.run(
                ["nice", "-n", "15", str(launcher), AUTH_TOKEN, "--harmless-arg"],
                capture_output=True, text=True, timeout=30, env=env, cwd=str(tmp),
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertEqual(run.stdout, "")
            self.assertTrue(marker.exists(), "stand-in module was not invoked")
            lines = marker.read_text(encoding="utf-8").splitlines()
            self.assertEqual(lines[0], "argc=3")
            self.assertEqual(lines[1], f"argv0={launcher}")
            self.assertEqual(lines[2], f"argv1={AUTH_TOKEN}")
            self.assertEqual(lines[3], "argv2=--harmless-arg")

            # Missing module injection: fail closed with no marker write.
            module.unlink()
            marker2 = tmp / "standin-missing.log"
            env2 = clean_env({"W13_STANDIN_LOG": str(marker2)})
            run = subprocess.run(
                ["nice", "-n", "15", str(launcher), AUTH_TOKEN],
                capture_output=True, text=True, timeout=30, env=env2, cwd=str(tmp),
            )
            self.assertEqual(run.returncode, 4, run.stdout + run.stderr)
            self.assertIn("dlopen(", run.stderr)
            self.assertIn("failed", run.stderr)
            self.assertFalse(marker2.exists())


def _cli_main(argv: list[str]) -> int:
    if len(argv) >= 2 and argv[1] == "--preflight-linkage":
        if len(argv) != 3:
            print(f"usage: {argv[0]} --preflight-linkage <binary>", file=sys.stderr)
            return 2
        errors = preflight_binary(Path(argv[2]))
        if errors:
            for err in errors:
                print(f"preflight: FAIL: {err}", file=sys.stderr)
            return 1
        print(f"preflight: OK ({argv[2]})")
        return 0
    return 0 if unittest.main(argv=argv, exit=False).result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(_cli_main(sys.argv))
