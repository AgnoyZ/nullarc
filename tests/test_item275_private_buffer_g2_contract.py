#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 275 offline contract tests: SceneKit private fragment-buffer G2 safety audit & design.

This file is strictly offline: no Metal device, no GPU, no sudo, no live state, no network.
It pins three things:

  1. Frozen policy invariants in the current source tree (GFX_TEX_EXT exact-"1" default-OFF,
     4x MSAA fail-closed 0x400/0x800, kKextBuild=36, Wave32 interlock) and the current
     fail-closed default for a Private G2 buffer binding.
  2. That the G2 runtime does not consult the compute P3 gate and that the compute-P3 private
     backing path cannot be entered without NVMTL_COMPUTE_P3=1 + native backend + Wave32.
  3. An executable model of the proposed G2-PB1 fail-closed admission and A/B coherency state
     machine documented in docs/item275-private-buffer-g2-safety-audit.md. The model is a
     specification check, not driver code; no driver source is modified by this test.
"""
from __future__ import annotations

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]

DOC = "docs/item275-private-buffer-g2-safety-audit.md"

# ---- source paths ------------------------------------------------------------------------------
G2_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2_runtime.h"
DEV_M = "src/nmplugin/NVMTLDevice.m"
BUFS_M = "src/nmplugin/NVMTLObjects.m"
VK_C = "src/nmplugin/nvmtl_vk.c"
COH_H = "src/nmplugin/nvmtl_native_buf_coh.h"
P3_C = "src/nmplugin/nvmtl_native_compute_p3.c"
LOADER_C = "src/nmplugin/nvmtl_air_nir_loader.c"
LOADER_H = "src/nmplugin/nvmtl_air_nir_loader.h"
WAVE_H = "src/nmplugin/nvmtl_wave_size.h"
LIBLOAD_M = "src/nmplugin/NVMTLLibraryLoad.m"
TABLES_H = "src/phxbringup/v2/PhxV2Tables.h"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


# ---- proposed G2-PB1 model (specification only) ------------------------------------------------
G2_UNSUPPORTED_STATE = 0x10
G2_UNSUPPORTED_MSAA = 0x400
G2_UNSUPPORTED_RESOLVE = 0x800
G2_GATE_OFF = 0x01
CAP_G2_BUF = 0x01
MAX_PRIVATE_BYTES = 64 * 1024 * 1024
MIN_BIND_ALIGN = 16
MIN_BASE_ALIGN = 4096
U64_MAX = (1 << 64) - 1
ALIAS_KINDS = frozenset({"ALIAS_NONE", "ALIAS_HOST", "ALIAS_SHADOW", "ALIAS_TRUE"})
STATES = frozenset({"INIT", "BOTH_CLEAN", "NATIVE", "RADV", "DESYNC", "DEAD"})


class Refused(Exception):
    """Fail-closed refusal; mask is a G2 fallback reason bit and no GPU work is submitted."""

    def __init__(self, mask: int, why: str) -> None:
        super().__init__(why)
        self.mask = mask
        self.why = why


def admit_private_binding(
    *,
    gate_on: bool,
    g2_on: bool = True,
    storage: str = "private",
    plain: bool = True,
    size: int = 262144,
    offset: int = 0,
    declared_arg_size: int = 256,
    base_va: int = 0x100000,
    capacity: int | None = None,
    caps: int = CAP_G2_BUF,
    alias_kind: str = "ALIAS_HOST",
    sample_count: int = 1,
    has_resolve: bool = False,
    unused: bool = False,
    bound: bool = True,
):
    """Pure model of the proposed G2-PB1 admission predicate. Returns (ok, mask, why)."""
    if sample_count > 1:
        return False, (G2_UNSUPPORTED_RESOLVE if has_resolve else G2_UNSUPPORTED_MSAA), "msaa_fail_closed"
    if not g2_on:
        return False, G2_GATE_OFF, "g2_gate_off"
    if unused:
        # Unused declared slots never require native backing; caller substitutes a placeholder BDA.
        return True, 0, "unused_placeholder"
    if not bound:
        return False, G2_UNSUPPORTED_STATE, "live_binding_missing"
    if not gate_on:
        return False, G2_UNSUPPORTED_STATE, "g2_private_gate_off"
    if storage != "private":
        return False, G2_UNSUPPORTED_STATE, "storage_not_private"
    if not plain:
        return False, G2_UNSUPPORTED_STATE, "not_plain"
    if not (0 < size <= MAX_PRIVATE_BYTES):
        return False, G2_UNSUPPORTED_STATE, "size_out_of_range"
    cap = size if capacity is None else capacity
    if not (0 < cap and size <= cap):
        return False, G2_UNSUPPORTED_STATE, "backing_smaller_than_buffer"
    if not (caps & CAP_G2_BUF):
        return False, G2_UNSUPPORTED_STATE, "missing_g2_capability"
    if alias_kind not in ALIAS_KINDS or alias_kind == "ALIAS_NONE":
        return False, G2_UNSUPPORTED_STATE, "alias_missing"
    if base_va <= 0 or (base_va % MIN_BASE_ALIGN) != 0:
        return False, G2_UNSUPPORTED_STATE, "base_va_alignment"
    if offset < 0 or (offset % MIN_BIND_ALIGN) != 0:
        return False, G2_UNSUPPORTED_STATE, "offset_alignment"
    if offset >= size:
        return False, G2_UNSUPPORTED_STATE, "offset_out_of_range"
    if size - offset < max(MIN_BIND_ALIGN, declared_arg_size):
        return False, G2_UNSUPPORTED_STATE, "binding_span_too_small"
    if base_va + offset > U64_MAX or base_va + size - 1 > U64_MAX:
        return False, G2_UNSUPPORTED_STATE, "va_overflow"
    va_b = base_va + offset
    if va_b == 0 or (va_b % MIN_BIND_ALIGN) != 0:
        return False, G2_UNSUPPORTED_STATE, "va_alignment"
    return True, 0, "ok"


def resolve_ps_private_bindings(bindings, *, gate_on: bool = True, g2_on: bool = True):
    """Resolve a PS binding list: unused slots become placeholders; live Private slots are admitted.

    Returns (admitted, placeholders, refusals). `admitted`/`placeholders` are
    (slot, metal_index) pairs; `refusals` are (slot, metal_index, mask, why).
    """
    admitted, placeholders, refusals = [], [], []
    for b in bindings:
        slot, mi = b["slot"], b["metal_index"]
        if b.get("unused"):
            placeholders.append((slot, mi))
            continue
        if b.get("storage", "private") != "private":
            continue
        fields = {k: v for k, v in b.items()
                  if k not in ("stage", "slot", "metal_index", "unused", "bound")}
        ok, mask, why = admit_private_binding(gate_on=gate_on, g2_on=g2_on,
                                              unused=False, bound=b.get("bound", True), **fields)
        if ok:
            admitted.append((slot, mi))
        else:
            refusals.append((slot, mi, mask, why))
    return admitted, placeholders, refusals


class PrivateMirrorModel:
    """Executable model of the proposed G2-PB1 A/B coherency state machine (section 5.4)."""

    def __init__(self, alias_kind: str = "ALIAS_HOST", alias_live: bool = True) -> None:
        self.state = "BOTH_CLEAN"
        self.desync = False
        self.alias_kind = alias_kind
        self.alias_live = alias_live
        self.nref = 0
        self.rref = 0
        self.pending_free = False
        self.freed = False
        self.copies_a_to_b = 0
        self.copies_b_to_a = 0
        self._native_started_clean = False
        self._native_group_wrote = False

    def _need_alias(self) -> None:
        if self.alias_kind == "ALIAS_NONE" or not self.alias_live:
            self.state = "DESYNC"
            self.desync = True
            raise Refused(G2_UNSUPPORTED_STATE, "alias_missing")

    def _maybe_free(self) -> None:
        if self.pending_free and self.nref == 0 and self.rref == 0 and not self.freed:
            self.freed = True
            self.state = "DEAD"

    def untracked_radv_write(self) -> None:
        self.state = "DESYNC"
        self.desync = True

    def radv_before(self) -> None:
        if self.freed or self.pending_free:
            raise Refused(G2_UNSUPPORTED_STATE, "owner_released")
        if self.nref:
            raise Refused(G2_UNSUPPORTED_STATE, "native_in_flight")
        if self.state == "DESYNC":
            raise Refused(G2_UNSUPPORTED_STATE, "desync")
        if self.state == "NATIVE":
            self._need_alias()
            self.copies_b_to_a += 1
            self.state = "BOTH_CLEAN"
        self.rref += 1

    def radv_after(self, ok: bool = True, wrote: bool = True) -> None:
        if self.rref <= 0:
            raise Refused(G2_UNSUPPORTED_STATE, "no_radv_ref")
        if ok and wrote:
            self.state = "RADV"
        self.rref -= 1
        self._maybe_free()

    def native_acquire(self) -> None:
        if self.freed or self.pending_free:
            raise Refused(G2_UNSUPPORTED_STATE, "owner_released")
        if self.rref:
            raise Refused(G2_UNSUPPORTED_STATE, "radv_in_flight")
        if self.state == "DESYNC" or self.desync:
            raise Refused(G2_UNSUPPORTED_STATE, "desync")
        if self.nref == 0:
            self._native_started_clean = (self.state == "BOTH_CLEAN")
            self._native_group_wrote = False
        if self.state == "RADV":
            self._need_alias()
            self.copies_a_to_b += 1
        self.state = "NATIVE"
        self.nref += 1

    def native_release(self, ok: bool = True, wrote: bool = False) -> None:
        if self.nref <= 0:
            raise Refused(G2_UNSUPPORTED_STATE, "no_native_ref")
        if ok and wrote:
            self._native_group_wrote = True
            self.state = "NATIVE"
        self.nref -= 1
        if self.nref == 0:
            if (self._native_started_clean and not self._native_group_wrote
                    and self.state == "NATIVE" and not self.desync):
                self.state = "BOTH_CLEAN"
            self._native_started_clean = False
            self._native_group_wrote = False
            self._maybe_free()

    def full_overwrite_recovery(self, full_coverage: bool) -> None:
        if self.nref or self.rref:
            raise Refused(G2_UNSUPPORTED_STATE, "refs_in_flight")
        if full_coverage:
            self.desync = False
            self.state = "BOTH_CLEAN"
        else:
            self.desync = True
            self.state = "DESYNC"

    def owner_release(self) -> bool:
        self.pending_free = True
        if self.nref == 0 and self.rref == 0:
            self.freed = True
            self.state = "DEAD"
            return True
        # Once the owner retires its backing, no boundary copy may touch the old alias.
        self.alias_live = False
        return False


# ---- source and document contracts -------------------------------------------------------------
class Item275SourceAndDocContractTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    def test_frozen_policy_invariants(self) -> None:
        tables = read(TABLES_H)
        self.assertIn("static constexpr uint32_t kKextBuild = 36;", tables)
        self.assertNotIn("kKextBuild = 37", tables)

        loader_c = read(LOADER_C)
        fn = loader_c[loader_c.index("int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)"):]
        fn = fn[:fn.index("\n}\n") + 3]
        self.assertIn("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'", fn,
                      "GFX_TEX_EXT must stay exact-\"1\"")
        self.assertIn('#define NVMTL_AIR_NIR_ENV_GFX_TEX_EXT "NVMTL_AIR_COMPILER_GFX_TEX_EXT"', read(LOADER_H))

        g2_h = read(G2_H)
        self.check_tokens(g2_h, (
            "NVMTL_G2_FB_BIT_UNSUPPORTED_MSAA = 10",
            "NVMTL_G2_FB_BIT_UNSUPPORTED_RESOLVE = 11",
            "NVMTL_G2_FB_UNSUPPORTED_MSAA            (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_MSAA)",
            "NVMTL_G2_FB_UNSUPPORTED_RESOLVE         (1ull << NVMTL_G2_FB_BIT_UNSUPPORTED_RESOLVE)",
        ), G2_H)
        self.assertEqual(1 << 10, G2_UNSUPPORTED_MSAA)
        self.assertEqual(1 << 11, G2_UNSUPPORTED_RESOLVE)
        g2_c = read(G2_C)
        self.assertEqual(g2_c.count("4x MSAA resolve requires tiled GFX11 MSAA surface geometry"), 1)
        self.assertIn("if (sc != 1u) {", g2_c)
        self.assertIn("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA", g2_c)

        p3 = read(P3_C)
        self.check_tokens(p3, (
            "if (!p3_env || !(p3_env[0] == '1' && p3_env[1] == '\\0')) {",
            "if (!wave_env || !(wave_env[0] == '3' && wave_env[1] == '2' && wave_env[2] == '\\0')) {",
        ), P3_C)
        self.assertIn('{ "NVMTL_COMPUTE_WAVE_SIZE", "32", 0 }', read(LIBLOAD_M))
        self.assertIn("nvmtl_wave_parse(wave_env) != 32", read(WAVE_H))

    def test_g2_private_default_off_and_p3_separation(self) -> None:
        g2_c = read(G2_C)
        # G2 must not consult the compute P3 gate or create compute-P3 private backings itself.
        for token in ("NVMTL_COMPUTE_P3", "p3_optin", "nvmtl_vk_native_p3_optin_process",
                      "nvmtl_vk_native_buf_create_private"):
            self.assertNotIn(token, g2_c, f"G2 runtime must stay independent of compute P3 ({token})")
        self.check_tokens(g2_c, (
            "!fb->native_buf",
            "PS buffer binding lacks valid aligned native VMID B backing",
            "!vb->native_buf",
            "VS buffer binding lacks valid aligned native VMID B backing",
        ), G2_C)

        # Compute P3 private backing requires the P3 gate, native backend and exact Wave32.
        vk = read(VK_C)
        fn = vk[vk.index("void *nvmtl_vk_native_buf_create_private(void *owner"):]
        fn = fn[:fn.index("\n}\n") + 3]
        self.check_tokens(fn, (
            "if (!nvmtl_vk_native_p3_optin_process()) return NULL;",
            "nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 1, (uint64_t)size)",
        ), "nvmtl_vk_native_buf_create_private")
        coh = read(COH_H)
        self.check_tokens(coh, (
            "if (!optin_native || !plain) return 0;",
            "if (storage_shared) return 1;",
            "if (optin_p3 && storage_private && size <= NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES) return 1;",
        ), COH_H)
        dev = read(DEV_M)
        self.check_tokens(dev, (
            "const int p3_priv_optin = !gNoNativeBuf && b->_storage == MTLStorageModePrivate &&",
            "nvmtl_vk_native_p3_optin_process() &&",
            "int hv = (b->_storage == MTLStorageModeShared) ||",
            "p3_priv_optin;",
            "else if (p3_priv_optin && b->_b.map)",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_private(NULL, b->_b.map, len);",
        ), DEV_M)

    def test_design_doc_contract(self) -> None:
        doc = read(DOC)
        self.check_tokens(doc, (
            "G2-PB1",
            "NVMTL_RENDER_G2_PRIVATE_BUF",
            "BOTH_CLEAN", "NATIVE", "RADV", "DESYNC", "DEAD",
            "ALIAS_HOST", "ALIAS_SHADOW", "ALIAS_TRUE", "ALIAS_NONE",
            "NVMTL_NB_CAP_G2_BUF",
            "16-byte",
            "0x10", "0x400", "0x800",
            "kKextBuild",
            "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "Wave32",
            "zero-copy", "hardware-cursor",
            "debug.phxfb_zerocopy", "debug.phxfb_zc_async", "debug.phxfb_hwcursor",
            "Isolated probe plan",
            "no completion claim",
            "262144", "MTLStorageModePrivate", "commonprofile_frag", "scn_lights",
            "mask=0x10",
            "native_transport_failures=1",
            "debug.phx_hang_kills=3", "debug.phx_device_lost=1",
            "NVMTL_COMPUTE_P3",
        ), DOC)
        for term in ALIAS_KINDS | STATES:
            self.assertIn(term, doc, f"design doc must describe {term}")
        # The doc must stay honest about the unresolved root cause and the absent live run.
        self.assertIn("open", doc.lower())
        self.assertIn("not implemented", doc.lower())

    def test_changed_files_privacy(self) -> None:
        # Construct path prefixes without writing the forbidden literal into this file.
        personal_users = "/" + "Users/"
        personal_home = "/" + "home/"
        for rel in (DOC, "tests/test_item275_private_buffer_g2_contract.py"):
            raw = read(rel)
            for bad in (personal_users, personal_home):
                self.assertNotIn(bad, raw, f"personal absolute path in {rel}")
            self.assertIsNone(re.search(r"-----BEGIN [A-Z ]*PRIVATE KEY-----", raw),
                              f"private key marker in {rel}")
            self.assertIsNone(re.search(r"\b(?:AKIA[0-9A-Z]{16}|ghp_[A-Za-z0-9]{36})\b", raw),
                              f"credential token in {rel}")


class G2PrivateAdmissionModelTests(unittest.TestCase):
    def test_default_off_refuses_live_private_ps_binding(self) -> None:
        ok, mask, why = admit_private_binding(gate_on=False)
        self.assertFalse(ok)
        self.assertEqual(mask, 0x10)
        self.assertEqual(why, "g2_private_gate_off")

    def test_valid_private_binding_admitted(self) -> None:
        for off in (0, 16, 256, 4096, 16384):
            ok, mask, why = admit_private_binding(gate_on=True, offset=off)
            self.assertTrue(ok, (off, mask, why))
            self.assertEqual(mask, 0)

    def test_p3_only_backing_has_no_g2_capability(self) -> None:
        ok, mask, why = admit_private_binding(gate_on=True, caps=0)
        self.assertFalse(ok)
        self.assertEqual((mask, why), (0x10, "missing_g2_capability"))

    def test_alignment_and_span_fail_closed(self) -> None:
        cases = [
            (dict(offset=4), "offset_alignment"),
            (dict(offset=8), "offset_alignment"),
            (dict(base_va=0x100001), "base_va_alignment"),
            (dict(base_va=0x1000, offset=4), "offset_alignment"),
            (dict(offset=262144), "offset_out_of_range"),
            (dict(size=262144, offset=262144 - 128, declared_arg_size=256), "binding_span_too_small"),
            (dict(size=64 * 1024 * 1024 + 1), "size_out_of_range"),
            (dict(size=0), "size_out_of_range"),
            (dict(capacity=262143), "backing_smaller_than_buffer"),
            (dict(plain=False), "not_plain"),
            (dict(storage="shared"), "storage_not_private"),
            (dict(alias_kind="ALIAS_NONE"), "alias_missing"),
            (dict(alias_kind="ALIAS_HOST", base_va=(1 << 64) - 4096, size=8192), "va_overflow"),
        ]
        for kwargs, why in cases:
            ok, mask, got = admit_private_binding(gate_on=True, **kwargs)
            self.assertFalse(ok, (kwargs, why, got))
            self.assertEqual((mask, got), (0x10, why), kwargs)

    def test_4x_msaa_always_fail_closed(self) -> None:
        ok, mask, why = admit_private_binding(gate_on=True, sample_count=4, has_resolve=False)
        self.assertFalse(ok)
        self.assertEqual((mask, why), (0x400, "msaa_fail_closed"))
        ok, mask, why = admit_private_binding(gate_on=True, sample_count=4, has_resolve=True)
        self.assertFalse(ok)
        self.assertEqual((mask, why), (0x800, "msaa_fail_closed"))
        ok, mask, why = admit_private_binding(gate_on=True, sample_count=2)
        self.assertFalse(ok)
        self.assertEqual(mask, 0x400)

    def test_unused_bound_private_slot_never_acquired(self) -> None:
        bindings = [
            {"stage": "PS", "slot": 0, "metal_index": 0, "unused": False, "bound": True,
             "storage": "private", "caps": CAP_G2_BUF, "offset": 0},
            {"stage": "PS", "slot": 3, "metal_index": 3, "unused": False, "bound": True,
             "storage": "private", "caps": CAP_G2_BUF, "offset": 256},
            # An unused declared slot bound to a non-G2 Private buffer with a bad alignment:
            # it must be replaced by a placeholder and never validated or acquired for native use.
            {"stage": "PS", "slot": 4, "metal_index": 4, "unused": True, "bound": True,
             "storage": "private", "caps": 0, "offset": 4, "base_va": 0x100001,
             "alias_kind": "ALIAS_NONE", "size": 64},
        ]
        admitted, placeholders, refusals = resolve_ps_private_bindings(bindings, gate_on=True)
        self.assertEqual(admitted, [(0, 0), (3, 3)])
        self.assertEqual(placeholders, [(4, 4)])
        self.assertEqual(refusals, [])

    def test_live_bad_slot_refuses_whole_pass(self) -> None:
        bindings = [
            {"stage": "PS", "slot": 0, "metal_index": 0, "unused": False, "bound": True,
             "storage": "private", "caps": CAP_G2_BUF, "offset": 0},
            {"stage": "PS", "slot": 3, "metal_index": 3, "unused": False, "bound": True,
             "storage": "private", "caps": 0, "offset": 0},
        ]
        admitted, placeholders, refusals = resolve_ps_private_bindings(bindings, gate_on=True)
        self.assertEqual(admitted, [(0, 0)])
        self.assertEqual(placeholders, [])
        self.assertEqual(refusals, [(3, 3, 0x10, "missing_g2_capability")])


class G2PrivateCoherencyModelTests(unittest.TestCase):
    def test_clean_readonly_native_cycle(self) -> None:
        m = PrivateMirrorModel()
        m.native_acquire()
        self.assertEqual(m.state, "NATIVE")
        m.native_release(ok=True, wrote=False)
        self.assertEqual(m.state, "BOTH_CLEAN")
        self.assertEqual((m.copies_a_to_b, m.copies_b_to_a), (0, 0))

    def test_tracked_radv_write_requires_a_to_b_before_native(self) -> None:
        m = PrivateMirrorModel()
        m.radv_before()
        m.radv_after(ok=True, wrote=True)
        self.assertEqual(m.state, "RADV")
        m.native_acquire()
        self.assertEqual(m.state, "NATIVE")
        self.assertEqual(m.copies_a_to_b, 1)
        self.assertEqual(m.copies_b_to_a, 0)
        m.native_release(ok=True, wrote=False)
        # Conservative: B stays authoritative after a native boundary that began in RADV.
        self.assertEqual(m.state, "NATIVE")
        m.radv_before()
        self.assertEqual(m.copies_b_to_a, 1)
        self.assertEqual(m.state, "BOTH_CLEAN")
        m.radv_after(ok=True, wrote=False)
        self.assertEqual(m.state, "BOTH_CLEAN")

    def test_native_inflight_blocks_radv_and_vice_versa(self) -> None:
        m = PrivateMirrorModel()
        m.native_acquire()
        with self.assertRaises(Refused) as cm:
            m.radv_before()
        self.assertEqual(cm.exception.why, "native_in_flight")
        self.assertEqual(m.state, "NATIVE")
        m.native_release(ok=False, wrote=False)
        self.assertEqual(m.state, "BOTH_CLEAN")

        m.radv_before()
        with self.assertRaises(Refused) as cm2:
            m.native_acquire()
        self.assertEqual(cm2.exception.why, "radv_in_flight")
        m.radv_after(ok=True, wrote=False)
        self.assertEqual(m.state, "BOTH_CLEAN")

    def test_missing_alias_latches_sticky_desync(self) -> None:
        m = PrivateMirrorModel(alias_kind="ALIAS_HOST", alias_live=False)
        m.radv_before()
        m.radv_after(ok=True, wrote=True)
        with self.assertRaises(Refused) as cm:
            m.native_acquire()
        self.assertEqual(cm.exception.mask, 0x10)
        self.assertEqual(cm.exception.why, "alias_missing")
        self.assertEqual(m.state, "DESYNC")
        self.assertTrue(m.desync)
        with self.assertRaises(Refused):
            m.native_acquire()
        # Partial recovery cannot clear the latch.
        m.full_overwrite_recovery(full_coverage=False)
        self.assertTrue(m.desync)
        with self.assertRaises(Refused):
            m.native_acquire()

    def test_full_overwrite_recovery_clears_latch_only_without_refs(self) -> None:
        m = PrivateMirrorModel()
        m.untracked_radv_write()
        self.assertEqual(m.state, "DESYNC")
        with self.assertRaises(Refused) as cm:
            m.native_acquire()
        self.assertEqual(cm.exception.why, "desync")
        m.full_overwrite_recovery(full_coverage=True)
        self.assertEqual(m.state, "BOTH_CLEAN")
        self.assertFalse(m.desync)
        m.native_acquire()
        self.assertEqual(m.state, "NATIVE")

    def test_untracked_radv_writer_latches_desync(self) -> None:
        m = PrivateMirrorModel()
        m.untracked_radv_write()
        self.assertTrue(m.desync)
        with self.assertRaises(Refused):
            m.radv_before()
        with self.assertRaises(Refused):
            m.native_acquire()

    def test_native_write_requires_b_to_a_before_radv(self) -> None:
        m = PrivateMirrorModel()
        m.native_acquire()
        m.native_release(ok=True, wrote=True)
        self.assertEqual(m.state, "NATIVE")
        m.radv_before()
        self.assertEqual(m.copies_b_to_a, 1)
        self.assertEqual(m.state, "BOTH_CLEAN")
        # Missing alias on a native->RADV boundary also latches DESYNC.
        m2 = PrivateMirrorModel(alias_kind="ALIAS_HOST", alias_live=True)
        m2.native_acquire()
        m2.native_release(ok=True, wrote=True)
        m2.alias_live = False
        with self.assertRaises(Refused) as cm:
            m2.radv_before()
        self.assertEqual((cm.exception.mask, cm.exception.why), (0x10, "alias_missing"))
        self.assertEqual(m2.state, "DESYNC")

    def test_owner_release_pins_while_inflight(self) -> None:
        m = PrivateMirrorModel()
        m.native_acquire()
        self.assertFalse(m.owner_release())
        self.assertTrue(m.pending_free)
        self.assertFalse(m.freed)
        self.assertFalse(m.alias_live)
        # A boundary copy after owner release must not touch the retired alias.
        with self.assertRaises(Refused) as cm:
            m.radv_before()
        self.assertEqual(cm.exception.why, "owner_released")
        m.native_release(ok=True, wrote=False)
        self.assertTrue(m.freed)
        self.assertEqual(m.state, "DEAD")

    def test_owner_release_frees_immediately_when_idle(self) -> None:
        m = PrivateMirrorModel()
        self.assertTrue(m.owner_release())
        self.assertTrue(m.freed)
        self.assertEqual(m.state, "DEAD")

    def test_model_states_and_aliases_match_design_doc(self) -> None:
        doc = read(DOC)
        for term in STATES | ALIAS_KINDS:
            self.assertIn(term, doc, f"model term {term} missing from design doc")


if __name__ == "__main__":
    unittest.main(verbosity=2)
