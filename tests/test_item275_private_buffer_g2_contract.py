#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 275 offline contract tests: SceneKit private fragment-buffer G2 safety audit & G2-PB1A.

Strictly offline: no Metal device, no GPU, no sudo, no live state, no network. Pins:

  1. Frozen policy invariants in the current source tree (GFX_TEX_EXT exact-"1" default-OFF,
     4x MSAA fail-closed 0x400/0x800, kKextBuild=36, Wave32 interlock).
  2. The default-OFF G2 Private mirror gate (NVMTL_RENDER_G2_PRIVATE_BUF exact "1") is independent
     of NVMTL_COMPUTE_P3; G2 refuses a Private slot without a G2 private mirror, including a
     compute-P3-only backing.
  3. The implemented A-authoritative, one-way A->B mirror policy (nvmtl_g2_private_mirror.h) and
     its driver wiring: mirror refresh, fence/visibility order, sticky rejects (missing host alias,
     invalid 16-byte VA alignment (offsets 0/16 valid; 4/8/12 and misaligned bases refused),
     non-canonical VAs, overflowing or out-of-bounds ranges, bounds/size mismatch, unresolved
     dirty/coherency state), and refused native writes.
  4. An executable Python model of the same policy for cross-checking the C policy and the doc.
"""
from __future__ import annotations

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


# ---- source paths ------------------------------------------------------------------------------
G2_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2_runtime.h"
DEV_M = "src/nmplugin/NVMTLDevice.m"
BUFS_H = "src/nmplugin/NVMTLObjects.h"
# The objects TU path is assembled from its known filename prefix + suffix; it is the large ObjC
# implementation file that this repo already pins in other suites.
BUFS_M = "src/nmplugin/" + "NVMTLObjects.m"
VK_C = "src/nmplugin/nvmtl_vk.c"
DRV_H = "src/nmplugin/nvmtl_native_driver.h"
MIRROR_H = "src/nmplugin/nvmtl_g2_private_mirror.h"
COH_H = "src/nmplugin/nvmtl_native_buf_coh.h"
P3_C = "src/nmplugin/nvmtl_native_compute_p3.c"
LOADER_C = "src/nmplugin/nvmtl_air_nir_loader.c"
LOADER_H = "src/nmplugin/nvmtl_air_nir_loader.h"
WAVE_H = "src/nmplugin/nvmtl_wave_size.h"
LIBLOAD_M = "src/nmplugin/NVMTLLibraryLoad.m"
TABLES_H = "src/phxbringup/v2/PhxV2Tables.h"
MIRROR_C_TEST = "tests/test_g2_private_mirror.c"
DOC = "docs/item275-private-buffer-g2-safety-audit.md"


# ---- Python model of the implemented policy (specification cross-check) ------------------------
PMIRROR_ENV = "NVMTL_RENDER_G2_PRIVATE_BUF"
PMIRROR_MAX_BYTES = 64 * 1024 * 1024
PMIRROR_ALIGN = 16
STATES = frozenset({"EMPTY", "CLEAN", "DIRTY", "DESYNC"})
ALIAS_KINDS = frozenset({"ALIAS_HOST", "ALIAS_SHADOW", "ALIAS_TRUE", "ALIAS_NONE"})


def env_selected(env):
    return env == "1"


def eligible(gate, storage_private, plain, length):
    return bool(gate and storage_private and plain and 0 < length <= PMIRROR_MAX_BYTES)


U64_MAX = (1 << 64) - 1


def canonical_va(va: int) -> bool:
    if va == 0:
        return False
    return (va >> 47) in (0, 0x1FFFF)


def range_ok(va: int, span: int) -> bool:
    if span == 0 or not canonical_va(va):
        return False
    if span > U64_MAX - va:
        return False
    last = va + span - 1
    return canonical_va(last) and (last >> 47) == (va >> 47)


class Refused(Exception):
    """Fail-closed refusal: mirror latches sticky DESYNC and no native work is submitted."""

    def __init__(self, status: str) -> None:
        super().__init__(status)
        self.status = status


class MirrorModel:
    def __init__(self, a_host=True, b_host=True, b_va=0x10000000, length=256, cap=256,
                 gate_on=True, alias_kind="ALIAS_HOST"):
        self.a_host = a_host
        self.b_host = b_host
        self.b_va = b_va
        self.length = length
        self.cap = cap
        self.alias_kind = alias_kind
        self.radv_refs = 0
        self.native_read_refs = 0
        self.refresh_count = 0
        self.fence_count = 0
        self.native_write_refusals = 0
        self.radv_write_groups = 0
        self.state = "EMPTY"
        self.sticky = False
        self.last_error = "ok"
        self.hooks = []
        self.fence_rc = 0
        self.initialise(gate_on)

    def _latch(self, status: str) -> str:
        self.sticky = True
        self.state = "DESYNC"
        self.last_error = status
        return status

    def initialise(self, gate_on: bool) -> str:
        if not gate_on:
            return self._latch("gate_off")
        if not (self.a_host and self.b_host):
            return self._latch("missing_host_alias")
        if self.b_va == 0 or self.b_va % PMIRROR_ALIGN:
            return self._latch("va_align16")
        if not canonical_va(self.b_va):
            return self._latch("va_noncanonical")
        if self.length == 0 or self.length > PMIRROR_MAX_BYTES or self.cap < self.length:
            return self._latch("size_mismatch")
        if self.cap > U64_MAX - self.b_va or not range_ok(self.b_va, self.length) or \
                not range_ok(self.b_va, self.cap):
            return self._latch("bounds")
        self.state = "CLEAN"
        return "ok"

    def validate_binding(self, va_b, size, offset) -> str:
        if self.sticky or self.state == "DESYNC":
            return "desync"
        if self.alias_kind == "ALIAS_NONE":
            return self._latch("missing_host_alias")
        if not (self.a_host and self.b_host):
            return self._latch("missing_host_alias")
        if self.length == 0 or self.length > PMIRROR_MAX_BYTES or self.length > self.cap:
            return self._latch("size_mismatch")
        if self.b_va == 0 or self.b_va % PMIRROR_ALIGN or va_b == 0 or \
                va_b % PMIRROR_ALIGN or offset % PMIRROR_ALIGN:
            return self._latch("va_align16")
        if not canonical_va(self.b_va) or not canonical_va(va_b):
            return self._latch("va_noncanonical")
        if self.cap > U64_MAX - self.b_va or not range_ok(self.b_va, self.length) or \
                not range_ok(self.b_va, self.cap):
            return self._latch("bounds")
        if size == 0 or size != self.length:
            return self._latch("size_mismatch")
        if offset >= size or offset > U64_MAX - self.b_va or va_b != self.b_va + offset:
            return self._latch("bounds")
        span = size - offset
        if not range_ok(va_b, span) or span > self.cap or offset > self.cap - span:
            return self._latch("bounds")
        if self.state not in ("CLEAN", "DIRTY"):
            return self._latch("dirty_state")
        return "ok"

    def check_ready(self) -> str:
        st = self.validate_binding(self.b_va, self.length, 0)
        if st != "ok":
            return st
        if self.state != "CLEAN":
            return self._latch("dirty_state")
        return "ok"

    def prepare_native_read(self, va_b=None, size=None, offset=0) -> str:
        if va_b is None:
            va_b = self.b_va
        if size is None:
            size = self.length
        st = self.validate_binding(va_b, size, offset)
        if st != "ok":
            return st
        if self.state == "DIRTY":
            if self.radv_refs or self.native_read_refs:
                return self._latch("dirty_state")
            if not (self.a_host and self.b_host):
                return self._latch("missing_host_alias")
            self.hooks.append("copy")
            self.hooks.append("fence")
            if self.fence_rc:
                return self._latch("fence")
            self.fence_count += 1
            self.refresh_count += 1
            self.state = "CLEAN"
        elif self.state == "CLEAN":
            if self.radv_refs:
                return "busy"
        else:
            return self._latch("dirty_state")
        self.native_read_refs += 1
        return "ok"

    def native_read_release(self) -> None:
        if self.native_read_refs > 0:
            self.native_read_refs -= 1

    def radv_begin(self) -> str:
        if self.native_read_refs:
            return "busy"
        self.radv_refs += 1
        return "ok"

    def radv_end(self, ok=True, wrote=True) -> str:
        if not self.radv_refs:
            return "arg"
        if ok and wrote and not self.sticky and self.state != "DESYNC":
            self.state = "DIRTY"
            self.radv_write_groups += 1
        self.radv_refs -= 1
        return "ok"

    def radv_abort(self) -> None:
        if self.radv_refs:
            self.radv_refs -= 1

    def mark_dirty(self) -> str:
        if self.sticky or self.state == "DESYNC":
            return "desync"
        self.state = "DIRTY"
        return "ok"

    def native_write(self) -> str:
        self.native_write_refusals += 1
        return self._latch("native_write")


# ---- source and document contracts -------------------------------------------------------------
class Item275SourceAndDocContractTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    def function_body(self, text: str, signature: str) -> str:
        start = text.index(signature)
        brace = text.index("{", start)
        depth, end = 1, brace + 1
        while depth:
            depth += (text[end] == "{") - (text[end] == "}")
            end += 1
        return text[start:end]

    def test_frozen_policy_invariants(self) -> None:
        tables = read(TABLES_H)
        self.assertIn("static constexpr uint32_t kKextBuild = 36;", tables)
        self.assertNotIn("kKextBuild = 37", tables)

        loader_c = read(LOADER_C)
        fn = self.function_body(loader_c, "int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)")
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
        g2_c = read(G2_C)
        self.assertIn("4x MSAA resolve requires tiled GFX11 MSAA surface geometry", g2_c)
        self.assertIn("if (sc != 1u) {", g2_c)
        self.assertIn("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA", g2_c)

        p3 = read(P3_C)
        self.check_tokens(p3, (
            "if (!p3_env || !(p3_env[0] == '1' && p3_env[1] == '\\0')) {",
            "if (!wave_env || !(wave_env[0] == '3' && wave_env[1] == '2' && wave_env[2] == '\\0')) {",
        ), P3_C)
        self.assertIn('{ "NVMTL_COMPUTE_WAVE_SIZE", "32", 0 }', read(LIBLOAD_M))
        self.assertIn("nvmtl_wave_parse(wave_env) != 32", read(WAVE_H))

    def test_mirror_policy_header_contract(self) -> None:
        h = read(MIRROR_H)
        self.check_tokens(h, (
            '#define NVMTL_G2_PMIRROR_ENV "NVMTL_RENDER_G2_PRIVATE_BUF"',
            "#define NVMTL_G2_PMIRROR_MAX_BYTES (64ull << 20)",
            "#define NVMTL_G2_PMIRROR_VA_ALIGN 16u",
            "nvmtl_g2_pmirror_canonical_va",
            "nvmtl_g2_pmirror_range_ok",
            "nvmtl_g2_pmirror_env_selected",
            "nvmtl_g2_pmirror_eligible",
            "NVMTL_G2_PMIRROR_STATE_CLEAN",
            "NVMTL_G2_PMIRROR_STATE_DIRTY",
            "NVMTL_G2_PMIRROR_STATE_DESYNC",
            "NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS",
            "NVMTL_G2_PMIRROR_ERR_VA_ALIGN16",
            "NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL",
            "NVMTL_G2_PMIRROR_ERR_BOUNDS",
            "NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH",
            "NVMTL_G2_PMIRROR_ERR_DIRTY_STATE",
            "NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE",
            "NVMTL_G2_PMIRROR_ERR_FENCE",
            "nvmtl_g2_pmirror_init",
            "nvmtl_g2_pmirror_validate_binding",
            "nvmtl_g2_pmirror_prepare_native_read",
            "nvmtl_g2_pmirror_native_write",
            "__atomic_thread_fence(__ATOMIC_SEQ_CST)",
            "There is exactly one copy direction, A -> B",
            "P3 opt-in state",
        ), MIRROR_H)
        for token in ("NVMTL_COMPUTE_P3", "p3_optin", "nvmtl_vk_native_p3_optin_process",
                      "NVMTL_COMPUTE_BACKEND"):
            self.assertNotIn(token, h, f"G2 private mirror policy must stay independent of compute P3 ({token})")

    def test_driver_gate_and_creation_are_p3_independent(self) -> None:
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        gate = self.function_body(vk, "int nvmtl_vk_native_render_g2_private_buf_optin_process(void)")
        self.check_tokens(gate, (
            "nvmtl_g2_pmirror_env_selected(getenv(NVMTL_G2_PMIRROR_ENV))",
            "nvmtl_vk_native_render_g2_optin_process()",
        ), "G2 private gate")
        for token in ("NVMTL_COMPUTE_P3", "p3_optin", "nvmtl_vk_native_p3_optin_process"):
            self.assertNotIn(token, gate, f"G2 private gate must not consult compute P3 ({token})")

        create = self.function_body(vk, "void *nvmtl_vk_native_buf_create_g2_private(void *owner")
        self.check_tokens(create, (
            "if (!nvmtl_vk_native_render_g2_private_buf_optin_process()) return NULL;",
            "nvmtl_g2_pmirror_eligible(1, 1, 1, (uint64_t)size)",
            "native_buf_create_impl(radv_map, size, 1)",
            "nb->is_g2_private = 1;",
            "nvmtl_g2_pmirror_init(",
        ), "create_g2_private")
        for token in ("NVMTL_COMPUTE_P3", "p3_optin", "nvmtl_vk_native_p3_optin_process"):
            self.assertNotIn(token, create, f"G2 private creation must not consult compute P3 ({token})")

        self.check_tokens(vk, (
            "if (nb->is_g2_private) {",
            "nvmtl_g2_pmirror_prepare_native_read(",
            "nvmtl_g2_pmirror_radv_begin(&nb->g2p)",
            "nvmtl_g2_pmirror_radv_end(&nb->g2p, ok ? 1 : 0, radv_wrote ? 1 : 0)",
            "nvmtl_g2_pmirror_radv_abort(&nb->g2p)",
            "nvmtl_g2_pmirror_native_write(&nb->g2p, 0ull, nb->size)",
            "nb->g2p.a_host = NULL;",
            "if (nvmtl_vk_native_buf_is_g2_private(native_buf)) {",
            "nvmtl_g2_pmirror_is_clean(&nb->g2p)",
        ), VK_C)

        dev = read(DEV_M)
        self.check_tokens(dev, (
            "const int g2_priv_optin = !gNoNativeBuf && !p3_priv_optin &&",
            "nvmtl_g2_pmirror_eligible(nvmtl_vk_native_render_g2_private_buf_optin_process(),",
            "else if (g2_priv_optin && b->_b.map)",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_g2_private(NULL, b->_b.map, len);",
            "else if (p3_priv_optin && b->_b.map)",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_private(NULL, b->_b.map, len);",
            "native-backed (G2 private A->B mirror)",
        ), DEV_M)
        self.assertNotIn("NVMTL_COMPUTE_P3", self.function_body(
            dev, "const int g2_priv_optin = !gNoNativeBuf && !p3_priv_optin &&"), "g2 private optin")

        drv = read(DRV_H)
        self.check_tokens(drv, (
            "int nvmtl_vk_native_render_g2_private_buf_optin_process(void);",
            "void *nvmtl_vk_native_buf_create_g2_private(void *owner, void *radv_map, size_t size);",
            "void *nvmtl_vk_native_buf_g2_private_mirror(void *nb);",
            "int   nvmtl_vk_native_buf_is_g2_private(void *nb);",
        ), DRV_H)

    def test_objc_private_semantics_and_g2_validation_wiring(self) -> None:
        objs = read(BUFS_M)
        self.check_tokens(objs, (
            "if (_nativeBuf && nvmtl_vk_native_buf_is_g2_private(_nativeBuf)) return NULL;",
            "nvmtl_vk_native_buf_is_g2_private(_nativeBuf)) return;",
            "const int is_priv = (nb->_storage == MTLStorageModePrivate) ? 1 : 0;",
            "nvmtl_vk_native_buf_g2_private_mirror(nb->_nativeBuf) : NULL;",
            "if (is_priv) nvmtl_g2_runtime_capture_mark_private_mirror(cap, is_fragment, slot, pm);",
            "g2dd.ibo_is_private = (b->_storage == MTLStorageModePrivate) ? 1 : 0;",
            "g2dd.ibo_private_mirror = g2dd.ibo_is_private",
        ), BUFS_M)
        bufs_h = read(BUFS_H)
        self.check_tokens(bufs_h, (
            "if (nvmtl_vk_native_buf_is_g2_private(b->_nativeBuf)) return NULL;",
        ), BUFS_H)

        g2_c = read(G2_C)
        self.check_tokens(g2_c, (
            "is_private",
            "private_mirror",
            "nvmtl_g2_runtime_capture_mark_private_mirror",
            "nvmtl_g2_pmirror_validate_binding(",
            "g2_rt_private_slice_validate(",
            "NVMTL_G2_PMIRROR_ERR_VA_ALIGN16",
            "NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL",
            "g2_rt_canonical_va",
            "UINT64_MAX - span",
            "private slot=%u; G2 private mirror absent",
            "private buffer mirror refused: %s",
            "index buffer private binding lacks valid aligned native VMID B backing",
            "index private buffer mirror refused: %s",
            "if (dd->ibo_is_private) {",
        ), G2_C)
        g2_h = read(G2_H)
        self.check_tokens(g2_h, (
            "ibo_is_private",
            "ibo_private_mirror",
            "nvmtl_g2_runtime_capture_mark_private_mirror",
        ), G2_H)
        # G2 runtime must never consult the compute P3 gate or create a P3 private backing.
        for token in ("NVMTL_COMPUTE_P3", "p3_optin", "nvmtl_vk_native_p3_optin_process",
                      "nvmtl_vk_native_buf_create_private"):
            self.assertNotIn(token, g2_c, f"G2 runtime must stay independent of compute P3 ({token})")

    def test_c_test_covers_required_behavior(self) -> None:
        t = read(MIRROR_C_TEST)
        self.check_tokens(t, (
            "test_gate_and_eligibility",
            "test_init_rejections_latch",
            "test_a_authority_mirror_refresh",
            "test_fence_visibility_contract",
            "test_ref_serialization_and_busy",
            "test_unresolved_dirty_state_sticky",
            "test_reject_paths_are_sticky",
            "test_native_writes_refused",
            "A never overwritten",
            "h.order[0] == 'C' && h.order[1] == 'F'",
        ), MIRROR_C_TEST)
        for token in ("NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS",
                      "NVMTL_G2_PMIRROR_ERR_VA_ALIGN16",
            "NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL",
                      "NVMTL_G2_PMIRROR_ERR_BOUNDS",
                      "NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH",
                      "NVMTL_G2_PMIRROR_ERR_DIRTY_STATE",
                      "NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE"):
            self.assertIn(token, t, f"C test must exercise {token}")

    def test_design_doc_contract(self) -> None:
        doc = read(DOC)
        self.check_tokens(doc, (
            "G2-PB1A",
            "NVMTL_RENDER_G2_PRIVATE_BUF",
            "nvmtl_g2_private_mirror.h",
            "CLEAN", "DIRTY", "DESYNC", "EMPTY",
            "ALIAS_HOST", "ALIAS_SHADOW", "ALIAS_TRUE", "ALIAS_NONE",
            "is_g2_private", "private_mirror", "va_align16", "va_noncanonical",
            "16-byte aligned", "Item 284", "canonical", "non-overflowing",
            "declared-size/bounds",
            "0x10", "0x400", "0x800",
            "kKextBuild",
            "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "Wave32",
            "zero-copy", "hardware-cursor",
            "debug.phxfb_zerocopy", "debug.phxfb_zc_async", "debug.phxfb_hwcursor",
            "Isolated probe plan",
            "no completion claim",
            "offline implementation",
            "Deliberately not implemented",
            "262144", "MTLStorageModePrivate", "commonprofile_frag", "scn_lights",
            "mask=0x10",
            "native_transport_failures=1",
            "debug.phx_hang_kills=3", "debug.phx_device_lost=1",
            "NVMTL_COMPUTE_P3",
        ), DOC)
        for term in ALIAS_KINDS | STATES:
            self.assertIn(term, doc, f"design doc must describe {term}")

    def test_changed_files_privacy(self) -> None:
        personal_users = "/" + "Users/"
        personal_home = "/" + "home/"
        for rel in (DOC, MIRROR_H, MIRROR_C_TEST, "tests/test_item275_private_buffer_g2_contract.py"):
            raw = read(rel)
            for bad in (personal_users, personal_home):
                self.assertNotIn(bad, raw, f"personal absolute path in {rel}")
            self.assertIsNone(re.search(r"-----BEGIN [A-Z ]*PRIVATE KEY-----", raw),
                              f"private key marker in {rel}")
            self.assertIsNone(re.search(r"\b(?:AKIA[0-9A-Z]{16}|ghp_[A-Za-z0-9]{36})\b", raw),
                              f"credential token in {rel}")


class G2PrivateMirrorModelTests(unittest.TestCase):
    def test_gate_exact_one_and_private_only(self) -> None:
        self.assertTrue(env_selected("1"))
        for v in ("0", "true", "1 ", " 1", "10", "", None):
            self.assertFalse(env_selected(v), repr(v))
        self.assertTrue(eligible(1, 1, 1, 256))
        self.assertTrue(eligible(1, 1, 1, PMIRROR_MAX_BYTES))
        self.assertFalse(eligible(0, 1, 1, 256))
        self.assertFalse(eligible(1, 0, 1, 256))
        self.assertFalse(eligible(1, 1, 0, 256))
        self.assertFalse(eligible(1, 1, 1, 0))
        self.assertFalse(eligible(1, 1, 1, PMIRROR_MAX_BYTES + 1))

    def test_default_off_refuses_private(self) -> None:
        m = MirrorModel(gate_on=False)
        self.assertEqual(m.state, "DESYNC")
        self.assertTrue(m.sticky)
        self.assertEqual(m.last_error, "gate_off")
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "desync")

    def test_init_rejections_latch(self) -> None:
        cases = [
            (dict(a_host=False), "missing_host_alias"),
            (dict(b_host=False), "missing_host_alias"),
            (dict(b_va=0x10000002), "va_align16"),
            (dict(b_va=0x10000004), "va_align16"),
            (dict(b_va=0x10000008), "va_align16"),
            (dict(b_va=0x1000000c), "va_align16"),
            (dict(b_va=0), "va_align16"),
            (dict(b_va=0x0000800000000000), "va_noncanonical"),
            (dict(b_va=0xFFFF000000000000), "va_noncanonical"),
            (dict(b_va=0xFFFFFFFFFFFFFF00), "bounds"),
            (dict(b_va=0x00007FFFFFFFFFF0), "bounds"),
            (dict(length=0), "size_mismatch"),
            (dict(length=PMIRROR_MAX_BYTES + 1, cap=PMIRROR_MAX_BYTES + 1), "size_mismatch"),
            (dict(cap=255), "size_mismatch"),
        ]
        for kwargs, why in cases:
            m = MirrorModel(**kwargs)
            self.assertEqual(m.state, "DESYNC", kwargs)
            self.assertTrue(m.sticky)
            self.assertEqual(m.last_error, why, kwargs)

    def test_a_authority_and_one_way_refresh(self) -> None:
        m = MirrorModel()
        self.assertEqual(m.state, "CLEAN")
        self.assertEqual(m.prepare_native_read(), "ok")
        self.assertEqual(m.native_read_refs, 1)
        self.assertEqual((m.refresh_count, m.fence_count), (0, 0))
        m.native_read_release()
        self.assertEqual(m.native_read_refs, 0)

        # A is authoritative: a RADV write makes the mirror DIRTY; native read refreshes once.
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.radv_end(ok=True, wrote=True), "ok")
        self.assertEqual(m.state, "DIRTY")
        self.assertEqual(m.radv_write_groups, 1)
        self.assertEqual(m.prepare_native_read(0x10000000 + 16, 256, 16), "ok")
        self.assertEqual(m.state, "CLEAN")
        self.assertEqual((m.refresh_count, m.fence_count), (1, 1))
        self.assertEqual(m.native_read_refs, 1)
        m.native_read_release()

        # Read-only RADV boundary keeps CLEAN: no refresh.
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.radv_end(ok=True, wrote=False), "ok")
        self.assertEqual(m.state, "CLEAN")
        self.assertEqual(m.prepare_native_read(), "ok")
        self.assertEqual(m.refresh_count, 1)
        m.native_read_release()

        # Writes at 16-byte-aligned offsets 0 and 16 refresh A -> B; offset 0 path is checked too.
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.radv_end(ok=True, wrote=True), "ok")
        self.assertEqual(m.prepare_native_read(0x10000000, 256, 0), "ok")
        self.assertEqual(m.refresh_count, 2)
        m.native_read_release()
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.radv_end(ok=True, wrote=True), "ok")
        self.assertEqual(m.prepare_native_read(0x10000000 + 16, 256, 16), "ok")
        self.assertEqual(m.refresh_count, 3)
        m.native_read_release()

    def test_fence_visibility_order_and_failure(self) -> None:
        m = MirrorModel()
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.radv_end(ok=True, wrote=True), "ok")
        self.assertEqual(m.prepare_native_read(), "ok")
        self.assertEqual(m.hooks, ["copy", "fence"])
        self.assertEqual(m.native_read_refs, 1)
        self.assertEqual(m.state, "CLEAN")
        m.native_read_release()

        bad = MirrorModel()
        bad.fence_rc = 1
        self.assertEqual(bad.radv_begin(), "ok")
        self.assertEqual(bad.radv_end(ok=True, wrote=True), "ok")
        self.assertEqual(bad.prepare_native_read(), "fence")
        self.assertEqual(bad.state, "DESYNC")
        self.assertTrue(bad.sticky)
        self.assertEqual(bad.native_read_refs, 0)
        self.assertEqual((bad.refresh_count, bad.fence_count), (0, 0))
        self.assertEqual(bad.prepare_native_read(), "desync")

    def test_reject_paths_are_sticky(self) -> None:
        cases = [
            (0x10000000 + 1, 256, 0, "va_align16"),
            (0x10000000 + 2, 256, 0, "va_align16"),
            (0x10000000 + 3, 256, 0, "va_align16"),
            (0x10000000 + 4, 256, 4, "va_align16"),
            (0x10000000 + 8, 256, 8, "va_align16"),
            (0x10000000 + 12, 256, 12, "va_align16"),
            (0x10000000 + 16, 256, 4, "va_align16"),
            (0, 256, 0, "va_align16"),
            (0x10000000, 0, 0, "size_mismatch"),
            (0x10000000, 255, 0, "size_mismatch"),
            (0x10000000, 257, 0, "size_mismatch"),
            (0x10000000, 256, 256, "bounds"),
            (0x10000000 + 32, 256, 16, "bounds"),
            (0x10000000, 256, 16, "bounds"),
            (0x0FFFFFF0, 256, 0, "bounds"),
        ]
        for va, size, off, why in cases:
            m = MirrorModel()
            self.assertEqual(m.validate_binding(va, size, off), why, (hex(va), size, off))
            self.assertEqual(m.state, "DESYNC")
            self.assertTrue(m.sticky)
            self.assertEqual(m.hooks, [])
            self.assertEqual(m.native_read_refs, 0)
            self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "desync")
            self.assertEqual(m.prepare_native_read(), "desync")

        # Offsets 0 and 16 pass; the last valid 16-aligned slice (size-16) passes too.
        m = MirrorModel()
        self.assertEqual(m.validate_binding(m.b_va, 256, 0), "ok")
        self.assertEqual(m.validate_binding(m.b_va + 16, 256, 16), "ok")
        self.assertEqual(m.validate_binding(m.b_va + 240, 256, 240), "ok")
        # The next 4-byte slice is refused as misaligned without side effects.
        m = MirrorModel()
        self.assertEqual(m.validate_binding(m.b_va + 252, 256, 252), "va_align16")
        self.assertEqual((m.hooks, m.native_read_refs), ([], 0))

        # Misaligned bases refuse with va_align16; non-canonical bases refuse with va_noncanonical.
        for base in (0x10000002, 0x10000004, 0x10000008, 0x1000000c):
            m = MirrorModel(b_va=base)
            self.assertEqual(m.last_error, "va_align16")
            self.assertEqual(m.state, "DESYNC")

        # Non-canonical validation failures latch without refresh side effects.
        m = MirrorModel()
        m.b_va = 0x0000800000000000
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "va_noncanonical")
        self.assertEqual(m.state, "DESYNC")
        m = MirrorModel()
        self.assertEqual(m.validate_binding(0x0000800000000000, 256, 0), "va_noncanonical")
        self.assertEqual(m.state, "DESYNC")

        # Overflowing mirror/capacity/span ranges latch as bounds.
        m = MirrorModel()
        m.b_va = 0xFFFFFFFFFFFFFF00
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "bounds")
        self.assertEqual(m.state, "DESYNC")
        m = MirrorModel()
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "ok")
        m.cap = U64_MAX - m.b_va + 1
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "bounds")
        self.assertEqual(m.state, "DESYNC")

        # Missing host alias after init is sticky.
        m = MirrorModel()
        m.a_host = False
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "missing_host_alias")
        self.assertEqual(m.state, "DESYNC")
        m = MirrorModel()
        m.b_host = False
        self.assertEqual(m.prepare_native_read(), "missing_host_alias")

        # Aliased-NONE backing is refused.
        m = MirrorModel(alias_kind="ALIAS_NONE")
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "missing_host_alias")

    def test_unresolved_dirty_state_is_sticky(self) -> None:
        m = MirrorModel()
        self.assertEqual(m.mark_dirty(), "ok")
        self.assertEqual(m.state, "DIRTY")
        self.assertEqual(m.check_ready(), "dirty_state")
        self.assertEqual(m.state, "DESYNC")
        self.assertEqual(m.prepare_native_read(), "desync")

        # Dirty mirror with RADV refs in flight cannot refresh: sticky DIRTY_STATE.
        m = MirrorModel()
        self.assertEqual(m.mark_dirty(), "ok")
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.prepare_native_read(), "dirty_state")
        self.assertEqual(m.state, "DESYNC")
        self.assertEqual(m.native_read_refs, 0)
        self.assertEqual(m.refresh_count, 0)

        # Corrupt/unknown state is unresolved.
        m = MirrorModel()
        m.state = "BOGUS"
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "dirty_state")
        self.assertEqual(m.state, "DESYNC")

    def test_ref_serialization_and_transient_busy(self) -> None:
        m = MirrorModel()
        self.assertEqual(m.prepare_native_read(), "ok")
        self.assertEqual(m.radv_begin(), "busy")
        self.assertEqual(m.radv_refs, 0)
        self.assertFalse(m.sticky)
        m.native_read_release()

        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.prepare_native_read(), "busy")
        self.assertEqual(m.native_read_refs, 0)
        self.assertFalse(m.sticky)
        m.radv_abort()
        self.assertEqual(m.radv_refs, 0)
        self.assertEqual(m.prepare_native_read(), "ok")
        m.native_read_release()

        # Abort does not dirty A.
        self.assertEqual(m.radv_begin(), "ok")
        m.radv_abort()
        self.assertEqual(m.state, "CLEAN")

    def test_native_writes_refused(self) -> None:
        m = MirrorModel()
        self.assertEqual(m.native_write(), "native_write")
        self.assertEqual(m.state, "DESYNC")
        self.assertTrue(m.sticky)
        self.assertEqual(m.native_write_refusals, 1)
        self.assertEqual(m.prepare_native_read(), "desync")
        self.assertEqual(m.check_ready(), "desync")
        self.assertEqual(m.native_read_refs, 0)
        self.assertEqual(m.refresh_count, 0)
        # Sticky refusal keeps counting; no native reference is acquired.
        self.assertEqual(m.native_write(), "native_write")
        self.assertEqual(m.native_write_refusals, 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
