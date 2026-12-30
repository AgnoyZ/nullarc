#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 14E (Item 259) offline contract & behaviour suite.

Pins:
  1. Shader ISA registration pool (nvmtl_native_async_register_shader):
     - content-addressed dedup/reuse (64-bit hash + dword length + exact memcmp)
       returns the existing aligned GPU VA with 0 new BO allocations / 0 new slots;
     - dedup runs before the capacity check, so a full pool still serves held ISAs;
     - NVMTL_NATIVE_ASYNC_MAX_SHADERS raised 64 -> 256 -> 1024 (Wave 16 W16-NM2) while
       truly distinct ISAs past capacity fail closed cleanly (or evict an idle LRU shader);
     - owned ISA copies are freed on close.
  2. Process-exit SurfaceShare release closure:
     - nvmtl_surf_share_release_all_for_exit() releases every live binding of the
       current registration once, clears the table (live -> 0), increments the
       release counter per successful RELEASE, and is idempotent;
     - runtime safety is untouched: dead-reclaim still requires
       CFGetRetainCount <= 1 and normal telemetry emit never calls release-all;
     - nvmtl_native_telemetry_atexit() runs reclaim -> pool teardown ->
       release-all BEFORE NVMTL_TELEMETRY_SUMMARY tag=exit (proved by an
       extracted-function harness), gated on opt-in telemetry;
     - nvmtl_surf_share_close() counts each successful release in its loop.
  3. Probe Case B cosmetic fix: readback denominator is (resizes + 1) * 2 == 6.
  4. Doc presence and kKextBuild == 36 invariant.
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/tests/wave14e_shader_pool_surfshare_exit"
PROBE = "tools/metal_native_multiframe_e2e_probe.m"
DOC = "docs/wave14e-fix-shader-pool-reuse-and-surfshare-exit.md"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def function(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


class Wave14EShaderPoolContractTests(unittest.TestCase):
    def test_async_header_pool_and_stats(self) -> None:
        h = read("src/nmplugin/nvmtl_native_async.h")
        self.assertIn("#define NVMTL_NATIVE_ASYNC_MAX_SHADERS    1024u", h)
        self.assertIn("content-addressed", h)
        self.assertIn("uint64_t shaders_registered;", h)
        self.assertIn("uint64_t shader_reuse_hits;", h)

    def test_register_shader_dedup_and_free(self) -> None:
        c = read("src/nmplugin/nvmtl_native_async.c")
        self.assertIn("static uint64_t async_shader_hash(const uint32_t *isa, uint32_t isa_dwords)", c)
        self.assertIn("uint32_t *isa_copy;", c)
        self.assertIn("free(sh->isa_copy);", c)
        fn = function(c, "int nvmtl_native_async_register_shader(")
        self.assertIn("sh->isa_dwords == isa_dwords && sh->isa_hash == hash && sh->isa_copy", fn)
        self.assertIn("memcmp(sh->isa_copy, isa, (size_t)bytes) == 0", fn)
        self.assertIn("rt->stats.shader_reuse_hits++;", fn)
        self.assertIn("rt->stats.shaders_registered++;", fn)
        # Dedup must be checked before the capacity refusal so a full pool still serves held ISAs.
        self.assertLess(fn.index("memcmp(sh->isa_copy, isa, (size_t)bytes) == 0"),
                        fn.index("if (rt->n_shaders >= NVMTL_NATIVE_ASYNC_MAX_SHADERS)"))
        self.assertLess(fn.index("if (rt->n_shaders >= NVMTL_NATIVE_ASYNC_MAX_SHADERS)"),
                        fn.index("async_bo_alloc(rt, bytes, 256u, 0, &h, &va, &got)"))

    def test_backend_unit_test_registered(self) -> None:
        t = read("tests/test_native_compute_backend.c")
        self.assertIn("static void test_async_register_shader_dedup_and_capacity(void)", t)
        self.assertIn("test_async_register_shader_dedup_and_capacity();", t)
        self.assertIn("CHECK_EQ_U32(st2.shader_reuse_hits, 200u);", t)

    def test_register_shader_accepts_gfx11_s_code_end_padding(self) -> None:
        """Wave 15C (Item 264): the G0/G2 reference clear shaders end in s_endpgm + 5x s_code_end (0xBF9F0000)
        prefetch padding. register_shader must walk past trailing padding, require s_endpgm as the last real
        instruction, and still upload the FULL padded ISA (never truncate it)."""
        c = read("src/nmplugin/nvmtl_native_async.c")
        h = read("src/nmplugin/nvmtl_native_async.h")
        fn = function(c, "static int async_isa_terminated(const uint32_t *isa, uint32_t isa_dwords)")
        self.assertIn("isa[term - 1u] == NVMTL_GFX11_S_NOP", fn)
        self.assertIn("return term > 0u && isa[term - 1u] == NVMTL_GFX11_S_ENDPGM;", fn)
        reg = function(c, "int nvmtl_native_async_register_shader(")
        self.assertIn("if (!async_isa_terminated(isa, isa_dwords)) return -1;", reg)
        self.assertNotIn("isa[isa_dwords - 1u] != NVMTL_GFX11_S_ENDPGM", reg)
        self.assertLess(reg.index("async_isa_terminated(isa, isa_dwords)"),
                        reg.index("async_shader_hash(isa, isa_dwords)"))
        self.assertIn("s_code_end", h)
        t = read("tests/test_native_compute_backend.c")
        self.assertIn("static void test_async_register_shader_s_code_end_padding(void)", t)
        self.assertIn("test_async_register_shader_s_code_end_padding();", t)
        g2rt = read("tests/test_native_render_g2_runtime.c")
        self.assertIn("static void test_wave15c_realapp_color_clear_real_register_shader(void)", g2rt)
        self.assertIn("test_wave15c_realapp_color_clear_real_register_shader();", g2rt)
        self.assertIn("nvmtl_native_async_register_shader(c->rt, isa, dwords, &va)", g2rt)


class Wave14ESurfShareExitContractTests(unittest.TestCase):
    def test_release_all_for_exit_implementation(self) -> None:
        h = read("src/nmplugin/nvmtl_surf_share.h")
        c = read("src/nmplugin/nvmtl_surf_share.c")
        self.assertIn("unsigned nvmtl_surf_share_release_all_for_exit(void);", h)
        self.assertIn("PROCESS-EXIT", h)
        fn = function(c, "unsigned nvmtl_surf_share_release_all_for_exit(void)")
        self.assertIn("nvmtl_ss_bindings_invalidate_locked();", fn)
        self.assertIn("b->connection == g_ss_connection && b->epoch == g_ss_epoch", fn)
        self.assertIn("atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);", fn)
        # The release counter increment must live inside the per-binding release loop.
        loop_at = fn.index("for (unsigned i = 0; i < n_release; i++)")
        self.assertGreater(fn.index("atomic_fetch_add_explicit(&g_ss_releases_total"), loop_at)
        # close() must count every successful release too (previously outside the loop).
        close_fn = function(c, "void nvmtl_surf_share_close(void)")
        close_loop = close_fn.index("for (unsigned i = 0; i < n_release; i++)")
        close_inc = close_fn.index("atomic_fetch_add_explicit(&g_ss_releases_total", close_loop)
        self.assertLess(close_fn.index("phx_ss_release(release_client, release_bos[i])", close_loop), close_inc)

    def test_atexit_releases_before_exit_telemetry_and_runtime_stays_safe(self) -> None:
        objects = read("src/nmplugin/NVMTLObjects.m")
        device = read("src/nmplugin/NVMTLDevice.m")
        atexit_fn = function(objects, "static void nvmtl_native_telemetry_atexit(void)")
        self.assertIn("nvmtl_native_telemetry_mode_parse(getenv(NVMTL_TELEMETRY_ENV_SUMMARY))", atexit_fn)
        self.assertIn("nvmtl_surface_keep_reclaim_dead_shared(gNVMTLMainDevice)", atexit_fn)
        self.assertIn("nvmtl_present_pool_device_teardown()", atexit_fn)
        self.assertIn("nvmtl_surf_share_release_all_for_exit()", atexit_fn)
        self.assertLess(atexit_fn.index("nvmtl_surface_keep_reclaim_dead_shared(gNVMTLMainDevice)"),
                        atexit_fn.index("nvmtl_surf_share_release_all_for_exit()"))
        self.assertLess(atexit_fn.index("nvmtl_surf_share_release_all_for_exit()"),
                        atexit_fn.index('nvmtl_native_telemetry_emit_now("exit")'))
        # The general telemetry path must never release live SurfaceShare grants during runtime.
        emit_fn = function(objects, "void nvmtl_native_telemetry_emit_now(const char *tag)")
        self.assertNotIn("nvmtl_surf_share_release_all_for_exit", emit_fn)
        # Runtime dead-reclaim uses the ownership-aware predicate, which preserves
        # the single-plane rule and handles multi-plane internal retains.
        reclaim = function(device, "static void nvmtl_surface_keep_reclaim_dead_shared(id dev)")
        self.assertIn("nvmtl_surface_keep_is_external(keep, b)", reclaim)
        self.assertIn("nvmtl_surface_keep_internal_refs(keep, b->_surf)", device)

    def test_cpp_lifecycle_test_registered(self) -> None:
        t = read("tests/test_surf_share_lifecycle.cpp")
        self.assertIn("void testExitReleaseAllClosesLiveBindingsOnce()", t)
        self.assertIn("testExitReleaseAllClosesLiveBindingsOnce();", t)

    def test_atexit_order_harness(self) -> None:
        objects = read("src/nmplugin/NVMTLObjects.m")
        atexit_fn = function(objects, "static void nvmtl_native_telemetry_atexit(void)")
        harness = r'''
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_native_telemetry.h"

typedef void *id;
static int g_seq;
static int g_reclaim_at, g_teardown_at, g_release_at, g_emit_at;
static int g_release_calls;
static id gNVMTLMainDevice;

static void nvmtl_surface_keep_reclaim_dead_shared(id dev) { (void)dev; g_reclaim_at = ++g_seq; }
void nvmtl_present_pool_device_teardown(void) { g_teardown_at = ++g_seq; }
unsigned nvmtl_surf_share_release_all_for_exit(void) { g_release_calls++; g_release_at = ++g_seq; return 2u; }
void nvmtl_native_telemetry_emit_now(const char *tag)
{
    if (tag && strcmp(tag, "exit") == 0) g_emit_at = ++g_seq;
}

__ATEXIT_FN__

static void reset(void)
{
    g_seq = 0;
    g_reclaim_at = g_teardown_at = g_release_at = g_emit_at = 0;
    g_release_calls = 0;
}

int main(void)
{
    /* Telemetry ON: reclaim -> teardown -> release-all -> emit("exit"). */
    setenv("NVMTL_TELEMETRY_SUMMARY", "1", 1);
    gNVMTLMainDevice = (id)(uintptr_t)1u;
    reset();
    nvmtl_native_telemetry_atexit();
    if (!(g_reclaim_at > 0 && g_teardown_at > g_reclaim_at &&
          g_release_at > g_teardown_at && g_emit_at > g_release_at)) return 1;
    if (g_release_calls != 1) return 2;

    /* Telemetry OFF: release-all is not called; emit is still invoked (and itself returns early). */
    unsetenv("NVMTL_TELEMETRY_SUMMARY");
    reset();
    nvmtl_native_telemetry_atexit();
    if (g_release_calls != 0 || g_release_at != 0 || g_emit_at == 0) return 3;

    /* JSON mode with no device: release-all still runs; reclaim/teardown skipped. */
    setenv("NVMTL_TELEMETRY_SUMMARY", "json", 1);
    gNVMTLMainDevice = NULL;
    reset();
    nvmtl_native_telemetry_atexit();
    if (g_release_calls != 1 || g_reclaim_at != 0 || g_teardown_at != 0 || g_emit_at == 0) return 4;

    puts("atexit order harness: OK");
    return 0;
}
'''.replace("__ATEXIT_FN__", atexit_fn)
        BUILD.mkdir(parents=True, exist_ok=True)
        src = BUILD / "atexit_harness.c"
        src.write_text(harness)
        binary = BUILD / "atexit_harness"
        cmd = shlex.split(os.environ.get("CC", "clang")) + [
            "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-I" + str(ROOT / "src/nmplugin"), str(src), "-o", str(binary),
        ]
        subprocess.run(cmd, check=True, timeout=60)
        run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20, env=clean_env())
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("atexit order harness: OK", run.stdout)


