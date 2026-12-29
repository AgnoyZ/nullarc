#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18C M2 follow-up (Item 277) offline contract: SceneKit shadow-diff desync isolation.

Live evidence (first Wave 18C 780M acceptance, A4-M2: NVMTL_RENDER_G2=1 with
NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 and NVMTL_RENDER_SHADOW_DIFF=1): four snapshot frames produced
`g2_coh_desync_rejects=3` with three lines of

    nvmtl-g2: coh desync reject site=g2_commit plane=1 role=unknown desync=1 coh=BOTH_CLEAN
    in_flight_native=1 in_flight_radv=0 allow_overwrite=0

Root cause: the isolated shadow-diff native submission still acquired/checked the user's original
G2 surface planes through the VMID-B coherency state machine, although color0 was redirected onto a
separate shadow BO and RADV remains authoritative for the user's planes. The RADV reference write
latched sticky desync (no RADV alias), so shadow frames 2..4 were refused at the coherency gate.

This suite pins the offline fix and its contracts:

  1. `nvmtl_g2_runtime_capture_override_color0_va()` marks the capture `shadow_diff_override` and
     `nvmtl_g2_runtime_capture_shadow_diff_active()` exposes it (header + implementation).
  2. `nvmtl_g2_commit_ex_locked()` skips native-buffer coherency ownership (`n_nb = 0`) for a
     shadow-diff override submission, while normal commits keep the sticky-desync fail-closed gate.
  3. The ObjC per-CB G2 plane hooks and RADV read/write classifier remain wired; the fix does not
     weaken the RADV boundary latch.
  4. `tests/test_wave18c_coherency.c` models the exact 4-frame sequence and distinguishes the
     pre-fix 3 rejects from the isolated 0 rejects (run by `make test-wave18c-nm3`).
  5. Frozen invariants: GFX_TEX_EXT exact-"1" default-OFF, 4x MSAA fail-closed (0x400/0x800),
     kKextBuild=36.

