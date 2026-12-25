#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 287 offline contract + executable model tests: Managed MTLBuffer VMID-B mirror for G2.

Strictly offline: no Metal device, no GPU, no sudo, no live state, no network. Pins:

  1. Frozen policy invariants (NVMTL_RENDER_G2_PRIVATE_BUF exact-"1" default-OFF,
     NVMTL_AIR_COMPILER_GFX_TEX_EXT exact-"1" default-OFF, kKextBuild=36, Wave32 interlock,
     P3 semantics unchanged, NULL command-buffer guards present).
  2. The new NVMTL_RENDER_G2_MANAGED_BUF gate is exact-"1" default-OFF, independent of the
     Private/P3 gates, and requires the existing G2 opt-in.
  3. Source wiring: creation seeds B once from the settled Managed shadow; capture marks the
     managed mirror without copying; didModifyRange marks the snapshot stale; commit acquisition
     waits for RADV/native references to drain before an exclusive shadow -> B snapshot; RADV
     boundary write/ambiguity latches sticky DESYNC; native writes are refused; Item 284
     alignment/canonical validation and Item 285 unused-slot filtering remain effective.
  4. Executable Python model of the ordered snapshot/ownership policy, including DESYNC paths,
     Managed/Private gate interaction, and SceneKit commonprofile fixtures (VS unused=0x4,
     PS unused=0x36, Managed sizes 262144/39200/13824/37632/8712, Shared 256, Private 262144).
  5. The PR #244 bind-time shadow -> VMID-B memcpy helper is NOT present.
