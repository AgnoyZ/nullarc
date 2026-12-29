#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline source/wiring contract for Wave 8A W8-N1 (unified-bus transport init)
and W8-N2 (G2 IOSurface color target + CAMetalLayer present closure).

Pure static checks: zero IOKit/Metal/GPU calls, zero system mutations.
"""

from pathlib import Path
import os
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8")


class Wave8TransportAndPresentContractTests(unittest.TestCase):
    def test_nvmtl_device_allows_system_iokit_only_under_native_optin(self):
        src = read("src/nmplugin/NVMTLDevice.m")
        self.assertIn("nvmtl_native_bus_objc_device_init_with_phx(", src)
        self.assertIn(
            "NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED, 0ull, 1, 0ull, NULL, 0);",
            src,
        )
        # Wire is gated inside the bridge: disabled processes return before any transport work.
        bus = read("src/nmplugin/nvmtl_native_metal_bus_objc.c")
        self.assertIn("if (!nvmtl_native_bus_objc_is_enabled())\n        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED;", bus)

    def test_borrow_or_owned_transport_establishment_and_fail_closed(self):
        src = read("src/nmplugin/nvmtl_native_metal_bus_objc.c")
        # Borrow RADV's adopted connection when present; otherwise open a cleanly owned transport.
        self.assertIn("conn = nvmtl_ss_connection();", src)
        self.assertIn("if (conn == 0ull) {", src)
        self.assertIn("resolved = NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_SYSTEM;", src)
        self.assertIn("nvmtl_phx_transport_create_borrowed(conn, va_low_base_override,", src)
        self.assertIn("tst = nvmtl_phx_transport_create(&cfg, &tr);", src)
        # Explicit system IOKit opt-in gate.
        self.assertIn("if (use_system && allow_system_iokit) nvmtl_phx_iokit_system_set_enabled(1);", src)
        # Fail-closed: failure increments transport_failures and leaves the transport unset.
        self.assertIn("static void objc_wire_note_failure(void)", src)
        self.assertIn("g_objc_transport_failures++;", src)
        self.assertIn("if (tst != NVMTL_NATIVE_OK || !tr) {", src)
        # Serialized wire lifecycle and per-device teardown resets diagnostics.
        self.assertIn("static pthread_mutex_t g_objc_wire_init_lock", src)
        self.assertIn("nvmtl_phx_transport_destroy(old_tr);", src)
        self.assertIn("g_objc_transport_failures = 0;", src)

        hdr = read("src/nmplugin/nvmtl_native_metal_bus_objc.h")
        for tok in (
            "NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_SYSTEM = 4",
            "NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT = 5",
            "opens a clean owned transport",
        ):
            self.assertIn(tok, hdr)

        # Atomic bus replacement: build new bus before destroying previous transport/bus.
        bus = read("src/nmplugin/nvmtl_native_metal_bus.c")
        self.assertIn("nvmtl_native_bus *old_bus = g_nvmtl_objc_bus_state.bus;", bus)
        self.assertIn("if (g_nvmtl_objc_bus_predestroy_hook) g_nvmtl_objc_bus_predestroy_hook();", bus)
        self.assertIn("nvmtl_native_bus_destroy(old_bus);", bus)

        # Plugin build script compiles the transport/bridge units into the bundle.
        build = read("src/nmplugin/build.sh")
        self.assertIn("nvmtl_native_metal_bus_objc", build)
        self.assertIn("nvmtl_native_phx_transport", build)

        # Existing offline suite covers all four required scenarios.
        test = read("tests/test_native_bus_phx_bridge.c")
        for fn in (
            "test_default_off_never_touches_iokit",
            "test_default_radv_env_untouched",
            "test_mock_iokit_production_lifecycle",
            "test_owned_transport_lifecycle",
            "test_owned_transport_open_failure_fail_closed",
        ):
            self.assertIn(fn, test)

    def test_g2_iosurface_color_target_and_shadow_diff_closure(self):
        objs = read("src/nmplugin/NVMTLObjects.m")
        self.assertIn("out->is_iosurface = 1;\n        out->iosurf = gs;", objs)
        self.assertIn("out->gpu_va = 0ull; /* resolved fail-closed in nvmtl_g2_runtime_capture_set_color_attachment */", objs)
        # Present closure ensures selector-23 import and logs native-present telemetry.
        self.assertIn("(void)nvmtl_vk_native_iosurface_prepare_import(sid, (uint32_t)root->_plane);", objs)
        self.assertIn("native present: used=%d reject_mask=0x%x epilogue_dw=%u", objs)
        self.assertIn("nvmtl_present_native_stats_get(&pst);", objs)

        hdr = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
        self.assertIn("int                      is_iosurface;", hdr)
        self.assertIn("nvmtl_g1_surface_desc    iosurf;", hdr)

        rt = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
        self.assertIn("g2_rt_capture_resolve_iosurface_vmidb(cap, &surf);", rt)
        self.assertIn("resolved.gpu_va = surf.vmid_b_va;", rt)
        # Wave 17 W17-NM2 routed every capture-level ineligible latch through g2_rt_capture_latch() with a
        # structured diagnostic sub-reason; the exact mask is still preserved on the capture.
        self.assertIn("g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_IOSURFACE_TILING);", rt)
        self.assertIn("g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_IOSURFACE_VMIDB);", rt)
        self.assertIn("cap->ineligible_mask |= mask;", rt)

        vk = read("src/nmplugin/nvmtl_vk.c") + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.assertIn("nvmtl_g2_runtime_capture_iosurface_lease_count(cap)", vk)
        self.assertIn("nvmtl_iosurface_vmidb_retain(ic, &il)", vk)
        self.assertIn("static void nvmtl_g2_bridge_release_refs(nvmtl_drv_done_ctx *done)", vk)

        # G2 probe includes real IOSurface-backed scenes for deterministic shadow-diff[g2].
        g2probe = read("tools/metal_native_render_g2_probe.m")
        for tok in (
            "#import <IOSurface/IOSurface.h>",
            'kSceneIosurfaceVbo  = "iosurface_vbo_triangle"',
            'kSceneIosurfaceLoad = "iosurface_textured_load"',
            "IOSurfaceCreate",
            "newTextureWithDescriptor:td iosurface:surf plane:0",
            "IOSurfaceLock",
        ):
            self.assertIn(tok, g2probe)

        # Dedicated CAMetalLayer drawable present probe is offline-first.
        present = read("tools/metal_native_present_probe.m")
        for tok in (
            "#import <QuartzCore/QuartzCore.h>",
            "[CAMetalLayer layer]",
            "[layer nextDrawable]",
            "[cb presentDrawable:drawable]",
            "NVMTL_RENDER_PRESENT",
            "MODE=dry-run gpu_calls=0",
            "MODE=live gpu_calls=0 state=refused",
        ):
            self.assertIn(tok, present)

    def test_present_gate_non_linear_bucket_and_offline_c_suite(self):
        src = read("src/nmplugin/nvmtl_native_present_iosurface.c")
        # Non-linear classification happens before full validation so the counter is reachable.
        self.assertLess(
            src.index("if (desc->tiling != (uint32_t)NVMTL_PRESENT_TILING_LINEAR)"),
            src.index("const uint32_t rej = nvmtl_present_validate_desc(desc, NULL);"),
        )
        ctest = read("tests/test_native_present_closure.c")
        for tok in (
            "test_env_gate_default_off",
            "test_drawable_present_execute_telemetry",
            "test_fail_closed_guards_and_telemetry",
            "present_native_ok=2",
            "present_non_linear=2",
            "present_fence_wait_failed=1",
            "present_state_errors=2",
        ):
            self.assertIn(tok, ctest)

    def test_ci_catalog_wires_wave8_suites(self):
        ci = read("tools/nullarc_offline_ci.py")
        for name in (
            "native-metal-present-closure",
            "render-present-drawable-probe",
            "native-metal-bus-phx-bridge",
        ):
            self.assertIn(f'name="{name}"', ci)
        self.assertIn("test-native-present-closure", ci)
        self.assertIn("test-metal-native-present-probe", ci)


class Wave11BusTakeoverTransportContractTests(unittest.TestCase):
    def test_shared_vmidb_submit_capable_transport_contract(self):
        phx_h = read("src/nmplugin/nvmtl_native_phx_transport.h")
        phx_c = read("src/nmplugin/nvmtl_native_phx_transport.c")
        self.assertIn("nvmtl_phx_transport_create_shared_submit(", phx_h)
        self.assertIn("nvmtl_phx_transport_create_shared_submit_with_ops(", phx_h)
        self.assertIn("tr->owns_conn = owns_conn ? 1 : 0;", phx_c)
        self.assertIn("tr->submit_capable = submit_capable ? 1 : 0;", phx_c)
        self.assertIn("if (!tr->open || !tr->submit_capable ||", phx_c)
        self.assertIn("desc.va_low_first + ((span / 4ull) * 3ull)", phx_c)
        self.assertIn("if (tr->submit_capable) {", phx_c)
        self.assertIn("if (tr->owns_conn) {", phx_c)

        objc_h = read("src/nmplugin/nvmtl_native_metal_bus_objc.h")
        objc_c = read("src/nmplugin/nvmtl_native_metal_bus_objc.c")
        for tok in (
            "NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED = 6",
            "NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED_MOCK_IOKIT = 7",
            "uint64_t submits_fail_transport;",
            "nvmtl_native_bus_objc_log_enabled(",
            "nvmtl_native_bus_objc_log_summary(",
        ):
            self.assertIn(tok, objc_h)
        for tok in (
            "uint64_t nvmtl_vk_native_phxn_connection(void)",
            "if (allow_system_iokit && nvmtl_native_bus_objc_takeover_enabled() &&",
            "resolved = NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED;",
            "nvmtl_phx_transport_create_shared_submit(",
            "NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH",
            "nvmtl_native_bus_host_signal_event_safe(",
            "NVMTL_NATIVE_BUS_LOG",
            "NVMTL_NATIVE_BUS_SUMMARY",
        ):
            self.assertIn(tok, objc_c)

    def test_takeover_standalone_native_buf_and_coherency_contract(self):
        drv_h = read("src/nmplugin/nvmtl_native_driver.h")
        vk_c = read("src/nmplugin/nvmtl_vk.c") + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        objs = read("src/nmplugin/NVMTLObjects.m")
        self.assertIn("int nvmtl_vk_native_bus_takeover_optin_process(void);", drv_h)
        self.assertIn("nvmtl_vk_native_bus_takeover_optin_process()", drv_h)
        self.assertIn("uint64_t nvmtl_vk_native_phxn_connection(void);", drv_h)
        self.assertIn("int nvmtl_vk_native_bus_takeover_optin_process(void)", vk_c)
        self.assertIn("uint64_t nvmtl_vk_native_phxn_connection(void)", vk_c)
        # Buffer-backed texture CPU readback/upload syncs VMID-B _nativeBuf before/after RADV access.
        self.assertIn("void *nb = (nbRoot->_backBuf && nbRoot->_backBuf->_nativeBuf) ? nbRoot->_backBuf->_nativeBuf : NULL;", objs)
        self.assertIn("if (nb) nvmtl_vk_native_buf_before_radv(nb);", objs)
        self.assertIn("if (nb) nvmtl_vk_native_buf_after_radv(nb, 0);", objs)
        self.assertIn("NVMTLBusTakeoverCtx", objs)
        self.assertIn("nvmtl_native_drain_prior_radv_on_queue(self);", objs)

    def test_safe_host_event_signal_and_ci_env_stripping_contract(self):
        sync_h = read("src/nmplugin/nvmtl_native_sync.h")
        sync_c = read("src/nmplugin/nvmtl_native_sync.c")
        core_c = read("src/nmplugin/nvmtl_native_core_runtime.c")
        self.assertIn("nvmtl_sync_host_complete_or_signal(", sync_h)
        self.assertIn("nvmtl_sync_host_complete_or_signal(", sync_c)
        self.assertIn("core_sync_mem_write_u64(", core_c)
        self.assertIn("nvmtl_native_core_runtime_host_signal_event_safe(", core_c)

        ci = read("tools/nullarc_offline_ci.py")
        self.assertIn('"NVMTL_NATIVE_BUS_LOG"', ci)

        phx_test = read("tests/test_native_bus_phx_bridge.c")
        self.assertIn("test_vmidb_shared_transport_lifecycle", phx_test)
        self.assertIn("test_vmidb_shared_requires_connection", phx_test)

        bus_test = read("tests/test_native_metal_bus.c")
        self.assertIn("test_host_event_signal_safe_and_sync_mem", bus_test)
        self.assertIn("test_objc_host_event_and_summary_log", bus_test)

        doc = read("docs/WAVE11-NM2-BUS-TAKEOVER-TRANSPORT.md")
        self.assertIn("VMIDB_SHARED", doc)
        self.assertIn("NVMTL_NATIVE_BUS_TAKEOVER", doc)


if __name__ == "__main__":
    unittest.main()
