#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 14 W14-NM2 (Item 250) offline contract & probe suite.

Verifies:
  1. Static wiring of the multi-frame present/resize lifecycle (drawable pool,
     monotonic fence sequence, prompt dead shared-grant reclaim, SurfaceShare
     geometry-stale re-export and lifecycle counters).
  2. Static wiring of the 4-stage unified-bus E2E (explicit cross-queue
     dependency API, multi-session COMPUTE+GFX TAKEOVER, G2 wait/signal event
     sync and host event propagation).
  3. Default-OFF per-app native opt-in (allowlist/profile token, WindowServer
     hard guard, backwards-compatible app-profiles.conf parsing) and the
     structured exit telemetry fields/format.
  4. The offline-first multi-frame E2E probe: source contract, clean compile
     with -Wall -Wextra -Werror, offline modes (gpu_calls=0), env transitions,
     live refusal without acknowledgement, and usage errors.
  5. Makefile/CI wiring, doc presence and kKextBuild=36.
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


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


PROBE = "tools/metal_native_multiframe_e2e_probe.m"
DOC = "docs/wave14-nm2-multiframe-present-e2e-telemetry.md"


class Wave14Nm2ContractTests(unittest.TestCase):
    def test_multiframe_present_lifecycle_wiring(self) -> None:
        pool_h = read("src/nmplugin/nvmtl_present_drawable_pool.h")
        pool_c = read("src/nmplugin/nvmtl_present_drawable_pool.c")
        for tok in ("NVMTL_PRESENT_POOL_MAX_SLOTS 8u", "stale_rejects", "peak_live",
                    "nvmtl_present_pool_acquire", "nvmtl_present_pool_retire_surface",
                    "nvmtl_present_pool_retire_all", "fence_counter"):
            self.assertIn(tok, pool_h + pool_c)
        objects = read("src/nmplugin/NVMTLObjects.m")
        objects_h = read("src/nmplugin/NVMTLObjects.h")
        device = read("src/nmplugin/NVMTLDevice.m")
        self.assertIn("nvmtl_present_drawable_pool.h", objects)
        self.assertIn("_presentFenceSeq", objects_h)
        self.assertIn("nvmtl_present_identity_from_desc(&_presentDesc, &pid)", objects)
        self.assertIn("nvmtl_present_pool_acquire(nvmtl_present_pool_get(), &pid, &pfence, NULL)", objects)
        self.assertIn("nvmtl_present_native_execute_ex(&pt, &d, _presentFenceVa, _presentFenceSeq, 0, window_attached,",
                      objects)
        self.assertIn("if (_drawable) nvmtl_present_pool_retire_surface(nvmtl_present_pool_get(), sid, (uint32_t)_plane);",
                      objects)
        self.assertIn("void nvmtl_present_pool_device_teardown(void)", objects)
        self.assertIn("nvmtl_present_pool_device_teardown();", device)
        # Prompt dead shared-grant reclaim: no 48-slot threshold early return.
        reclaim = device[device.index("static void nvmtl_surface_keep_reclaim_dead_shared("):]
        self.assertIn("if (!dev || nvmtl_surf_share_live_count() == 0u) return;", reclaim[:300])
        self.assertNotIn("nvmtl_surf_share_live_count() < 48u", reclaim[:300])

        surf = read("src/nmplugin/nvmtl_surf_share.c")
        surf_h = read("src/nmplugin/nvmtl_surf_share.h")
        self.assertIn("uint32_t width;", surf)
        self.assertIn("slot->width == width && slot->height == height && slot->pitch == pitch", surf)
        self.assertIn("struct nvmtl_ss_binding stale = *slot;", surf)
        self.assertIn("nvmtl_surf_share_stats_get", surf_h)
        for field in ("exports", "releases", "live", "peak_live"):
            self.assertIn(field, surf_h)

    def test_four_stage_bus_e2e_wiring(self) -> None:
        core_h = read("src/nmplugin/nvmtl_native_core_runtime.h")
        core_c = read("src/nmplugin/nvmtl_native_core_runtime.c")
        bus_h = read("src/nmplugin/nvmtl_native_metal_bus.h")
        bus_c = read("src/nmplugin/nvmtl_native_metal_bus.c")
        objc_c = read("src/nmplugin/nvmtl_native_metal_bus_objc.c")
        self.assertIn("nvmtl_native_core_cmdbuf_set_dependency", core_h)
        self.assertIn("cb->has_dep = 1;", core_c)
        self.assertIn("nvmtl_native_bus_cmdbuf_set_dependency", bus_h)
        self.assertIn("nvmtl_native_core_cmdbuf_set_dependency(cb->core, dep_queue, dep_seq)", bus_c)
        # Multi-session COMPUTE + GFX takeover in dependency order.
        self.assertIn("objc_session *comp = NULL;", objc_c)
        self.assertIn("objc_session *gfx = NULL;", objc_c)
        self.assertIn("nvmtl_native_bus_cmdbuf_set_dependency(gfx->cb, NVMTL_NATIVE_QUEUE_COMPUTE, seq_c, &dec)",
                      objc_c)
        self.assertIn("entry->has_second = 1;", objc_c)
        self.assertIn("entry->forced_status = (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_STATE;", objc_c)
        # G2 wait/signal event sync and host event propagation.
        vk = read("src/nmplugin/nvmtl_vk.c") + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        drv_h = read("src/nmplugin/nvmtl_native_driver.h")
        self.assertIn("nvmtl_vk_native_render_g2_commit_ex", drv_h)
        self.assertIn("nvmtl_vk_native_event_host_signal", drv_h)
        self.assertIn("c->wait_event, c->wait_value, c->signal_event, c->signal_value", vk)
        self.assertIn("nvmtl_vk_native_event_host_signal((__bridge void *)self, v);", read("src/nmplugin/NVMTLObjects.m"))
        self.assertIn("nvmtl_cb_collect_g2_events(self, &g2w, &g2wv, &g2wsat, &g2s, &g2sv, &g2ovf)", read("src/nmplugin/NVMTLObjects.m"))

    def test_per_app_optin_and_telemetry_wiring(self) -> None:
        optin = read("src/nmplugin/nvmtl_native_optin.h")
        for tok in ("NVMTL_NATIVE_APP_ALLOWLIST", "NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL",
                    "NVMTL_NO_NATIVE_OPTIN", "WindowServer", "loginwindow", "CoreDisplay",
                    "nvmtl_native_optin_critical_process", "nvmtl_native_optin_allowlist_matches",
                    "nvmtl_native_optin_resolve_ex"):
            self.assertIn(tok, optin)
        profile = read("src/nmplugin/nvmtl_app_profile.h")
        self.assertIn("int native_optin;", profile)
        self.assertIn('!strcmp(tok[i], "native_optin")', profile)
        self.assertIn("char *tok[8];", profile)
        lib = read("src/nmplugin/NVMTLLibraryLoad.m")
        self.assertIn("nvmtl_native_optin_apply(&gAppProfile);", lib)
        self.assertIn("NVMTL_NATIVE_OPTIN_ENV_ALLOWLIST", lib)
        self.assertIn("nvmtl_native_optin_resolve_ex", lib)
        self.assertIn("nvmtl_app_profile_this_process();", read("src/nmplugin/NVMTLDevice.m"))

        tel_h = read("src/nmplugin/nvmtl_native_telemetry.h")
        tel_c = read("src/nmplugin/nvmtl_native_telemetry.c")
        for field in (
            "g2_native_draws", "g2_radv_fallbacks", "air_nir_compute_hits",
            "air_nir_graphics_hits", "bus_takeover_commits", "bus_takeover_fallbacks",
            "present_native_attempts", "present_native_ok", "present_headless_rejects",
            "present_radv_fallbacks", "surfshare_exports", "surfshare_releases",
            "surfshare_live_end", "surfshare_peak_live",
        ):
            self.assertIn(field, tel_h)
            self.assertIn(field, tel_c)
        self.assertIn("NVMTL_TELEMETRY_SUMMARY", tel_h)
        objects = read("src/nmplugin/NVMTLObjects.m")
        self.assertIn("nvmtl_native_telemetry_collect", objects)
        self.assertIn("nvmtl_native_telemetry_emit_now", objects)
        self.assertIn("atexit(nvmtl_native_telemetry_atexit)", objects)

    def test_probe_source_contract_and_build_wiring(self) -> None:
        src = read(PROBE)
        self.assertIn("SPDX-License-Identifier: MIT", src)
        for tok in (
            "case=A", "case=B", "case=C", "case=D",
            "PROBE_FRAMES_A       60u", "PROBE_RESIZE_FRAMES  10u",
            "256u, 256u", "384u, 256u", "128u, 128u",
            "e2e_compute_fill", "e2e_vs", "e2e_fs",
            "computeCommandEncoder", "renderCommandEncoderWithDescriptor",
            "blitCommandEncoder", "copyFromTexture:offscreen", "presentDrawable:",
            "encodeWaitForEvent:ev", "encodeSignalEvent:ev",
            "MTLCreateSystemDefaultDevice", "gpu_calls=0", "state=skipped",
            "state=refused", "reason=missing_i_understand_live_gpu",
            "--i-understand-live-gpu", "MODE=self-test", "MODE=validate-source",
            "NVMTL_TELEMETRY_SUMMARY", "NVMTL_PROBE_SUMMARY", "surfshare_peak_live",
            "present_native_ok", "radv_fallbacks", "bus_takeover_fallbacks",
            "NVMTL_NATIVE_APP_ALLOWLIST", "WindowServer",
        ):
            self.assertIn(tok, src)
        device_expr = "id<MTLDevice> device = MTLCreateSystemDefaultDevice();"
        self.assertEqual(src.count(device_expr), 1)
        self.assertLess(src.index("static int live_main("), src.index(device_expr))
        self.assertLess(src.index(device_expr), src.index("int main(int argc, char **argv)"))
        self.assertLess(src.index("int main(int argc, char **argv)"), src.index("if (!ack_live)"))
        self.assertLess(src.index("if (!ack_live)"), src.index("return live_main(which_case);"))
        for tok in ("/Library/GPUBundles", "/System/Library", "/private/var/", "kmutil",
                    "renamex_np", "nvrm610.conf", "codesign", "/Volumes"):
            self.assertNotIn(tok, src)

        mk = read("Makefile")
        for tok in ("test-wave14-nm2", "test_wave14_nm2_present_telemetry",
                    "test_wave14_nm2_bus_e2e", "test_wave14_nm2_multiframe_present_e2e.py"):
            self.assertIn(tok, mk)
        self.assertIn("test-wave14-nm2", mk[mk.index("NATIVE_METAL_ALL_TARGETS ="):])
        ci = read("tools/nullarc_offline_ci.py")
        self.assertIn("wave14-nm2-multiframe-present-e2e-telemetry", ci)
        self.assertIn("test-wave14-nm2", ci)

    def test_doc_and_no_kernel_change(self) -> None:
        doc = read(DOC)
        for tok in (
            "NVMTL_PRESENT_POOL_MAX_SLOTS", "stale_rejects", "nvmtl_present_pool_acquire",
            "NVMTL_NATIVE_APP_ALLOWLIST", "native_optin", "WindowServer",
            "NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL", "NVMTL_TELEMETRY_SUMMARY",
            "g2_native_draws", "surfshare_peak_live", "test-wave14-nm2", "kKextBuild",
        ):
            self.assertIn(tok, doc)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")


