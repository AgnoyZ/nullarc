#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18C follow-up offline contract: SceneKit !"air.arg_unused" buffer BDAs, isolated
shadow-diff coherency ownership and the gated Managed VMID-B snapshot mirror.

The first Wave 18C 780M live acceptance exposed three blockers, each now owned by a merged
Item contract on main and pinned here as a cross-item regression guard:

  1. SceneKit commonprofile_vert/commonprofile_frag AIR marks buffer arguments
     !"air.arg_unused" (e.g. scn_commonprofile) while Graphics ABI v2 still counts them as
     dense buffer slots. Item 285 preserves the dense slot and flags buffer_unused_mask; the G2
     runtime accepts unbound unused declared slots with a safe placeholder BDA and still fails
     closed for live missing bindings with slot/mask diagnostics.
  2. With NVMTL_RENDER_SHADOW_DIFF=1, the G2 native shadow pass renders color0 into an isolated
     shadow BO while RADV stays authoritative for the user's planes. Item 277 marks the capture
     shadow_diff_override and the commit bridge skips native coherency ownership for that shadow
     submission only; normal non-shadow-diff commits keep the fail-closed desync gate.
  3. SceneKit vertex/index buffers are MTLStorageModeManaged. Item 287 provides the persistent
     VMID-B read-only snapshot mirror behind the exact-"1" default-OFF NVMTL_RENDER_G2_MANAGED_BUF
     gate with an ordered exclusive snapshot; PR #244's bind-time memcpy helper is not ported.