Strictly offline: no GPU, no live probes, no sudo, no system changes.
"""
from __future__ import annotations

from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


G2_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2_runtime.h"
VK_C = "src/nmplugin/nvmtl_vk.c"
OBJS_M = "src/nmplugin/NVMTLObjects.m"
EVSYNC_M = "src/nmplugin/NVMTLEventSync.m"
LOADER_C = "src/nmplugin/nvmtl_air_nir_loader.c"
COH_TEST = "tests/test_wave18c_coherency.c"
DOC = "docs/ITEM277-M2-DESYNC-AUDIT.md"
PLAN = "docs/ITEM277-M2-HARDWARE-TEST-PLAN.md"


class Wave18cM2ShadowDiffDesyncContract(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    def test_capture_shadow_diff_override_api(self) -> None:
        rt = read(G2_C)
        self.check_tokens(rt, (
            "int      shadow_diff_override;",
            "cap->color[0].gpu_va = shadow_gpu_va;",
            "cap->shadow_diff_override = 1;",
            "int nvmtl_g2_runtime_capture_shadow_diff_active(const nvmtl_g2_runtime_capture *cap)",
            "return (cap && cap->shadow_diff_override) ? 1 : 0;",
        ), G2_C)
        # The flag is set only after every shadow-span / alignment validation succeeds.
        fn = rt[rt.index("int nvmtl_g2_runtime_capture_override_color0_va"):]
        fn = fn[:fn.index("\n}\n") + 3]
        self.assertLess(fn.index("if (shadow_bytes < need) return -1;"),
                        fn.index("cap->shadow_diff_override = 1;"))
        self.assertIn("return 0;", fn)
        h = read(G2_H)
        self.check_tokens(h, (
            "int nvmtl_g2_runtime_capture_shadow_diff_active(const nvmtl_g2_runtime_capture *cap);",
        ), G2_H)

    def test_g2_commit_coherency_isolation_and_normal_gate(self) -> None:
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.check_tokens(vk, (
            "const int g2_shadow_diff = nvmtl_g2_runtime_capture_shadow_diff_active(cap);",
            "const uint32_t n_nb = g2_shadow_diff ? 0u : nvmtl_g2_runtime_capture_native_buf_count(cap);",
            "Normal (non-shadow-diff) commits still",
            "enforce the sticky desync fail-closed gate.",
            "nvmtl_vk_native_buf_is_coherent(done->native_bufs[i])",
            "nvmtl_vk_g2_desync_reject_log(\"g2_commit\", i, done->native_bufs[i], planes, n_planes, allow_ow);",
            "nvmtl_vk_native_coh_note_desync_reject();",
            "nvmtl_g2_bridge_release_refs(done);",
        ), VK_C)
        # The isolated shadow start must redirect color0 before invoking the commit bridge.
        start = vk[vk.index("nvmtl_vk_native_render_g2_shadow_diff_start"):]
        start = start[:start.index("\n}\n") + 3]
        self.assertLess(start.index("nvmtl_g2_runtime_capture_override_color0_va"),
                        start.index("nvmtl_vk_native_render_g2_commit"))
        # Normal commit call sites still pass the CB plane usage snapshot.
        self.assertIn("nvmtl_vk_native_render_g2_commit_ex2(g2cap, (__bridge void *)g2w, g2wv, g2wsat,",
                      read(OBJS_M))

    def test_objc_per_cb_plane_hooks_and_radv_classifier_intact(self) -> None:
        objs = read(OBJS_M)
        self.check_tokens(objs, (
            "nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_g2NativeBuf);",
            "nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_backBuf->_nativeBuf);",
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, g2ca.native_buf);",
            "nvmtl_cb_g2_plane_note(_cb, fRoot->_g2NativeBuf, NVMTL_G2_PLANE_F_UNSAFE);",
            "nvmtl_g2_runtime_capture_add_native_buf(_g2Cap, fRoot->_g2NativeBuf,",
        ), OBJS_M)
        ev = read(EVSYNC_M)
        self.check_tokens(ev, (
            "memcpy(part->g2Planes, _g2Planes, sizeof part->g2Planes);",
            "part->g2HadWriteEncoder = write_enc ? YES : NO;",
            "nvmtl_vk_native_buf_after_radv_ex(root->_g2NativeBuf, ok,",
            "nvmtl_part_g2_plane_radv_wrote(part, root->_g2NativeBuf));",
            "objc_getAssociatedObject(self, &nvmtl_g2_plane_marks_key)",
        ), EVSYNC_M)
        # The shadow-diff fix must not bypass the RADV-boundary sticky latch.
        self.assertIn("nvmtl_g2_coh_radv_after(&nb->coh, (ok && radv_wrote) ? 1 : 0, nb->radv_map != NULL, &nb->desync);",
                      read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c"))

    def test_offline_model_test_reproduces_three_rejects(self) -> None:
        t = read(COH_TEST)
        self.check_tokens(t, (
            "static uint32_t m2_shadow_diff_model(int isolated, int *out_desync, nvmtl_buf_coh *out_coh)",
            "CHECK(legacy == 3u); /* A4-M2 pre-fix model reproduces g2_coh_desync_rejects=3 */",
            "CHECK(isolated == 0u); /* Item 277 shadow-diff isolated commit records 0 desync rejects */",
            "CHECK(desync == 1);    /* RADV reference write still latches sticky desync under shadow-diff */",
            "test_m2_shadow_diff_desync_model();",
        ), COH_TEST)
        mk = read("Makefile")
        self.assertIn("python3 -B tests/test_wave18c_m2_shadow_diff_desync.py", mk)

    def test_frozen_invariants_preserved(self) -> None:
        loader = read(LOADER_C)
        self.assertIn("return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||",
                      loader)
        self.assertIn("int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)\n{\n    return (gfx_tex_ext_env && gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0') ? 1 : 0;",
                      loader.replace("\r\n", "\n"))
        g2h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
        self.assertIn("#define NVMTL_G2_FB_UNSUPPORTED_MSAA            (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_MSAA)", g2h)
        self.assertIn("#define NVMTL_G2_FB_UNSUPPORTED_RESOLVE         (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_RESOLVE)", g2h)
        self.assertIn("NVMTL_G2_FB_BIT_UNSUPPORTED_MSAA = 10,", g2h)
        self.assertIn("NVMTL_G2_FB_BIT_UNSUPPORTED_RESOLVE = 11,", g2h)
        self.assertIn("static constexpr uint32_t kKextBuild = 36;", read("src/phxbringup/v2/PhxV2Tables.h"))
        self.assertTrue((ROOT / DOC).is_file(), f"{DOC} missing")
        self.assertTrue((ROOT / PLAN).is_file(), f"{PLAN} missing")


if __name__ == "__main__":
    unittest.main(verbosity=2)