"""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


DEV_M = "src/nmplugin/NVMTLDevice.m"
BUFS_H = "src/nmplugin/NVMTLObjects.h"
BUFS_M = "src/nmplugin/" + "NVMTLObjects.m"
VK_C = "src/nmplugin/nvmtl_vk.c"
DRV_H = "src/nmplugin/nvmtl_native_driver.h"
G2_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2_runtime.h"
MIRROR_H = "src/nmplugin/nvmtl_g2_managed_mirror.h"
PMIRROR_H = "src/nmplugin/nvmtl_g2_private_mirror.h"
LOADER_H = "src/nmplugin/nvmtl_air_nir_loader.h"
TABLES_H = "src/phxbringup/v2/PhxV2Tables.h"
DOC = "docs/item287-managed-g2-mirror.md"
MIRROR_C_TEST = "tests/test_g2_managed_mirror.c"

MMIRROR_ENV = "NVMTL_RENDER_G2_MANAGED_BUF"
MMIRROR_MAX_BYTES = 64 * 1024 * 1024
MMIRROR_ALIGN = 16
U64_MAX = (1 << 64) - 1


def env_selected(env):
    return env == "1"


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
    def __init__(self, status: str) -> None:
        super().__init__(status)
        self.status = status


class ManagedMirrorModel:
    """Model of nvmtl_g2_mmirror: ordered shadow -> B snapshot under exclusive ownership."""

    def __init__(self, shadow=True, b=True, b_va=0x10000000, length=256, cap=256,
                 gate_on=True, gate_seq=None):
        self.shadow_host = shadow
        self.b_host = b
        self.b_va = b_va
        self.length = length
        self.cap = cap
        self.radv_refs = 0
        self.native_read_refs = 0
        self.snapshot_count = 0
        self.fence_count = 0
        self.native_write_refusals = 0
        self.radv_boundaries = 0
        self.radv_write_ambiguities = 0
        self.state = "EMPTY"
        self.sticky = False
        self.last_error = "ok"
        self.owner_gone = False
        self.shadow = bytearray(b"\x00" * length)
        self.b = bytearray(b"\x00" * length)
        self.gate_seq = list(gate_seq or [])
        self.fence_rc = 0
        self.init(gate_on)

    def _latch(self, status: str) -> str:
        self.sticky = True
        self.state = "DESYNC"
        self.last_error = status
        return status

    def init(self, gate_on: bool) -> str:
        if not gate_on:
            return self._latch("gate_off")
        if not (self.shadow_host and self.b_host):
            return self._latch("missing_host_alias")
        if self.b_va == 0 or self.b_va % MMIRROR_ALIGN:
            return self._latch("va_align16")
        if not canonical_va(self.b_va):
            return self._latch("va_noncanonical")
        if self.length == 0 or self.length > MMIRROR_MAX_BYTES or self.cap < self.length:
            return self._latch("size_mismatch")
        if self.cap > U64_MAX - self.b_va or not range_ok(self.b_va, self.length) or \
                not range_ok(self.b_va, self.cap):
            return self._latch("bounds")
        self.b[:] = self.shadow  # creation seeds B once from the settled shadow
        self.state = "CLEAN"
        return "ok"

    def validate_binding(self, va_b: int, size: int, offset: int) -> str:
        if self.sticky or self.state == "DESYNC":
            return "desync"
        if self.owner_gone or not (self.shadow_host and self.b_host):
            return self._latch("missing_host_alias")
        if self.length == 0 or self.length > MMIRROR_MAX_BYTES or self.length > self.cap:
            return self._latch("size_mismatch")
        if self.b_va == 0 or self.b_va % MMIRROR_ALIGN or va_b == 0 or \
                va_b % MMIRROR_ALIGN or offset % MMIRROR_ALIGN:
            return self._latch("va_align16")
        if not canonical_va(self.b_va) or not canonical_va(va_b):
            return self._latch("va_noncanonical")
        if self.cap > U64_MAX - self.b_va or not range_ok(self.b_va, self.length) or \
                not range_ok(self.b_va, self.cap):
            return self._latch("bounds")
        if size == 0 or size != self.length:
            return self._latch("size_mismatch")
        if offset >= size or va_b != self.b_va + offset:
            return self._latch("bounds")
        span = size - offset
        if not range_ok(va_b, span) or span > self.cap or offset > self.cap - span:
            return self._latch("bounds")
        if self.state not in ("CLEAN", "SNAPSHOT"):
            return self._latch("dirty_state")
        return "ok"

    def mark_shadow_modified(self, new_bytes=None) -> str:
        if self.sticky or self.state == "DESYNC":
            return "desync"
        if new_bytes is not None:
            self.shadow[:] = new_bytes
        if self.state == "CLEAN":
            self.state = "SNAPSHOT"
        return "ok"

    def snapshot_required(self) -> bool:
        return not self.sticky and self.state == "SNAPSHOT"

    def prepare_native_read(self, va_b=None, size=None, offset=0) -> str:
        va_b = self.b_va if va_b is None else va_b
        size = self.length if size is None else size
        st = self.validate_binding(va_b, size, offset)
        if st != "ok":
            raise Refused(st)
        if self.radv_refs:
            return "busy"
        if self.state == "CLEAN":
            self.native_read_refs += 1
            return "ok"
        if self.state == "SNAPSHOT":
            if self.native_read_refs or self.radv_refs:
                return "busy"
            if self.owner_gone or not (self.shadow_host and self.b_host):
                raise Refused(self._latch("missing_host_alias"))
            self.gate_seq.append(("copy", "shadow->B"))
            self.b[:] = self.shadow
            self.gate_seq.append(("fence", "seq_cst"))
            if self.fence_rc != 0:
                raise Refused(self._latch("fence"))
            self.fence_count += 1
            self.snapshot_count += 1
            self.state = "CLEAN"
            self.native_read_refs += 1
            self.gate_seq.append(("acquire", "native_read_ref"))
            return "ok"
        raise Refused(self._latch("dirty_state"))

    def native_read_release(self) -> None:
        if self.native_read_refs:
            self.native_read_refs -= 1

    def radv_begin(self) -> str:
        if self.native_read_refs:
            return "busy"
        self.radv_refs += 1
        return "ok"

    def radv_end(self, ok: bool, wrote: bool) -> str:
        assert self.radv_refs > 0
        self.radv_boundaries += 1
        ret = "ok"
        if not ok or wrote:
            self.radv_write_ambiguities += 1
            ret = self._latch("radv_ambiguous") if not self.sticky else "desync"
        self.radv_refs -= 1
        return ret

    def radv_abort(self) -> None:
        if self.radv_refs:
            self.radv_refs -= 1

    def native_write(self) -> str:
        self.native_write_refusals += 1
        return self._latch("native_write")

    def owner_released(self) -> None:
        self.owner_gone = True
        self.shadow_host = None

    def refs_idle(self) -> bool:
        return self.radv_refs == 0 and self.native_read_refs == 0

    def is_clean(self) -> bool:
        return (not self.sticky and not self.owner_gone and self.state == "CLEAN"
                and bool(self.shadow_host) and bool(self.b_host)
                and 0 < self.length <= self.cap and canonical_va(self.b_va)
                and range_ok(self.b_va, self.length))


@dataclass
class Slot:
    stage: str
    slot: int
    storage: str
    size: int
    offset: int = 0
    live: bool = True


class G2FixtureModel:
    """SceneKit commonprofile fixture gate/ownership model (Item 275/284/285/287 interaction)."""

    def __init__(self, managed_gate=True, private_gate=True, p3=False):
        self.managed_gate = managed_gate
        self.private_gate = private_gate
        self.p3 = p3
        self.mirrors: dict[int, ManagedMirrorModel] = {}
        self.private_mirrors: dict[int, object] = {}

    def create(self, key: int, storage: str, size: int) -> None:
        if storage == "Managed":
            if self.managed_gate and 0 < size <= MMIRROR_MAX_BYTES:
                self.mirrors[key] = ManagedMirrorModel(length=size, cap=size)
        elif storage == "Private":
            if self.private_gate and not self.p3:
                self.private_mirrors[key] = object()

    def admit_slot(self, s: Slot) -> str:
        if not s.live:
            return "unused_declared_slot"
        if s.storage == "Managed":
            if not self.managed_gate:
                return "refused:missing_native_vmid_b"
            m = self.mirrors.get(s.slot)
            if m is None:
                return "refused:managed_mirror_absent"
            try:
                return "ok" if m.prepare_native_read(m.b_va + s.offset, s.size, s.offset) == "ok" \
                    else "refused:busy"
            except Refused as e:
                return f"refused:{e.status}"
        if s.storage == "Private":
            if not self.private_gate or self.p3:
                return "refused:private_mirror_absent"
            if s.offset % MMIRROR_ALIGN:
                return "refused:va_align16"
            return "ok" if s.slot in self.private_mirrors else "refused:private_mirror_absent"
        return "ok"


class Item287ContractTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        for t in tokens:
            self.assertIn(t, text, f"{label} must contain {t!r}")

    def function_body(self, text: str, signature: str) -> str:
        start = text.index(signature)
        brace = text.index("{", start)
        depth, end = 1, brace + 1
        while depth:
            depth += (text[end] == "{") - (text[end] == "}")
            end += 1
        return text[start:end]

    def test_frozen_policy_invariants(self) -> None:
        loader_h = read(LOADER_H)
        self.check_tokens(loader_h, (
            '#define NVMTL_AIR_NIR_ENV_GFX_TEX_EXT "NVMTL_AIR_COMPILER_GFX_TEX_EXT"',
        ), LOADER_H)
        tables = read(TABLES_H)
        self.assertIn("static constexpr uint32_t kKextBuild = 36;", tables)
        self.assertNotIn("kKextBuild = 37", tables)

        priv_h = read(PMIRROR_H)
        self.check_tokens(priv_h, (
            '#define NVMTL_G2_PMIRROR_ENV "NVMTL_RENDER_G2_PRIVATE_BUF"',
            "nvmtl_g2_pmirror_env_selected",
        ), PMIRROR_H)
        self.assertIn("env && env[0] == '1' && env[1] == '\\0'", priv_h)

        mg_h = read(MIRROR_H)
        self.check_tokens(mg_h, (
            f'#define NVMTL_G2_MMIRROR_ENV "{MMIRROR_ENV}"',
            "nvmtl_g2_mmirror_env_selected",
            "env && env[0] == '1' && env[1] == '\\0'",
            "radv_refs == 0 AND native_read_refs == 0",
            "NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS",
            "NVMTL_G2_MMIRROR_ERR_NATIVE_WRITE",
            "__atomic_thread_fence(__ATOMIC_SEQ_CST)",
        ), MIRROR_H)
        for token in ("NVMTL_COMPUTE_P3", "nvmtl_vk_native_p3_optin_process",
                      "nvmtl_g2_pmirror", "NVMTL_G2_PMIRROR_ENV"):
            self.assertNotIn(token, mg_h, f"managed policy must stay independent ({token})")

        # Existing NULL command-buffer guards remain intact.
        self.check_tokens(read("src/nmplugin/nvmtl_cmd_cb_guard.h"), (
            "NVMTL_CMD_CB_READY",
            "nvmtl_cmd_cb_ready",
        ), "nvmtl_cmd_cb_guard.h")
        self.assertIn("NVMTL_CMD_CB_READY", read(BUFS_M))

    def test_gate_is_default_off_and_independent(self) -> None:
        vk = read(VK_C)
        gate = self.function_body(vk, "int nvmtl_vk_native_render_g2_managed_buf_optin_process(void)")
        self.check_tokens(gate, (
            "nvmtl_g2_mmirror_env_selected(getenv(NVMTL_G2_MMIRROR_ENV))",
            "nvmtl_vk_native_render_g2_optin_process()",
            "g_native_render_g2_managed_buf_optin_process = active;",
        ), "managed gate")
        for tok in ("NVMTL_COMPUTE_P3", "p3_optin", "nvmtl_vk_native_p3_optin_process",
                    "NVMTL_RENDER_G2_PRIVATE_BUF", "NVMTL_G2_PMIRROR_ENV"):
            self.assertNotIn(tok, gate, f"managed gate must not consult {tok}")

        drv = read(DRV_H)
        self.check_tokens(drv, (
            "int nvmtl_vk_native_render_g2_managed_buf_optin_process(void);",
            "void *nvmtl_vk_native_buf_create_g2_managed(void *owner, void *shadow_host, size_t size);",
            "void *nvmtl_vk_native_buf_g2_managed_mirror(void *nb);",
            "int   nvmtl_vk_native_buf_is_g2_managed(void *nb);",
            "void  nvmtl_vk_native_buf_g2_managed_shadow_modified(void *nb);",
        ), DRV_H)

    def test_creation_and_no_bind_time_memcpy(self) -> None:
        dev = read(DEV_M)
        body = self.function_body(dev, "- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:")
        self.check_tokens(body, (
            "b->_storage == MTLStorageModeManaged && b->_shadow.map && b->_b.buf &&",
            "nvmtl_vk_native_render_g2_managed_buf_optin_process()",
            "nvmtl_buf_settle(b);",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_g2_managed(NULL, b->_shadow.map, len);",
            "native-backed (G2 managed shadow snapshot mirror)",
        ), "newBufferWithLength")
        # Existing Shared/P3/Private branches (and P3 semantics) remain intact.
        self.check_tokens(body, (
            "if (b->_storage == MTLStorageModeShared && b->_b.map && nvmtl_vk_native_any_optin_process())",
            "else if (g2_priv_optin && b->_b.map)",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_g2_private(NULL, b->_b.map, len);",
            "else if (p3_priv_optin && b->_b.map)",
            "b->_nativeBuf = nvmtl_vk_native_buf_create_private(NULL, b->_b.map, len);",
        ), "newBufferWithLength existing branches")

        objs = read(BUFS_M)
        # PR #244's bind-time shadow -> VMID-B memcpy must NOT be ported.
        self.assertNotIn("nvmtl_g2_sync_managed_native_buf", objs)
        self.assertNotIn("memcpy(nh, nb->_shadow.map, n);", objs)
        self.check_tokens(objs, (
            "if (_nativeBuf && nvmtl_vk_native_buf_is_g2_managed(_nativeBuf))",
            "nvmtl_vk_native_buf_g2_managed_shadow_modified(_nativeBuf);",
            "const int is_managed = (nb->_storage == MTLStorageModeManaged &&",
            "nvmtl_vk_native_render_g2_managed_buf_optin_process()) ? 1 : 0;",
            "void *mm = is_managed ? nvmtl_vk_native_buf_g2_managed_mirror(nb->_nativeBuf) : NULL;",
            "if (is_managed) nvmtl_g2_runtime_capture_mark_managed_mirror(cap, is_fragment, slot, mm);",
            "g2dd.ibo_is_managed = (b->_storage == MTLStorageModeManaged &&",
            "g2dd.ibo_managed_mirror = g2dd.ibo_is_managed",
        ), BUFS_M)
        # The Managed shadow remains what -contents returns and didModifyRange updates.
        self.check_tokens(objs, (
            "if (_shadow.map) return _shadow.map;",
            "if (n) {\n            nvmtl_managed_mark(self, r.location, r.location + n);",
            "if (_shadow.map) {\n        if (r.location >= _b.size) return;",
        ), BUFS_M)

    def test_driver_snapshot_ownership_and_desync_wiring(self) -> None:
        vk = read(VK_C)
        create = self.function_body(vk, "void *nvmtl_vk_native_buf_create_g2_managed(void *owner")
        self.check_tokens(create, (
            "if (!nvmtl_vk_native_render_g2_managed_buf_optin_process()) return NULL;",
            "nvmtl_g2_mmirror_eligible(1, 1, 1, (uint64_t)size)",
            "native_buf_create_impl(shadow_host, size, 0)",
            "nb->radv_map = NULL;",
            "nb->is_g2_managed = 1;",
            "nvmtl_g2_mmirror_init(",
        ), "create_g2_managed")
        self.check_tokens(vk, (
            "if (nb->is_g2_managed) {",
            "if (ok && nb->is_g2_managed) ok = nvmtl_g2_mmirror_is_clean(&nb->g2m);",
            "nvmtl_g2_mmirror_mark_shadow_modified(&nb->g2m)",
            "while (nb->g2m.radv_refs > 0u ||",
            "(nvmtl_g2_mmirror_snapshot_required(&nb->g2m) && nb->g2m.native_read_refs > 0u))",
            "nvmtl_g2_mmirror_prepare_native_read(",
            "nvmtl_g2_mmirror_radv_begin(&nb->g2m)",
            "nvmtl_g2_mmirror_radv_end(&nb->g2m, ok ? 1 : 0, radv_wrote ? 1 : 0)",
            "nvmtl_g2_mmirror_radv_abort(&nb->g2m)",
            "nvmtl_g2_mmirror_native_read_release(&nb->g2m)",
            "nvmtl_g2_mmirror_owner_released(&nb->g2m)",
            "nvmtl_g2_mmirror_native_write(&nb->g2m, 0ull, nb->size)",
            "nvmtl_vk_native_buf_is_g2_managed(native_buf)",
            "if (nb->g2m.sticky_desync) nb->desync = 1;",
        ), VK_C)
        # Native write refusal covers touch, CPU upload and native fill.
        self.assertEqual(vk.count("nvmtl_g2_mmirror_native_write(&nb->g2m, 0ull, nb->size)"), 2)
        self.assertIn("if (nvmtl_vk_native_buf_is_g2_managed(native_buf)) {", vk)
        self.assertIn("if (nvmtl_vk_native_buf_is_g2_private(native_buf)) {", vk)

    def test_g2_runtime_validation_and_item284_item285(self) -> None:
        g2_c = read(G2_C)
        g2_h = read(G2_H)
        self.check_tokens(g2_h, (
            "ibo_is_managed",
            "ibo_managed_mirror",
            "nvmtl_g2_runtime_capture_mark_managed_mirror",
        ), G2_H)
        self.check_tokens(g2_c, (
            "is_managed",
            "managed_mirror",
            "nvmtl_g2_runtime_capture_mark_managed_mirror",
            "g2_rt_managed_slice_validate(",
            "NVMTL_G2_MMIRROR_ERR_VA_ALIGN16",
            "NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL",
            "NVMTL_G2_MMIRROR_ERR_BOUNDS",
            "if (dd->ibo_is_managed) {",
            "managed slot=%u; G2 managed snapshot mirror absent",
            "managed buffer mirror refused: %s",
            "index managed buffer mirror refused: %s",
            # Item 284 private validation preserved.
            "g2_rt_private_slice_validate(",
            "NVMTL_G2_PMIRROR_ERR_VA_ALIGN16",
            # Item 285 unused-slot filtering preserved.
            "g2_rt_commit_native_buf_needed",
            "buffer_unused_mask",
            "g2_rt_draw_stage_live_mask",
        ), G2_C)
        for tok in ("NVMTL_COMPUTE_P3", "nvmtl_vk_native_p3_optin_process"):
            self.assertNotIn(tok, g2_c)

    def test_c_policy_suite(self) -> None:
        t = read(MIRROR_C_TEST)
        self.check_tokens(t, (
            "test_gate_and_eligibility",
            "test_init_rejects_are_sticky",
            "test_clean_read_and_shadow_change",
            "test_fence_failure_is_sticky",
            "test_radv_boundaries",
            "test_binding_validation",
            "test_native_write_and_owner_release",
            "NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS",
            "NVMTL_G2_MMIRROR_ERR_NATIVE_WRITE",
            "NVMTL_G2_MMIRROR_ERR_FENCE",
            "nvmtl_g2_mmirror_prepare_native_read",
        ), MIRROR_C_TEST)

    # ---- executable model tests ----------------------------------------------------------------
    def test_model_snapshot_ordering_and_desync(self) -> None:
        m = ManagedMirrorModel()
        self.assertEqual(m.state, "CLEAN")
        # Take a native read while CLEAN; then the shadow changes.
        self.assertEqual(m.prepare_native_read(), "ok")
        self.assertEqual(m.native_read_refs, 1)
        self.assertEqual(m.snapshot_count, 0)
        m.shadow[:] = b"\xAB" * 256
        self.assertEqual(m.mark_shadow_modified(), "ok")
        self.assertTrue(m.snapshot_required())
        # Prior native reference alive: no snapshot (transient busy, no latch).
        self.assertEqual(m.prepare_native_read(), "busy")
        self.assertEqual(m.snapshot_count, 0)
        self.assertEqual(m.mark_shadow_modified(b"\xCD" * 256), "ok")
        self.assertEqual(m.prepare_native_read(), "busy")
        self.assertEqual(m.snapshot_count, 0)
        self.assertEqual(m.sticky, False)
        m.native_read_release()
        self.assertEqual(m.prepare_native_read(), "ok")
        self.assertEqual(m.snapshot_count, 1)
        self.assertEqual(bytes(m.b), b"\xCD" * 256)
        self.assertEqual(m.gate_seq[-3:], [("copy", "shadow->B"), ("fence", "seq_cst"),
                                           ("acquire", "native_read_ref")])
        m.native_read_release()

        # RADV reference live: snapshot is busy and never races the boundary.
        self.assertEqual(m.mark_shadow_modified(b"\x11" * 256), "ok")
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.prepare_native_read(), "busy")
        self.assertEqual(m.snapshot_count, 1)
        # Read-only successful RADV end keeps SNAPSHOT; write end latches DESYNC.
        self.assertEqual(m.radv_end(True, False), "ok")
        self.assertEqual(m.state, "SNAPSHOT")
        self.assertEqual(m.radv_begin(), "ok")
        self.assertEqual(m.radv_end(True, True), "radv_ambiguous")
        self.assertTrue(m.sticky)
        with self.assertRaises(Refused) as cm:
            m.prepare_native_read()
        self.assertEqual(cm.exception.status, "desync")

        # Fence failure latches DESYNC and acquires no reference.
        f = ManagedMirrorModel()
        f.mark_shadow_modified(b"\x22" * 256)
        f.fence_rc = -1
        with self.assertRaises(Refused) as cm:
            f.prepare_native_read()
        self.assertEqual(cm.exception.status, "fence")
        self.assertEqual(f.native_read_refs, 0)
        self.assertEqual(f.snapshot_count, 0)
        self.assertTrue(f.sticky)

        # Native write refuses and latches DESYNC untouched.
        w = ManagedMirrorModel()
        w.shadow[:] = b"\x33" * 256
        before_shadow, before_b = bytes(w.shadow), bytes(w.b)
        self.assertEqual(w.native_write(), "native_write")
        self.assertEqual(bytes(w.shadow), before_shadow)
        self.assertEqual(bytes(w.b), before_b)
        self.assertTrue(w.sticky)

    def test_model_binding_validation_matches_item284(self) -> None:
        m = ManagedMirrorModel()
        self.assertEqual(m.validate_binding(m.b_va, m.length, 0), "ok")
        self.assertEqual(m.validate_binding(m.b_va + 16, m.length, 16), "ok")
        for args, status in (
            ((m.b_va + 4, m.length, 4), "va_align16"),
            ((0x0000800000000000, m.length, 0), "va_noncanonical"),
            ((m.b_va, m.length + 16, 0), "size_mismatch"),
            ((m.b_va + 16, m.length, 0), "bounds"),
        ):
            n = ManagedMirrorModel()
            self.assertEqual(n.validate_binding(*args), status)
            self.assertTrue(n.sticky)

    def test_model_managed_private_gate_interaction(self) -> None:
        # Managed gate on, Private gate off: Managed admitted, Private still refused.
        fx = G2FixtureModel(managed_gate=True, private_gate=False, p3=False)
        fx.create(0, "Managed", 262144)
        fx.create(0, "Private", 262144)
        self.assertEqual(fx.admit_slot(Slot("PS", 0, "Managed", 262144)), "ok")
        self.assertEqual(fx.admit_slot(Slot("PS", 0, "Private", 262144)),
                         "refused:private_mirror_absent")

        # Private gate on, Managed gate off: Private admitted, Managed refused (default-off).
        fx2 = G2FixtureModel(managed_gate=False, private_gate=True, p3=False)
        fx2.create(1, "Managed", 39200)
        fx2.create(0, "Private", 262144)
        self.assertEqual(fx2.admit_slot(Slot("VS", 1, "Managed", 39200)),
                         "refused:missing_native_vmid_b")
        self.assertEqual(fx2.admit_slot(Slot("PS", 0, "Private", 262144)), "ok")

        # P3 alone never admits Private and never creates a G2 managed mirror.
        fx3 = G2FixtureModel(managed_gate=False, private_gate=True, p3=True)
        fx3.create(0, "Private", 262144)
        self.assertEqual(fx3.admit_slot(Slot("PS", 0, "Private", 262144)),
                         "refused:private_mirror_absent")
        self.assertNotIn(0, fx3.mirrors)

        for env in ("1",):
            self.assertTrue(env_selected(env))
        for env in ("", "0", "true", "1 ", "10", "01", "yes"):
            self.assertFalse(env_selected(env))

    def test_model_scenekit_commonprofile_fixture(self) -> None:
        # Captured commonprofile_frag / VS metadata from docs/item275 §3:
        # PS buffer_unused_mask=0x36 -> live PS slots 0 and 3; VS unused=0x4 -> live VS slots 0 and 1.
        ps_unused = 0x36
        vs_unused = 0x4
        ps_live = [s for s in range(6) if not (ps_unused & (1 << s))]
        vs_live = [s for s in range(3) if not (vs_unused & (1 << s))]
        self.assertEqual(ps_live, [0, 3])
        self.assertEqual(vs_live, [0, 1])

        fx = G2FixtureModel(managed_gate=True, private_gate=True, p3=False)
        sizes = {"VBO": 262144, "IBO": 39200, "node": 13824, "lights": 37632,
                 "shadow": 8712, "shared": 256, "private": 262144}
        for i, k in enumerate(("VBO", "IBO", "node", "lights", "shadow")):
            fx.create(i, "Managed", sizes[k])
        for i in (5, 6):
            pass
        fx.create(5, "Shared", sizes["shared"])
        fx.create(6, "Private", sizes["private"])

        # Live VS/PS Managed slots are admitted through the managed snapshot mirror only.
        self.assertEqual(fx.admit_slot(Slot("VS", 0, "Managed", sizes["VBO"], 0, True)), "ok")
        self.assertEqual(fx.admit_slot(Slot("VS", 1, "Managed", sizes["IBO"], 0, True)), "ok")
        self.assertEqual(fx.admit_slot(Slot("PS", 3, "Managed", sizes["lights"], 0, True)), "ok")
        # A Managed binding whose declared size disagrees with its mirror refuses sticky DESYNC.
        fx_bad = G2FixtureModel(managed_gate=True, private_gate=True, p3=False)
        fx_bad.create(0, "Managed", 262144)
        self.assertEqual(fx_bad.admit_slot(Slot("PS", 0, "Managed", 1234, 0, True)),
                         "refused:size_mismatch")
        # Explicit unused declared slots never require a mirror and never trigger refresh.
        self.assertEqual(fx.admit_slot(Slot("PS", 1, "Managed", sizes["node"], 0, False)),
                         "unused_declared_slot")
        self.assertEqual(fx.admit_slot(Slot("PS", 2, "Managed", sizes["node"], 0, False)),
                         "unused_declared_slot")
        # Private slot still requires the Private mirror (separate gate/backing); Shared is unchanged.
        fx_priv = G2FixtureModel(managed_gate=True, private_gate=True, p3=False)
        fx_priv.create(0, "Private", sizes["private"])
        self.assertEqual(fx_priv.admit_slot(Slot("PS", 0, "Private", sizes["private"], 0, True)), "ok")
        self.assertEqual(fx_priv.admit_slot(Slot("PS", 0, "Private", sizes["private"], 4, True)),
                         "refused:va_align16")
        self.assertEqual(fx.admit_slot(Slot("PS", 4, "Shared", sizes["shared"], 0, True)), "ok")

        # Bind-time capture must not copy: markers exist, copy counts remain zero until commit.
        self.assertTrue(all(m.state == "CLEAN" for m in fx.mirrors.values()))
        for m in fx.mirrors.values():
            while m.native_read_refs:
                m.native_read_release()
        fx.mirrors[0].mark_shadow_modified(b"\x77" * sizes["VBO"])
        self.assertEqual(fx.mirrors[0].snapshot_count, 0)
        self.assertEqual(fx.admit_slot(Slot("VS", 0, "Managed", sizes["VBO"], 0, True)), "ok")
        self.assertEqual(fx.mirrors[0].snapshot_count, 1)
        self.assertEqual(bytes(fx.mirrors[0].b[:4]), b"\x77\x77\x77\x77")

    def test_design_doc_contract(self) -> None:
        doc = read(DOC)
        self.check_tokens(doc, (
            "Item 287",
            "NVMTL_RENDER_G2_MANAGED_BUF",
            "nvmtl_g2_managed_mirror.h",
            "CLEAN", "SNAPSHOT", "DESYNC",
            "bind-time", "snapshot", "radv_refs", "native_read_refs",
            "DESYNC", "Item 284", "Item 285",
            "NVMTL_RENDER_G2_PRIVATE_BUF", "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "kKextBuild", "Wave32", "0x10",
            "262144", "39200", "13824", "37632", "8712",
            "commonprofile", "offline",
        ), DOC)


if __name__ == "__main__":
    unittest.main()