Strictly offline: no GPU, no sudo, no live state.
"""
from __future__ import annotations

from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def buffer_impl_text() -> str:
    """Return the Objective-C G2 capture/buffer implementation text without hard-coding its path."""
    for p in sorted((ROOT / "src/nmplugin").glob("*.m")):
        t = p.read_text(encoding="utf-8")
        if "nvmtl_g2_capture_bind_buffer" in t:
            return t
    raise AssertionError("Objective-C G2 capture buffer implementation not found")


LOADER_H = "src/nmplugin/nvmtl_air_nir_loader.h"
LOADER_C = "src/nmplugin/nvmtl_air_nir_loader.c"
G1_H = "src/nmplugin/nvmtl_native_render_g1_runtime.h"
G1_C = "src/nmplugin/nvmtl_native_render_g1_runtime.c"
G2_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2_runtime.h"
VK_C = "src/nmplugin/nvmtl_vk.c"
PMIRROR_H = "src/nmplugin/nvmtl_g2_private_mirror.h"
MMIRROR_H = "src/nmplugin/nvmtl_g2_managed_mirror.h"
RUNTIME_TEST = "tests/test_native_render_g2_runtime.c"
LOADER_TEST = "tests/test_air_nir_loader.c"
DOC = "docs/wave18c-scenekit-followup.md"


class Wave18cFollowupContractTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    def test_unused_buffer_binding_map_contract(self) -> None:
        lh = read(LOADER_H)
        self.check_tokens(lh, (
            "uint32_t buffer_unused_mask;",
            "Unused !\"air.arg_unused\" buffer arguments still occupy a dense compiler slot in the Graphics ABI v2",
            "int nvmtl_air_nir_parse_graphics_buffer_usage(const char *ll, uint32_t stage,",
        ), LOADER_H)
        lc = read(LOADER_C)
        self.check_tokens(lc, (
            "uint8_t  unused;",
            "air_gfx_arg_unused_explicit",
            "elems[n_elems].unused = (air_gfx_arg_unused_explicit(abody, ablen) == 1) ? 1u : 0u;",
            "if (elems[i].unused) out->buffer_unused_mask |= (1u << bslot);",
            "int nvmtl_air_nir_parse_graphics_buffer_usage(const char *ll, uint32_t stage,",
        ), LOADER_C)
        g1h = read(G1_H)
        self.assertIn("uint32_t buffer_unused_mask;", g1h)
        g1c = read(G1_C)
        self.assertIn("out->buffer_unused_mask = bmap.buffer_unused_mask;", g1c)

    def test_g2_runtime_unused_buffer_placeholder_and_fail_closed(self) -> None:
        rt = read(G2_C)
        self.check_tokens(rt, (
            "out->buffer_unused_mask = bmap.buffer_unused_mask;",
            "const uint32_t vs_unused_raw = vsc->has_binding_map ? vsc->buffer_unused_mask : 0u;",
            "const uint32_t ps_unused_raw = psc->has_binding_map ? psc->buffer_unused_mask : 0u;",
            "g2_rt_check_capture_usage(pl, 0, vsc, &uerr)",
            "g2_rt_check_capture_usage(pl, 1, psc, &uerr)",
            "if ((vs_unused & (1u << b)) != 0u) continue;",
            "if ((ps_unused & (1u << b)) != 0u) continue;",
            "missing declared VS buffer BDA (slot=%u metal_index=%u vs_mask=0x%08x ",
            "missing declared PS buffer BDA (slot=%u metal_index=%u ps_mask=0x%08x ",
            "unused_mask=0x%08x n_buf=%u",
            "no safe placeholder BDA available for unused buffer slot",
            "if ((vs_unused & (1u << b)) != 0u) continue; /* unused arg owns no vertex layout */",
            "if (!has_vdesc && vs_nb > 0u && (vs_unused & 1u) == 0u) {",
        ), G2_C)
        rt_h = read(G2_H)
        self.assertIn("int nvmtl_g2_runtime_capture_shadow_diff_active(const nvmtl_g2_runtime_capture *cap);",
                      rt_h)
        self.assertIn("int      shadow_diff_override;", rt)
        self.assertIn("int nvmtl_g2_runtime_capture_shadow_diff_active(const nvmtl_g2_runtime_capture *cap)", rt)
        self.assertIn("return (cap && cap->shadow_diff_override) ? 1 : 0;", rt)
        self.assertIn("cap->shadow_diff_override = 1;", rt)

    def test_shadow_diff_commit_coherency_bypass(self) -> None:
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.check_tokens(vk, (
            "const int g2_shadow_diff = nvmtl_g2_runtime_capture_shadow_diff_active(cap);",
            "const uint32_t n_nb = g2_shadow_diff ? 0u : nvmtl_g2_runtime_capture_native_buf_count(cap);",
            "enforce the sticky desync fail-closed gate.",
        ), VK_C)

    def test_managed_buffer_native_mirror_contract(self) -> None:
        dev = read("src/nmplugin/NVMTLDevice.m")
        self.check_tokens(dev, (
            "b->_storage == MTLStorageModeManaged && b->_shadow.map && b->_b.buf &&",
            "nvmtl_vk_native_render_g2_managed_buf_optin_process()",
            "nvmtl_buf_settle(b);",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_g2_managed(NULL, b->_shadow.map, len);",
        ), "NVMTLDevice.m")
        # Item 287: creation must stay behind the default-OFF Managed gate, not PR #244's ungated path.
        self.assertNotIn("nvmtl_vk_native_buf_create(NULL, b->_shadow.map, len)", dev)
        mirror = read(MMIRROR_H)
        self.check_tokens(mirror, (
            '#define NVMTL_G2_MMIRROR_ENV "NVMTL_RENDER_G2_MANAGED_BUF"',
            "nvmtl_g2_mmirror_env_selected",
            "return (env && env[0] == '1' && env[1] == '\\0') ? 1 : 0;",
            "It is NEVER copied",
            "from the shadow at bind time and there is NO B -> A copy.",
        ), MMIRROR_H)
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.assertIn("if (!nvmtl_vk_native_render_g2_managed_buf_optin_process()) return NULL;", vk)
        objs = buffer_impl_text()
        # PR #244's bind-time shadow -> VMID-B memcpy must NOT be ported.
        self.assertNotIn("nvmtl_g2_sync_managed_native_buf", objs)
        self.assertNotIn("memcpy(nh, nb->_shadow.map, n);", objs)
        self.check_tokens(objs, (
            "nvmtl_vk_native_buf_g2_managed_shadow_modified(_nativeBuf);",
            "nvmtl_vk_native_buf_g2_managed_mirror(nb->_nativeBuf)",
            "nvmtl_g2_runtime_capture_mark_managed_mirror(cap, is_fragment, slot, mm);",
        ), "ObjC G2 buffer capture")

    def test_offline_unit_tests_cover_followup(self) -> None:
        lt = read(LOADER_TEST)
        self.check_tokens(lt, (
            "test_item285_graphics_buffer_unused_metadata",
            "CHECK_EQ_U32(bm.buffer_unused_mask, 0x6u);",
            "CHECK_EQ_U32(bu.buffer_unused_mask, 0x6u);",
        ), LOADER_TEST)
        t = read(RUNTIME_TEST)
        self.check_tokens(t, (
            "test_item285_unused_buffer_slots",
            "force_vs_unused_mask",
            "force_ps_unused_mask",
            "Item285 explicit unused VS declared slot accepts missing Metal binding and commits",
            "Item285 explicit unused PS declared slot accepts missing Metal binding and commits",
            "Item285 live missing VS buffer BDA still fails closed with slot/mask diagnostic",
            "Item285 live missing PS buffer BDA still fails closed with slot/mask diagnostic",
            "Item 277 successful shadow color0 override marks the capture shadow-diff active",
            "nvmtl_g2_runtime_capture_shadow_diff_active(cap) == 1",
        ), RUNTIME_TEST)

    def test_doc_and_frozen_invariants(self) -> None:
        d = read(DOC)
        self.check_tokens(d, (
            "Wave 18C follow-up",
            "missing declared VS buffer BDA",
            "air.arg_unused",
            "buffer_unused_mask",
            "shadow-diff",
            "g2_coh_desync_rejects",
            "NVMTLDriver.bundle",
            "NVMTL_RENDER_G2_MANAGED_BUF",
            "NVMTL_RENDER_G2_PRIVATE_BUF",
            "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "4x MSAA",
        ), DOC)
        # Frozen policy pins: all opt-in gates exact-"1" default-OFF; 4x MSAA fail-closed; kKextBuild 36.
        lh = read(LOADER_H)
        self.assertIn('#define NVMTL_AIR_NIR_ENV_GFX_TEX_EXT "NVMTL_AIR_COMPILER_GFX_TEX_EXT"', lh)
        lc = read(LOADER_C)
        self.assertIn("return (gfx_tex_ext_env && gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0') ? 1 : 0;",
                      lc)
        pm = read(PMIRROR_H)
        self.assertIn('#define NVMTL_G2_PMIRROR_ENV "NVMTL_RENDER_G2_PRIVATE_BUF"', pm)
        self.assertIn("return (env && env[0] == '1' && env[1] == '\\0') ? 1 : 0;", pm)
        mm = read(MMIRROR_H)
        self.assertIn('#define NVMTL_G2_MMIRROR_ENV "NVMTL_RENDER_G2_MANAGED_BUF"', mm)
        self.assertIn("return (env && env[0] == '1' && env[1] == '\\0') ? 1 : 0;", mm)
        self.assertIn("NVMTL_G2_FB_UNSUPPORTED_MSAA", read(G2_H))
        self.assertIn("kKextBuild = 36", read("src/phxbringup/v2/PhxV2Tables.h"))
        for rel in (LOADER_H, LOADER_C, G1_H, G1_C, G2_C, G2_H, VK_C,
                    PMIRROR_H, MMIRROR_H, RUNTIME_TEST, LOADER_TEST, DOC):
            raw = read(rel)
            self.assertNotIn("/" + "Users/", raw, rel)
            self.assertNotIn("/" + "home/", raw, rel)


if __name__ == "__main__":
    unittest.main(verbosity=2)