class Wave14EProbeCosmeticTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="w14e-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_multiframe_e2e_probe"
        cls.source = read(PROBE)
        cls.build = subprocess.run(
            ["nice", "-n", "15", "xcrun", "clang", "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
             "-framework", "Metal", "-framework", "Foundation", "-framework", "QuartzCore",
             "-framework", "CoreGraphics", "-framework", "AppKit", "-framework", "IOSurface",
             str(ROOT / PROBE), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=180,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_case_b_readback_denominator_source_contract(self) -> None:
        src = self.source
        self.assertIn("static uint32_t probe_resize_readback_total(uint32_t resizes)", src)
        self.assertIn("return (resizes + 1u) * 2u;", src)
        self.assertIn("readbacks_ok, probe_resize_readback_total(resizes)", src)
        self.assertNotIn("resizes * 2u + 1u", src)
        self.assertIn("probe_resize_readback_total(PROBE_RESIZE_COUNT - 1u) == PROBE_RESIZE_COUNT * 2u", src)

    def test_probe_builds_cleanly_and_self_test_passes(self) -> None:
        self.assertEqual(self.build.returncode, 0, self.build.stderr)
        self.assertEqual(self.build.stderr.strip(), "")
        run = subprocess.run([str(self.binary), "--self-test"], capture_output=True, text=True,
                             timeout=20, env=clean_env())
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stderr, "")
        m = re.search(r"MODE=self-test gpu_calls=0 state=ok checks=(\d+) passed=(\d+)", run.stdout)
        self.assertIsNotNone(m, run.stdout)
        self.assertEqual(m.group(1), m.group(2))
        # Wave 14E adds the readback-denominator check on top of the Wave 14D self-test count (18 -> 19).
        self.assertGreaterEqual(int(m.group(1)), 19)
        for args in (["--dry-run"], ["--validate-source"]):
            r = subprocess.run([str(self.binary)] + args, capture_output=True, text=True,
                               timeout=20, env=clean_env())
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("gpu_calls=0", r.stdout)


class Wave14EDocAndInvariantTests(unittest.TestCase):
    def test_doc_and_kkextbuild(self) -> None:
        doc = read(DOC)
        for tok in (
            "NVMTL_NATIVE_ASYNC_MAX_SHADERS",
            "256",
            "memcmp",
            "nvmtl_surf_share_release_all_for_exit",
            "CFGetRetainCount",
            "surfshare_live_end",
            "NVMTL_TELEMETRY_SUMMARY",
            "probe_resize_readback_total",
            "readback_ok=6/6",
            "kKextBuild",
            "36",
            "test-wave14e",
        ):
            self.assertIn(tok, doc)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")

    def test_makefile_and_ci_wiring(self) -> None:
        mk = read("Makefile")
        self.assertIn("test-wave14e", mk)
        self.assertIn("test_wave14e_shader_pool_and_surfshare_exit.py", mk)
        ci = read("tools/nullarc_offline_ci.py")
        self.assertIn("test-wave14e", ci)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