class Wave14Nm2ProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="w14-multiframe-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_multiframe_e2e_probe"
        cls.source = (ROOT / PROBE).read_text(encoding="utf-8")
        cls.build = subprocess.run(
            nice_prefix() + [
                "xcrun", "clang", "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
                "-framework", "Metal", "-framework", "Foundation", "-framework", "QuartzCore",
                "-framework", "CoreGraphics", "-framework", "AppKit", "-framework", "IOSurface",
                str(ROOT / PROBE), "-o", str(cls.binary),
            ],
            capture_output=True, text=True, timeout=180,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_compiles_cleanly_with_zero_warnings(self):
        self.assertEqual(self.build.returncode, 0, self.build.stderr)
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(self.binary.is_file())
        linkage = subprocess.check_output(["otool", "-L", str(self.binary)], text=True, timeout=30)
        self.assertIn("/Metal.framework/", linkage)
        self.assertIn("/Foundation.framework/", linkage)
        self.assertNotIn("NVMTLDriver", linkage)

    def test_offline_modes_never_touch_metal(self):
        for args, tokens in (
            (["--help"], ["--dry-run", "--self-test", "--validate-source", "--live",
                          "--i-understand-live-gpu", "--case"]),
            (["--dry-run"], ["MODE=dry-run", "gpu_calls=0", "state=skipped",
                             "case=A", "case=B", "case=C", "case=D",
                             "frames=60", "256x256,384x256,128x128",
                             "stages=compute_p3,render_g2,cp_dma_blit,windowed_native_present",
                             "NVMTL_TELEMETRY_SUMMARY", "NVMTL_NATIVE_APP_ALLOWLIST"]),
            (["--self-test"], ["MODE=self-test", "gpu_calls=0", "state=ok", "checks="]),
            (["--validate-source"], ["MODE=validate-source", "gpu_calls=0", "state=ok", "tokens="]),
        ):
            run = subprocess.run([str(self.binary)] + args, capture_output=True, text=True,
                                 timeout=20, env=clean_env())
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stderr, "")
            for tok in tokens:
                self.assertIn(tok, run.stdout)
            self.assertNotIn("MODE=live", run.stdout)
            self.assertNotIn("gpu_calls=1", run.stdout)
        m = re.search(r"checks=(\d+) passed=(\d+)", subprocess.run(
            [str(self.binary), "--self-test"], capture_output=True, text=True, timeout=20,
            env=clean_env()).stdout)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), m.group(2))
        self.assertGreater(int(m.group(1)), 10)

    def test_dry_run_env_modes(self):
        control = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                 timeout=20, env=clean_env())
        self.assertEqual(control.returncode, 0, control.stderr)
        for tok in ("NVMTL_BACKEND=(unset)", "render_mode=control",
                    "present_gate=off", "native_optin_active=0"):
            self.assertIn(tok, control.stdout)

        optin = clean_env({
            "NVMTL_BACKEND": "native",
            "NVMTL_NATIVE_BUS_TAKEOVER": "1",
            "NVMTL_NATIVE_BUS_PRESENT": "1",
            "NVMTL_RENDER_BACKEND": "native",
            "NVMTL_RENDER_ALLOW_PROC": "metal_native_multiframe_e2e_probe",
            "NVMTL_RENDER_G2": "1",
            "NVMTL_RENDER_PRESENT": "1",
            "NVMTL_TELEMETRY_SUMMARY": "1",
            "NVMTL_NATIVE_APP_ALLOWLIST": "metal_native_multiframe_e2e_probe",
        })
        dry = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                             timeout=20, env=optin)
        self.assertEqual(dry.returncode, 0, dry.stderr)
        for tok in ("NVMTL_BACKEND=native", "NVMTL_NATIVE_BUS_TAKEOVER=1",
                    "NVMTL_NATIVE_BUS_PRESENT=1", "NVMTL_RENDER_PRESENT=1",
                    "NVMTL_TELEMETRY_SUMMARY=1",
                    "NVMTL_NATIVE_APP_ALLOWLIST=metal_native_multiframe_e2e_probe",
                    "render_mode=optin", "present_gate=on", "native_optin_active=1"):
            self.assertIn(tok, dry.stdout)

        # WindowServer is never auto-enabled by the allowlist alone.
        ws = dict(optin)
        ws["NVMTL_NATIVE_APP_ALLOWLIST"] = "WindowServer"
        dry_ws = subprocess.run([str(self.binary), "--dry-run"], capture_output=True, text=True,
                                timeout=20, env=ws)
        self.assertEqual(dry_ws.returncode, 0, dry_ws.stderr)
        self.assertIn("native_optin_active=0", dry_ws.stdout)

    def test_live_requires_explicit_ack_and_usage_errors(self):
        refused = subprocess.run([str(self.binary), "--live"], capture_output=True, text=True,
                                 timeout=20, env=clean_env())
        self.assertEqual(refused.returncode, 3, refused.stderr)
        self.assertEqual(refused.stderr, "")
        self.assertIn("MODE=live", refused.stdout)
        self.assertIn("gpu_calls=0", refused.stdout)
        self.assertIn("state=refused", refused.stdout)
        self.assertIn("reason=missing_i_understand_live_gpu", refused.stdout)

        for argv in (["--live", "--dry-run"], ["--self-test", "--validate-source"],
                     ["--dry-run", "--i-understand-live-gpu"],
                     ["--live", "--case", "Z"], ["--case", "A"], [], ["--bogus"]):
            bad = subprocess.run([str(self.binary)] + argv, capture_output=True, text=True,
                                 timeout=20, env=clean_env())
            self.assertEqual(bad.returncode, 2, f"argv={argv} stderr={bad.stderr}")


