#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 13 W13-NM2 (Item 244) offline contract tests.

Verifies the static/wiring contracts of the windowed first-frame present attach fix:
  1. The shared header nvmtl_present_window_attach.h classifies drawables in the
     required order: WindowServer fast path, superlayer/delegate NSView window,
     main-thread-only AppKit NSApp window/NSView layer ownership (without
     initializing AppKit from a CLI process), and a non-AppKit CGWindowList
     fallback that is never consulted when NSApp exists (zero false positives).
  2. NVMTLObjects.m/h store the retained drawable layer, classify on the opt-in
     native-present path, re-check once at commit, and clear the layer on both
     completion paths.
  3. The offline AppKit/QuartzCore unit test, Makefile target, offline CI suite,
     and root-cause doc are present and wired; kKextBuild stays 36.
  4. The pure-CLI variant runs headless -> 0 and the WindowServer symlink fast
     path -> 1 (zero GPU submissions).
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


HEADER = "src/nmplugin/nvmtl_present_window_attach.h"
OBJC_M = "src/nmplugin/NVMTLObjects.m"
OBJC_H = "src/nmplugin/NVMTLObjects.h"
EVENT_SYNC = "src/nmplugin/NVMTLEventSync.m"
TEST_M = "tests/test_wave13_nm2_window_attach.m"
MAKEFILE = "Makefile"
CI = "tools/nullarc_offline_ci.py"
DOC = "docs/wave13-nm2-windowed-present-attach-fix.md"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


class Wave13Nm2Tests(unittest.TestCase):
    def test_header_classification_order_and_safety(self) -> None:
        h = read(HEADER)
        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", h)
        self.assertIn("#pragma once", h)
        # The driver bundle must not import or link AppKit; NSApp is resolved dynamically.
        self.assertNotIn("#import <AppKit", h)
        self.assertNotIn("#include <AppKit", h)
        self.assertIn('objc_getClass("NSApplication")', h)
        self.assertIn('dlsym(RTLD_DEFAULT, "NSApp")', h)
        self.assertIn("__atomic_load_n", h)
        self.assertIn("pthread_main_np", h)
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

    def test_offline_appkit_test_and_wiring(self) -> None:
        t = read(TEST_M)
        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", t)
        self.assertIn('#include "../src/nmplugin/nvmtl_present_window_attach.h"', t)
        for tok in (
            "test_headless_before_appkit",
            "test_headless_with_appkit",
            "test_unrelated_window_no_false_positive",
            "test_first_frame_and_after_runloop",
            "orderFront:nil",
            "NSApplication",
            "layer.superlayer == nil",
            "layer.superlayer != nil",
            "--window-server-fast-path",
            "W13_CLI_ONLY",
            "dispatch_async",
        ):
            self.assertIn(tok, t)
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
        ):
            self.assertIn(tok, doc)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")

    def test_cli_variant_headless_and_window_server_fast_path(self) -> None:
        binary = ROOT / "build/tests/test_wave13_nm2_window_attach_cli"
        tmp = None
        if not binary.is_file():
            tmp = tempfile.TemporaryDirectory(prefix="wave13-nm2-cli-")
            binary = Path(tmp.name) / "test_wave13_nm2_window_attach_cli"
            build = subprocess.run(
                ["nice", "-n", "15", "xcrun", "clang", "-fobjc-arc", "-O2", "-Wall", "-Wextra",
                 "-Werror", "-fblocks", "-DW13_CLI_ONLY", str(ROOT / TEST_M),
                 "-framework", "QuartzCore", "-framework", "CoreGraphics", "-framework", "Foundation",
                 "-o", str(binary)],
                capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
        try:
            run = subprocess.run(
                ["nice", "-n", "15", str(binary)],
                capture_output=True, text=True, timeout=30, env=clean_env(),
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("test_wave13_nm2_window_attach: ", run.stdout)
            self.assertIn("0 failed", run.stdout)
            # WindowServer fast path: invoke through a symlink named WindowServer.
            with tempfile.TemporaryDirectory(prefix="wave13-nm2-ws-") as wsdir:
                link = Path(wsdir) / "WindowServer"
                link.symlink_to(binary)
                ws = subprocess.run(
                    ["nice", "-n", "15", str(link), "--window-server-fast-path"],
                    capture_output=True, text=True, timeout=30, env=clean_env(),
                )
                self.assertEqual(ws.returncode, 0, ws.stdout + ws.stderr)
                self.assertIn("window_server_fast_path=ok", ws.stdout)
        finally:
            if tmp is not None:
                tmp.cleanup()

    def test_appkit_variant_when_built(self) -> None:
        binary = ROOT / "build/tests/test_wave13_nm2_window_attach"
        if not binary.is_file():
            return
        run = subprocess.run(
            ["nice", "-n", "15", str(binary)],
            capture_output=True, text=True, timeout=60, env=clean_env(),
        )
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("test_wave13_nm2_window_attach: ", run.stdout)
        self.assertIn("0 failed", run.stdout)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
