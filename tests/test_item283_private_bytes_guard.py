#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 283 offline contract and model tests: Private newBufferWithBytes fail-closed guard.

Strictly offline: no Metal device, no GPU, no sudo, no live state, no network. Pins:

  1. `newBufferWithBytes:length:options:` unconditionally suppresses native backing for
     MTLStorageModePrivate (independent of compute/P3) before calling newBufferWithLength,
     and never calls a G2 private mirror or compute-P3 private backing helper.
  2. The sibling Private no-copy refusal and the existing Shared/Managed creation paths are
     preserved.
  3. A Python model over P3 on/off x Shared/Managed/Private verifies backing identity
     (NONE / SHARED_NATIVE / P3_PRIVATE / G2_PRIVATE_MIRROR), upload target, initialization
     invariants, contents visibility and G2 private admission.
  4. A pre-fix model variant reproduces the stray Shared native backing under P3 to prove the
     model detects the defect this contract guards against.
  5. Frozen policy invariants remain: NVMTL_RENDER_G2_PRIVATE_BUF and GFX_TEX_EXT exact-"1"
     default-OFF, kKextBuild=36, Wave32 interlock, G2 native writes refused.
"""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]

DEV_M = "src/nmplugin/NVMTLDevice.m"
CONTRACT_M = "src/nmplugin/NVMTLDevice_contract.m"
OBJS_H = "src/nmplugin/NVMTLObjects.h"
G2_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
MIRROR_H = "src/nmplugin/nvmtl_g2_private_mirror.h"
P3_C = "src/nmplugin/nvmtl_native_compute_p3.c"
LOADER_C = "src/nmplugin/nvmtl_air_nir_loader.c"
LOADER_H = "src/nmplugin/nvmtl_air_nir_loader.h"
WAVE_H = "src/nmplugin/nvmtl_wave_size.h"
LIBLOAD_M = "src/nmplugin/NVMTLLibraryLoad.m"
TABLES_H = "src/phxbringup/v2/PhxV2Tables.h"
DOC = "docs/item283-private-bytes-guard.md"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def objs_impl_rel() -> str:
    """Resolve the large NVMTLObjects implementation TU without hard-coding its basename."""
    matches = sorted((ROOT / "src/nmplugin").glob("NVMTLObjects*.m"))
    if len(matches) != 1:
        raise AssertionError(f"expected one NVMTLObjects*.m implementation, found {len(matches)}")
    return matches[0].relative_to(ROOT).as_posix()


def function_body(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


# ---- model of the driver's buffer creation decisions -------------------------------------------
SHARED = "Shared"
MANAGED = "Managed"
PRIVATE = "Private"

BACKING_NONE = "NONE"
BACKING_SHARED = "SHARED_NATIVE"
BACKING_P3 = "P3_PRIVATE"
BACKING_G2 = "G2_PRIVATE_MIRROR"

# contents kinds, matching -[NVMTLBuffer contents] / nvmtl_buf_cpu().
CONTENTS_NULL = "NULL"
CONTENTS_A_MAP = "A_MAP"
CONTENTS_SHADOW = "SHADOW"
CONTENTS_B_HOST = "B_HOST"

MAX_P3_BYTES = 64 * 1024 * 1024
MAX_G2_BYTES = 64 * 1024 * 1024


@dataclass
class BufferState:
    storage_final: str
    storage_during_create: str
    backing: str
    g2_mirror: bool
    mirror_state: str | None
    a_map: bool
    shadow: bool
    a_value: str | None
    b_value: str | None
    shadow_value: str | None
    contents_kind: str
    copy_target: str | None
    did_modify: bool
    g_no_native_during_create: int
    g_no_native_after: int
    untouched_native: bool = True
    native_write_refusals: int = 0


def _contents_kind(backing: str, a_map: bool, shadow: bool) -> str:
    if backing == BACKING_G2:
        return CONTENTS_NULL
    if shadow:
        return CONTENTS_SHADOW
    if backing in (BACKING_SHARED, BACKING_P3):
        return CONTENTS_B_HOST
    if a_map:
        return CONTENTS_A_MAP
    return CONTENTS_NULL


def simulate_length(storage: str, *, length: int = 256, p3: bool = False, g2_render: bool = False,
                    g2_gate: bool = False, any_optin: bool | None = None, g_no_native: int = 0,
                    managed_sysmem: bool = False, skip_zero: bool = False) -> BufferState:
    """Model of -newBufferWithLength:options: (Item 275/283 source decisions)."""
    if any_optin is None:
        any_optin = bool(p3 or g2_render)
    eligible = 0 < length <= MAX_P3_BYTES
    p3_priv_optin = bool(
        not g_no_native and storage == PRIVATE and p3 and eligible
    )
    g2_priv_optin = bool(
        not g_no_native and not p3_priv_optin and storage == PRIVATE
        and g2_gate and g2_render and eligible and length <= MAX_G2_BYTES
    )
    hv = (
        storage == SHARED
        or (storage == MANAGED and managed_sysmem)
        or p3_priv_optin
        or g2_priv_optin
    )
    a_map = bool(hv)
    shadow = bool(storage == MANAGED and not a_map)

    a_value: str | None = None
    shadow_value: str | None = None
    if not skip_zero:
        if a_map:
            a_value = "zero"
        if shadow:
            shadow_value = "zero"
    else:
        if a_map:
            a_value = "uninit"
        if shadow:
            shadow_value = "uninit"

    backing = BACKING_NONE
    b_value: str | None = None
    mirror_state: str | None = None
    if not g_no_native:
        if storage == SHARED and a_map and any_optin:
            backing = BACKING_SHARED
            b_value = a_value
        elif g2_priv_optin and a_map:
            backing = BACKING_G2
            mirror_state = "CLEAN"
            b_value = a_value  # native_buf_create_impl seeds B from A
        elif p3_priv_optin and a_map:
            backing = BACKING_P3
            b_value = a_value

    contents = _contents_kind(backing, a_map, shadow)
    return BufferState(
        storage_final=storage,
        storage_during_create=storage,
        backing=backing,
        g2_mirror=(backing == BACKING_G2),
        mirror_state=mirror_state,
        a_map=a_map,
        shadow=shadow,
        a_value=a_value,
        b_value=b_value,
        shadow_value=shadow_value,
        contents_kind=contents,
        copy_target=None,
        did_modify=False,
        g_no_native_during_create=g_no_native,
        g_no_native_after=g_no_native,
    )


def simulate_bytes(storage: str, *, length: int = 256, p3: bool = False, g2_render: bool = False,
                   g2_gate: bool = False, any_optin: bool | None = None,
                   managed_sysmem: bool = False, payload: str | None = "payload",
                   guard: bool = True, prefix_p3_rule: bool = False,
                   g_no_native_in: int = 0) -> BufferState:
    """Model of -newBufferWithBytes:length:options:.

    guard=True is the Item 283 fixed rule `if (priv) gNoNativeBuf = 1;`.
    prefix_p3_rule=True models the pre-fix condition
    `if (priv && !nvmtl_vk_native_p3_optin_process()) gNoNativeBuf = 1;`.
    """
    priv = storage == PRIVATE
    o2 = SHARED if priv else storage
    skip_zero = payload is not None
    prev_no_native = g_no_native_in
    g_no_native = g_no_native_in
    if guard:
        if priv:
            g_no_native = 1
    elif prefix_p3_rule:
        if priv and not p3:
            g_no_native = 1
    else:
        raise ValueError("select guard=True or prefix_p3_rule=True")

    buf = simulate_length(
        o2, length=length, p3=p3, g2_render=g2_render, g2_gate=g2_gate,
        any_optin=any_optin, g_no_native=g_no_native, managed_sysmem=managed_sysmem,
        skip_zero=skip_zero,
    )
    g_no_native_after = prev_no_native

    copy_target: str | None = None
    if payload is not None and buf.contents_kind != CONTENTS_NULL:
        copy_target = buf.contents_kind
        if buf.contents_kind == CONTENTS_A_MAP:
            buf.a_value = payload
        elif buf.contents_kind == CONTENTS_SHADOW:
            buf.shadow_value = payload
        elif buf.contents_kind == CONTENTS_B_HOST:
            buf.b_value = payload

    if priv:
        buf.storage_final = PRIVATE
    if payload is not None and buf.shadow:
        buf.did_modify = True

    buf.copy_target = copy_target
    buf.g_no_native_during_create = g_no_native
    buf.g_no_native_after = g_no_native_after
    return buf


def g2_private_admission(buf: BufferState) -> str:
    """Model of G2 private-slot validation: a Private slot needs the G2 private mirror."""
    if buf.storage_final != PRIVATE:
        return "not_private"
    if not buf.g2_mirror or buf.backing != BACKING_G2:
        return "mirror_absent"
    if buf.mirror_state != "CLEAN":
        return "dirty_state"
    if buf.contents_kind != CONTENTS_NULL:
        return "contents_exposed"
    return "ok"


def backing_identity_for(probe: str) -> str:
    """Public helper label used by tests to make backing identity explicit."""
    return {
        "none": BACKING_NONE,
        "shared": BACKING_SHARED,
        "p3": BACKING_P3,
        "g2": BACKING_G2,
    }[probe]


# ---- source and document contracts -------------------------------------------------------------
class Item283SourceContractTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    def test_new_buffer_with_bytes_unconditionally_suppresses_private_native_backing(self) -> None:
        dev = read(DEV_M)
        body = function_body(
            dev,
            "- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)len "
            "options:(MTLResourceOptions)opt {",
        )
        self.check_tokens(body, (
            "int priv = (((opt >> MTLResourceStorageModeShift) & 0xF) == MTLStorageModePrivate);",
            "MTLResourceOptions o2 = priv ? ((opt & ~(MTLResourceOptions)(0xF << "
            "MTLResourceStorageModeShift)) | MTLResourceStorageModeShared) : opt;",
            "gZeroSkip = bytes != NULL;",
            "const int prevNoNative = gNoNativeBuf;",
            "if (priv) gNoNativeBuf = 1;",
            "id<MTLBuffer> b = [self newBufferWithLength:len options:o2];",
            "gNoNativeBuf = prevNoNative;",
            "gZeroSkip = 0;",
            "if (b && b.contents && bytes) memcpy(b.contents, bytes, len);",
            "if (b && priv) ((NVMTLBuffer *)b)->_storage = MTLStorageModePrivate;",
            "if (b && bytes && ((NVMTLBuffer *)b)->_shadow.map) "
            "[b didModifyRange:NSMakeRange(0, len)];",
            "Item 283",
        ), "newBufferWithBytes")
        # The Private suppression is unconditional and is the only gNoNativeBuf=1 assignment.
        self.assertEqual(body.count("gNoNativeBuf = 1"), 1, body)
        self.assertEqual(body.count("gNoNativeBuf = prevNoNative"), 1, body)
        # No P3 gate, no G2 private gate, and no native-backing allocation in this path.
        for token in (
            "nvmtl_vk_native_p3_optin_process",
            "NVMTL_COMPUTE_P3",
            "nvmtl_vk_native_render_g2_private_buf_optin_process",
            "NVMTL_RENDER_G2_PRIVATE_BUF",
            "nvmtl_vk_native_buf_create",
            "nvmtl_vk_native_buf_create_private",
            "nvmtl_vk_native_buf_create_g2_private",
            "nvmtl_vk_native_any_optin_process",
            "nvmtl_vk_native_optin_process",
        ):
            self.assertNotIn(token, body, f"Private bytes path must not consult {token}")
        # Ordering: suppress before create, restore after create, copy before storage restore.
        order = [
            "gZeroSkip = bytes != NULL;",
            "const int prevNoNative = gNoNativeBuf;",
            "if (priv) gNoNativeBuf = 1;",
            "[self newBufferWithLength:len options:o2]",
            "gNoNativeBuf = prevNoNative;",
            "gZeroSkip = 0;",
            "memcpy(b.contents, bytes, len)",
            "_storage = MTLStorageModePrivate",
            "_shadow.map) [b didModifyRange:",
        ]
        positions = [body.index(t) for t in order]
        self.assertEqual(positions, sorted(positions), "newBufferWithBytes ordering changed")

        # There is exactly one newBufferWithBytes implementation in the plugin umbrella.
        self.assertEqual(dev.count("- (id<MTLBuffer>)newBufferWithBytes:("), 1)
        for src in sorted((ROOT / "src/nmplugin").glob("*.m")):
            if src.name == "NVMTLDevice.m":
                continue
            self.assertNotIn("- (id<MTLBuffer>)newBufferWithBytes:(",
                             src.read_text(encoding="utf-8"), src.name)

    def test_length_path_keeps_native_selection_guarded_and_preserves_shared_managed(self) -> None:
        dev = read(DEV_M)
        body = function_body(
            dev,
            "- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len "
            "options:(MTLResourceOptions)opt {",
        )
        self.check_tokens(body, (
            "const int p3_priv_optin = !gNoNativeBuf && b->_storage == MTLStorageModePrivate &&",
            "const int g2_priv_optin = !gNoNativeBuf && !p3_priv_optin &&",
            "b->_storage == MTLStorageModePrivate &&",
            "int hv = (b->_storage == MTLStorageModeShared) ||",
            "(b->_storage == MTLStorageModeManaged && getenv(\"NVMTL_MANAGED_SYSMEM\")) ||",
            "p3_priv_optin || g2_priv_optin;",
            "if (!gZeroSkip) nvmtl_zero_new_buffer(b, len);",
            "if (!gNoNativeBuf && !b->_hostPtr && !b->_shadow.map && !b->_heap && "
            "!b->_subHeap && !b->_b.imported) {",
            "if (b->_storage == MTLStorageModeShared && b->_b.map && "
            "nvmtl_vk_native_any_optin_process())",
            "b->_nativeBuf = nvmtl_vk_native_buf_create(NULL, b->_b.map, len);",
            "else if (g2_priv_optin && b->_b.map)",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_g2_private(NULL, b->_b.map, len);",
            "else if (p3_priv_optin && b->_b.map)",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_private(NULL, b->_b.map, len);",
        ), "newBufferWithLength")
        # gNoNativeBuf gates both the P3/G2 opt-in predicates and the native branch itself.
        self.assertIn("const int g2_priv_optin = !gNoNativeBuf && !p3_priv_optin &&", body)
        self.assertLess(body.index("if (!gZeroSkip) nvmtl_zero_new_buffer(b, len);"),
                        body.index("nvmtl_vk_native_buf_create_g2_private(NULL, b->_b.map, len)"))

    def test_private_nocopy_still_refused_and_private_semantics_remain(self) -> None:
        contract = read(CONTRACT_M)
        body = function_body(
            contract,
            "- (id)newBufferWithBytesNoCopy:(void *)a0 length:(NSUInteger)a1 "
            "options:(NSUInteger)a2 deallocator:(id)a3",
        )
        self.check_tokens(body, (
            "const MTLStorageMode sm = (MTLStorageMode)((a2 >> MTLResourceStorageModeShift) & 0xF);",
            "if (sm == MTLStorageModePrivate || sm == MTLStorageModeMemoryless) {",
            "return nil;",
        ), "newBufferWithBytesNoCopy")
        self.assertNotIn("nvmtl_vk_native_buf_create", body)
        self.assertNotIn("gNoNativeBuf = 0", body)

        objs = read(objs_impl_rel())
        self.check_tokens(objs, (
            "if (is_priv) nvmtl_g2_runtime_capture_mark_private_mirror(cap, is_fragment, slot, pm);",
            "if (_nativeBuf && nvmtl_vk_native_buf_is_g2_private(_nativeBuf)) return NULL;",
            "if (_nativeBuf && nvmtl_vk_native_buf_is_g2_private(_nativeBuf)) return;",
            "if (_nativeBuf) {",
            "void *h = nvmtl_vk_native_buf_host(_nativeBuf);",
            "if (h) { nvmtl_vk_native_buf_touch(_nativeBuf); return h; }",
        ), "NVMTLObjects contents/didModify")
        self.check_tokens(read(OBJS_H), (
            "if (nvmtl_vk_native_buf_is_g2_private(b->_nativeBuf)) return NULL;",
            "return b->_b.map;",
        ), OBJS_H)
        self.assertNotIn("newBufferWithBytes:", objs)

    def test_g2_runtime_still_requires_private_mirror_and_native_writes_refused(self) -> None:
        self.check_tokens(read(G2_C), (
            "private slot=%u; G2 private mirror absent",
            "private buffer mirror refused: %s",
            "if (dd->ibo_is_private) {",
            "index buffer private binding lacks valid aligned native VMID B backing",
        ), G2_C)
        for token in ("NVMTL_COMPUTE_P3", "p3_optin", "nvmtl_vk_native_p3_optin_process",
                      "nvmtl_vk_native_buf_create_private"):
            self.assertNotIn(token, read(G2_C))
        self.check_tokens(read(MIRROR_H), (
            "nvmtl_g2_pmirror_native_write",
            "NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE",
            "There is exactly one copy direction, A -> B",
        ), MIRROR_H)

    def test_frozen_policy_invariants(self) -> None:
        tables = read(TABLES_H)
        self.assertIn("static constexpr uint32_t kKextBuild = 36;", tables)
        self.assertNotIn("kKextBuild = 37", tables)

        loader_c = read(LOADER_C)
        fn = function_body(loader_c, "int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)")
        self.assertIn("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'", fn)
        self.assertIn('#define NVMTL_AIR_NIR_ENV_GFX_TEX_EXT "NVMTL_AIR_COMPILER_GFX_TEX_EXT"',
                      read(LOADER_H))
        self.check_tokens(read(MIRROR_H), (
            '#define NVMTL_G2_PMIRROR_ENV "NVMTL_RENDER_G2_PRIVATE_BUF"',
            "nvmtl_g2_pmirror_env_selected",
        ), MIRROR_H)
        self.check_tokens(read(P3_C), (
            "if (!p3_env || !(p3_env[0] == '1' && p3_env[1] == '\\0')) {",
            "if (!wave_env || !(wave_env[0] == '3' && wave_env[1] == '2' && wave_env[2] == '\\0')) {",
        ), P3_C)
        self.assertIn('{ "NVMTL_COMPUTE_WAVE_SIZE", "32", 0 }', read(LIBLOAD_M))
        self.assertIn("nvmtl_wave_parse(wave_env) != 32", read(WAVE_H))

    def test_design_doc_contract(self) -> None:
        doc = read(DOC)
        self.check_tokens(doc, (
            "Item 283", "Item 281",
            "newBufferWithBytes:length:options:",
            "gNoNativeBuf", "NVMTL_COMPUTE_P3",
            "Shared", "Managed", "Private",
            "fail-closed", "RADV fallback",
            "NVMTL_RENDER_G2_PRIVATE_BUF", "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "A-authoritative", "G2 private mirror",
            "native backing", "contents",
            "kKextBuild", "Wave32",
            "no hardware", "offline",
        ), DOC)
        for term in ("SHARED_NATIVE", "P3_PRIVATE", "G2_PRIVATE_MIRROR", "NONE"):
            self.assertIn(term, doc, f"design doc must name backing identity {term}")

    def test_changed_files_privacy(self) -> None:
        personal_users = "/" + "Users/"
        personal_home = "/" + "home/"
        for rel in (DOC, "tests/test_item283_private_bytes_guard.py"):
            raw = read(rel)
            for bad in (personal_users, personal_home):
                self.assertNotIn(bad, raw, f"personal absolute path in {rel}")
            self.assertIsNone(re.search(r"-----BEGIN [A-Z ]*PRIVATE KEY-----", raw),
                              f"private key marker in {rel}")
            self.assertIsNone(re.search(r"\b(?:AKIA[0-9A-Z]{16}|ghp_[A-Za-z0-9]{36})\b", raw),
                              f"credential token in {rel}")


class Item283ModelTests(unittest.TestCase):
    GATE_COMBOS = [
        (p3, g2_render, g2_gate)
        for p3 in (False, True)
        for g2_render in (False, True)
        for g2_gate in (False, True)
    ]

    def test_backing_identity_labels(self) -> None:
        self.assertEqual(backing_identity_for("none"), "NONE")
        self.assertEqual(backing_identity_for("shared"), "SHARED_NATIVE")
        self.assertEqual(backing_identity_for("p3"), "P3_PRIVATE")
        self.assertEqual(backing_identity_for("g2"), "G2_PRIVATE_MIRROR")

    def test_private_bytes_never_get_native_backing_for_any_gate_combo(self) -> None:
        for p3, g2_render, g2_gate in self.GATE_COMBOS:
            with self.subTest(p3=p3, g2_render=g2_render, g2_gate=g2_gate):
                buf = simulate_bytes(
                    PRIVATE, p3=p3, g2_render=g2_render, g2_gate=g2_gate,
                    guard=True,
                )
                self.assertEqual(buf.storage_final, PRIVATE)
                self.assertEqual(buf.storage_during_create, SHARED)
                self.assertEqual(buf.backing, BACKING_NONE)
                self.assertFalse(buf.g2_mirror)
                self.assertIsNone(buf.mirror_state)
                self.assertIsNone(buf.b_value)
                self.assertTrue(buf.a_map)
                self.assertFalse(buf.shadow)
                self.assertEqual(buf.contents_kind, CONTENTS_A_MAP)
                self.assertEqual(buf.copy_target, CONTENTS_A_MAP)
                self.assertEqual(buf.a_value, "payload")
                self.assertFalse(buf.did_modify)
                self.assertEqual(buf.g_no_native_during_create, 1)
                self.assertEqual(buf.g_no_native_after, 0)
                self.assertEqual(g2_private_admission(buf), "mirror_absent")

    def test_private_bytes_null_payload_is_zero_filled_without_native_backing(self) -> None:
        for p3, g2_render, g2_gate in self.GATE_COMBOS:
            with self.subTest(p3=p3, g2_render=g2_render, g2_gate=g2_gate):
                buf = simulate_bytes(
                    PRIVATE, p3=p3, g2_render=g2_render, g2_gate=g2_gate,
                    payload=None, guard=True,
                )
                self.assertEqual(buf.backing, BACKING_NONE)
                self.assertEqual(buf.a_value, "zero")
                self.assertIsNone(buf.b_value)
                self.assertIsNone(buf.copy_target)
                self.assertEqual(buf.storage_final, PRIVATE)
                self.assertFalse(buf.g2_mirror)
                self.assertEqual(g2_private_admission(buf), "mirror_absent")

    def test_private_bytes_restores_previous_no_native_state(self) -> None:
        for seed in (0, 1):
            buf = simulate_bytes(PRIVATE, p3=True, g2_render=True, g2_gate=True,
                                 g_no_native_in=seed, guard=True)
            self.assertEqual(buf.g_no_native_during_create, 1)
            self.assertEqual(buf.g_no_native_after, seed)
            self.assertEqual(buf.backing, BACKING_NONE)
            self.assertEqual(buf.a_value, "payload")

    def test_shared_bytes_behavior_preserved_across_p3_and_g2_gates(self) -> None:
        for p3, g2_render, g2_gate in self.GATE_COMBOS:
            with self.subTest(p3=p3, g2_render=g2_render, g2_gate=g2_gate):
                any_optin = bool(p3 or g2_render)
                buf = simulate_bytes(
                    SHARED, p3=p3, g2_render=g2_render, g2_gate=g2_gate,
                    any_optin=any_optin, guard=True,
                )
                self.assertEqual(buf.storage_final, SHARED)
                self.assertEqual(buf.storage_during_create, SHARED)
                self.assertEqual(buf.g_no_native_during_create, 0)
                self.assertFalse(buf.g2_mirror)
                self.assertNotEqual(buf.backing, BACKING_G2)
                self.assertNotEqual(buf.backing, BACKING_P3)
                if any_optin:
                    self.assertEqual(buf.backing, BACKING_SHARED)
                    self.assertEqual(buf.copy_target, CONTENTS_B_HOST)
                    self.assertEqual(buf.b_value, "payload")
                    self.assertEqual(buf.contents_kind, CONTENTS_B_HOST)
                else:
                    self.assertEqual(buf.backing, BACKING_NONE)
                    self.assertEqual(buf.copy_target, CONTENTS_A_MAP)
                    self.assertEqual(buf.a_value, "payload")
                    self.assertEqual(buf.contents_kind, CONTENTS_A_MAP)
                self.assertFalse(buf.did_modify)
                self.assertEqual(g2_private_admission(buf), "not_private")

    def test_shared_bytes_without_any_native_optin_stays_staged(self) -> None:
        buf = simulate_bytes(SHARED, p3=False, g2_render=False, g2_gate=True,
                             any_optin=False, guard=True)
        self.assertEqual(buf.backing, BACKING_NONE)
        self.assertEqual(buf.copy_target, CONTENTS_A_MAP)
        self.assertEqual(buf.a_value, "payload")

    def test_managed_bytes_behavior_preserved_across_p3_and_g2_gates(self) -> None:
        for p3, g2_render, g2_gate in self.GATE_COMBOS:
            with self.subTest(p3=p3, g2_render=g2_render, g2_gate=g2_gate):
                # Typical Managed: VRAM _b + CPU shadow.
                buf = simulate_bytes(
                    MANAGED, p3=p3, g2_render=g2_render, g2_gate=g2_gate,
                    managed_sysmem=False, guard=True,
                )
                self.assertEqual(buf.storage_final, MANAGED)
                self.assertEqual(buf.backing, BACKING_NONE)
                self.assertTrue(buf.shadow)
                self.assertFalse(buf.a_map)
                self.assertEqual(buf.contents_kind, CONTENTS_SHADOW)
                self.assertEqual(buf.copy_target, CONTENTS_SHADOW)
                self.assertEqual(buf.shadow_value, "payload")
                self.assertTrue(buf.did_modify)
                self.assertIsNone(buf.b_value)
                self.assertFalse(buf.g2_mirror)
                self.assertEqual(g2_private_admission(buf), "not_private")

                # Managed with NVMTL_MANAGED_SYSMEM: host-visible _b, no shadow.
                sysmem = simulate_bytes(
                    MANAGED, p3=p3, g2_render=g2_render, g2_gate=g2_gate,
                    managed_sysmem=True, guard=True,
                )
                self.assertEqual(sysmem.storage_final, MANAGED)
                self.assertEqual(sysmem.backing, BACKING_NONE)
                self.assertFalse(sysmem.shadow)
                self.assertTrue(sysmem.a_map)
                self.assertEqual(sysmem.copy_target, CONTENTS_A_MAP)
                self.assertEqual(sysmem.a_value, "payload")
                self.assertFalse(sysmem.did_modify)

    def test_length_path_backing_identity_and_initialization_matrix(self) -> None:
        # Private length, P3 off, G2 gate off -> staged VRAM, no native backing.
        b = simulate_length(PRIVATE, p3=False, g2_render=False, g2_gate=False)
        self.assertEqual(b.backing, BACKING_NONE)
        self.assertFalse(b.a_map)
        self.assertIsNone(b.a_value)
        self.assertIsNone(b.b_value)
        self.assertEqual(b.contents_kind, CONTENTS_NULL)
        self.assertEqual(g2_private_admission(b), "mirror_absent")

        # Private length, P3 off, G2 render + gate on -> the dedicated G2 mirror only.
        b = simulate_length(PRIVATE, p3=False, g2_render=True, g2_gate=True)
        self.assertEqual(b.backing, BACKING_G2)
        self.assertTrue(b.g2_mirror)
        self.assertEqual(b.mirror_state, "CLEAN")
        self.assertTrue(b.a_map)
        self.assertEqual(b.a_value, "zero")
        self.assertEqual(b.b_value, "zero")
        self.assertEqual(b.contents_kind, CONTENTS_NULL)
        self.assertEqual(g2_private_admission(b), "ok")

        # Private length, G2 render on but private gate off -> no mirror.
        b = simulate_length(PRIVATE, p3=False, g2_render=True, g2_gate=False)
        self.assertEqual(b.backing, BACKING_NONE)
        self.assertEqual(g2_private_admission(b), "mirror_absent")

        # Private length, P3 on (with or without G2 gate) -> P3 owns the backing; G2 refuses.
        for g2_render, g2_gate in ((False, False), (True, False), (True, True)):
            with self.subTest(g2_render=g2_render, g2_gate=g2_gate):
                b = simulate_length(PRIVATE, p3=True, g2_render=g2_render, g2_gate=g2_gate)
                self.assertEqual(b.backing, BACKING_P3)
                self.assertFalse(b.g2_mirror)
                self.assertIsNone(b.mirror_state)
                self.assertEqual(b.b_value, "zero")
                self.assertEqual(b.contents_kind, CONTENTS_B_HOST)
                self.assertEqual(g2_private_admission(b), "mirror_absent")

        # Shared length always stays the generic Shared VMID-B path, never G2/P3 private.
        for p3, g2_render, g2_gate in self.GATE_COMBOS:
            with self.subTest(storage=SHARED, p3=p3, g2_render=g2_render, g2_gate=g2_gate):
                any_optin = bool(p3 or g2_render)
                b = simulate_length(SHARED, p3=p3, g2_render=g2_render, g2_gate=g2_gate,
                                    any_optin=any_optin)
                self.assertEqual(b.backing, BACKING_SHARED if any_optin else BACKING_NONE)
                self.assertFalse(b.g2_mirror)
                self.assertEqual(g2_private_admission(b), "not_private")
                if any_optin:
                    self.assertEqual(b.a_value, "zero")
                    self.assertEqual(b.b_value, "zero")
                    self.assertEqual(b.contents_kind, CONTENTS_B_HOST)

        # Managed length stays staged/shadow and never gains G2/P3 backing.
        for p3, g2_render, g2_gate in self.GATE_COMBOS:
            with self.subTest(storage=MANAGED, p3=p3, g2_render=g2_render, g2_gate=g2_gate):
                b = simulate_length(MANAGED, p3=p3, g2_render=g2_render, g2_gate=g2_gate)
                self.assertEqual(b.backing, BACKING_NONE)
                self.assertTrue(b.shadow)
                self.assertEqual(b.shadow_value, "zero")
                self.assertEqual(b.contents_kind, CONTENTS_SHADOW)
                self.assertFalse(b.g2_mirror)
                self.assertEqual(g2_private_admission(b), "not_private")

    def test_g_no_native_suppresses_all_backings_for_length_path(self) -> None:
        for storage in (SHARED, MANAGED, PRIVATE):
            for p3 in (False, True):
                for g2_render in (False, True):
                    for g2_gate in (False, True):
                        with self.subTest(storage=storage, p3=p3, g2_render=g2_render,
                                          g2_gate=g2_gate):
                            b = simulate_length(storage, p3=p3, g2_render=g2_render,
                                                g2_gate=g2_gate, g_no_native=1)
                            self.assertEqual(b.backing, BACKING_NONE)
                            self.assertFalse(b.g2_mirror)

    def test_prefix_model_reproduces_p3_stray_shared_backing(self) -> None:
        # Before Item 283, P3 on skipped gNoNativeBuf=1 in the Private bytes path.
        bad = simulate_bytes(PRIVATE, p3=True, g2_render=False, g2_gate=False,
                             any_optin=True, guard=False, prefix_p3_rule=True)
        self.assertEqual(bad.storage_final, PRIVATE)
        self.assertEqual(bad.backing, BACKING_SHARED)
        self.assertEqual(bad.copy_target, CONTENTS_B_HOST)
        self.assertEqual(bad.b_value, "payload")
        self.assertEqual(bad.a_value, "uninit")
        self.assertEqual(bad.contents_kind, CONTENTS_B_HOST)
        self.assertFalse(bad.g2_mirror)
        self.assertEqual(g2_private_admission(bad), "mirror_absent")

        # Pre-fix with P3 off did suppress the backing, which is why the defect was P3-only.
        ok = simulate_bytes(PRIVATE, p3=False, g2_render=True, g2_gate=True,
                            any_optin=True, guard=False, prefix_p3_rule=True)
        self.assertEqual(ok.backing, BACKING_NONE)
        self.assertEqual(ok.copy_target, CONTENTS_A_MAP)

        # The fixed guard produces the same fail-closed result with P3 on.
        fixed = simulate_bytes(PRIVATE, p3=True, g2_render=False, g2_gate=False,
                               any_optin=True, guard=True)
        self.assertEqual(fixed.backing, BACKING_NONE)
        self.assertEqual(fixed.a_value, "payload")
        self.assertEqual(fixed.copy_target, CONTENTS_A_MAP)
        self.assertEqual(g2_private_admission(fixed), "mirror_absent")


if __name__ == "__main__":
    unittest.main(verbosity=2)