class Wave14DFixContractTests(unittest.TestCase):
    """Wave 14D (Item 257) contracts: host-backed present PASSTHROUGH, lease pinning,
    IOSurface bus blit describe, compute-vs-G2 candidate gating and honest probe output."""

    DOC = "docs/wave14d-fix-nm2-iosurface-present-and-multiframe.md"

    def test_bus_objc_present_gate_and_fallback_semantics(self) -> None:
        c = read("src/nmplugin/nvmtl_native_metal_bus_objc.c")
        # Host-backed drawables without a VMID-B span are structurally valid but unbacked -> PASSTHROUGH.
        self.assertIn(
            "const int valid = token && width > 0u && height > 0u && (depth_active == 0 || depth_active == 1);",
            c)
        self.assertIn("const int backed = surface_id != 0u && gpu_va != 0ull && share_cookie != 0ull &&", c)
        self.assertIn("length > 0ull && bytes_per_row > 0u;", c)
        self.assertIn("if (objc_token_poisoned(token))", c)
        # Session GPU-work tracking + no-session no-fallback + sync-only poisoned discard.
        self.assertIn("int                         gpu_work;", c)
        self.assertIn("s->gpu_work = 1;", c)
        self.assertIn("if (!any_session) {", c)
        self.assertIn("if (any_gpu_work) g_objc_takeover_fallbacks++;", c)
        self.assertIn("static int objc_token_poisoned(void *token)", c)
        self.assertIn("objc_poison_remove_locked(token);", c)

    def test_iosurface_backing_resolution_and_lease_pinning(self) -> None:
        m = read("src/nmplugin/NVMTLObjects.m")
        for tok in (
            "static uint64_t nvmtl_bus_iosurf_vmidb_pin(NVMTLCommandBuffer *cb, NVMTLTexture *t)",
            "nvmtl_iosurface_vmidb_acquire(ic, &idesc, &il, &fb_mask)",
            "nvmtl_bus_iosurf_lease_pin(cb, ic, &il)",
            "NVMTLBusIosurfLease",
            "_busIosurfLeases",
            "nvmtl_bus_iosurf_leases_clear(self);",
            "nvmtl_native_bus_describe_texture(NVMTLCommandBuffer *cb, NVMTLTexture *t,",
            "root->_surf && root->_hostOn",
            "NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_IOSURFACE",
            "nvmtl_bus_iosurf_vmidb_pin(cb, t)",
            "nvmtl_bus_iosurf_vmidb_pin(self, pt)",
        ):
            self.assertIn(tok, m)
        self.assertGreaterEqual(m.count("nvmtl_bus_iosurf_leases_clear(self);"), 2)
        self.assertIn("nvmtl_bus_iosurf_leases_clear(self);", read("src/nmplugin/NVMTLEventSync.m"))
        # Present record and native-present descriptor share one resolved backing.
        rec = m[m.index("- (void)nvmtlRecordDrawable:"):]
        rec = rec[:rec.index("- (void)presentDrawable:(id<MTLDrawable>)drawable {")]
        self.assertIn("nvmtl_native_bus_objc_encode_present_record((__bridge void *)self, sid, native_va, plen,", rec)
        self.assertIn("_presentDesc.gpu_va = native_va;", rec)
        self.assertIn("const BOOL present_optin = nvmtl_vk_native_present_optin_process() != 0;", rec)

    def test_native_render_candidates_not_blocked_by_compute_ineligible(self) -> None:
        m = read("src/nmplugin/NVMTLObjects.m")
        i = m.index("const BOOL g2_candidate =")
        g2_line = m[i:m.index(";", i)]
        self.assertNotIn("_nativeIneligible", g2_line)
        self.assertNotIn("_nativeBlitIneligible", g2_line)
        self.assertIn("!rec", g2_line)
        j = m.index("const BOOL render_candidate =")
        render_line = m[j:m.index(";", j)]
        self.assertNotIn("_nativeIneligible", render_line)
        self.assertNotIn("_nativeBlitIneligible", render_line)
        self.assertIn("!rec", render_line)
        k = m.index("const BOOL mp_candidate =")
        mp_line = m[k:m.index(";", k)]
        self.assertNotIn("_nativeIneligible", mp_line)
        self.assertNotIn("_nativeBlitIneligible", mp_line)

    def test_probe_wave14d_bindings_teardown_and_honest_output(self) -> None:
        src = read(PROBE)
        for tok in (
            "#import <IOSurface/IOSurface.h>",
            "attributeStride:sizeof(ProbeVertex) atIndex:0",
            "probe_vertex_stride_bytes",
            "static id<MTLTexture> make_iosurface_texture(",
            "IOSurfaceCreate",
            "newTextureWithDescriptor:td iosurface:surf plane:0",
            "static void teardown_windowed_layer(",
            "pump_runloop_ms(80)",
            "teardown_pumped=1",
            "compute_stage_ok=%d",
            "render_stage_ok=%d",
            "blit_stage_ok=%d",
            "present_stage_ok=%d",
            "expected_present_contract=%s",
            "probe_scope=probe_only",
            "driver_telemetry_correlation=external",
            "driver_telemetry=NVMTL_TELEMETRY_SUMMARY",
        ):
            self.assertIn(tok, src)
        self.assertNotIn("[enc setVertexBytes:", src)
        self.assertNotIn("else [enc setVertexBytes", src)
        self.assertIn("compute_stage_ok=%d", src)
        # Case D reports the measured allowlist state instead of a static expectation.
        self.assertNotIn("expected_native_optin_active=0", src)

    def test_doc_and_kernel_invariant(self) -> None:
        doc = read(self.DOC)
        for tok in (
            "NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG",
            "PASSTHROUGH",
            "nvmtl_bus_iosurf_vmidb_pin",
            "attributeStride",
            "IOSurface",
            "_nativeIneligible",
            "teardown_windowed_layer",
            "surfshare_live_end",
            "bus_takeover_fallbacks",
            "kKextBuild",
            "36",
            "test-wave14-nm2",
        ):
            self.assertIn(tok, doc)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
