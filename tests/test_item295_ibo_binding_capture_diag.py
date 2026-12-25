#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 295 offline contract: additive bounded indexed-draw IBO binding rows in the capture-only
NVMTL_RENDER_G2_LOG binding diagnostic.

The next SceneKit 1x evidence gap after the Item 294 VS/PS binding rows is the indexed draw's IBO
binding (offset/size/storage) because SceneKit index buffers are Managed and Item 284/287 validate
bound IBO slices with the same 16-byte/canonical/bounds contract. This contract pins the read-only,
exact-`"1"` default-OFF, 64-line-bounded diagnostic extension and the frozen gate/invariant policy.
No GPU, hardware, live-state or deployment claim is made here.
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    failures: list[str] = []

    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    objs = read("src/nmplugin/NVMTLObjects.m")
    pm_h = read("src/nmplugin/nvmtl_g2_private_mirror.h")
    mm_h = read("src/nmplugin/nvmtl_g2_managed_mirror.h")
    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    test_c = read("tests/test_native_render_g2_runtime.c")
    doc = read("docs/item295-index-buffer-binding-capture.md")
    doc294 = read("docs/item294-binding-capture-diagnostics.md")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")

    # --- Captured IBO storage class (diagnostic metadata only; never validation/commit) ---
    for tok in (
        "uint8_t  ibo_storage_class;",
        "Item 295: captured Metal storage class of the draw's index buffer",
        "stage=ibo offset=<byte offset> size=<bound size> storage=shared|managed|private|none|unknown",
        "state=indexed|unknown (same exact log gate and global 64-line bound",
    ):
        if tok not in rt_h:
            failures.append(f"g2_runtime.h missing Item 295 token: {tok}")
    for tok in (
        "g2dd.ibo_storage_class = (b->_storage == MTLStorageModePrivate) ? NVMTL_G2_BUF_STORAGE_PRIVATE",
        "NVMTL_G2_BUF_STORAGE_MANAGED",
        "NVMTL_G2_BUF_STORAGE_SHARED",
        "NVMTL_G2_BUF_STORAGE_UNKNOWN",
        "Item 295: capture the real Metal storage class of the indexed draw's IBO",
        "g2dd.ibo_is_managed = (b->_storage == MTLStorageModeManaged &&",
    ):
        if tok not in objs:
            failures.append(f"NVMTLObjects.m missing Item 295 token: {tok}")

    # --- Bounded additive IBO rows in the existing read-only diagnostic block ---
    for tok in (
        "static const char *g2_rt_ibo_storage_class(const nvmtl_g2_runtime_draw_desc *d)",
        "static void g2_rt_binding_emit_ibo(g2_rt_binding_log_ctx *ctx, const nvmtl_g2_runtime_draw_desc *d)",
        "if (!ctx || !d || ctx->truncated || !d->indexed) return;",
        "if (d->ibo_buf_size == 0ull) {",
        "\"nvmtl-g2: bind stage=ibo offset=0 size=0 storage=none state=unknown\"",
        "\"nvmtl-g2: bind stage=ibo offset=%llu size=%llu storage=%s state=indexed\"",
        "(unsigned long long)d->ibo_offset, (unsigned long long)d->ibo_buf_size",
        "g2_rt_binding_emit_ibo(&ctx, &cap->draws[di]);",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c missing Item 295 token: {tok}")

    i0 = rt_c.find("/* ---- Item 294: capture-only bounded NVMTL_RENDER_G2_LOG")
    i1 = rt_c.find("/* ---- End Item 294 capture-only buffer-binding diagnostic", i0) if i0 >= 0 else -1
    if i0 < 0 or i1 < 0:
        failures.append("g2_runtime.c Item 294 diagnostic block markers missing")
    else:
        block = rt_c[i0:i1]
        j0 = block.find("static const char *g2_rt_ibo_storage_class")
        j1 = block.find("static void g2_rt_binding_emit_stage")
        if j0 < 0 or j1 < 0 or j1 <= j0:
            failures.append("Item 295 IBO helper slice not found inside the diagnostic block")
        else:
            ibo_helpers = block[j0:j1]
            for tok in ("va_b", "va_a", "native_buf", "private_mirror", "managed_mirror", "%p", "0x%",
                        "getenv(", "object_identity", "g2_rt_capture_latch", "g2_rt_compile"):
                if tok in ibo_helpers:
                    failures.append(f"Item 295 IBO helper contains forbidden token: {tok!r}")
            for tok in ("ibo_offset", "ibo_buf_size", "storage=none state=unknown",
                        "storage=%s state=indexed", "g2_rt_ibo_storage_class(d)"):
                if tok not in ibo_helpers:
                    failures.append(f"Item 295 IBO helper missing field token: {tok!r}")
        for tok in (
            "#define G2_RT_BINDING_LOG_MAX_LINES 64u",
            "if (ctx->n_seen >= G2_RT_BINDING_LOG_MAX_LINES) {",
            "nvmtl-g2: bind truncated max=%u",
            "int nvmtl_g2_runtime_capture_log_buffer_bindings(const nvmtl_g2_runtime_capture *cap)",
            "if (!cap || !nvmtl_g2_runtime_log_enabled()) return 0;",
            "stage=%s slot=%s metal_index=%s offset=%llu size=%llu storage=%s state=%s",
        ):
            if tok not in block:
                failures.append(f"Item 295 diagnostic block lost required bound/gate token: {tok!r}")

    # --- Item 284/287 IBO slice validation contract is unchanged (fail-closed) ---
    for tok in (
        "g2_rt_managed_slice_validate(",
        "g2_rt_private_slice_validate(",
        "if (dd->ibo_is_managed) {",
        "if (dd->ibo_is_private) {",
        "index managed buffer mirror refused: %s (offset=%llu size=%llu)",
        "index private buffer mirror refused: %s (offset=%llu size=%llu)",
        "NVMTL_G2_MMIRROR_ERR_VA_ALIGN16",
        "NVMTL_G2_PMIRROR_ERR_VA_ALIGN16",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c lost IBO validation token: {tok}")

    # --- C model coverage ---
    for tok in (
        "test_item295_index_buffer_binding_diag",
        "Item295: indexed IBO binding diagnostic emits nothing when NVMTL_RENDER_G2_LOG is unset",
        "Item295: indexed draw emits the existing five VS/PS rows plus one bounded IBO row",
        "Item295: IBO row reports captured offset/size and unconditional managed storage class",
        "Item295: explicit private and shared IBO storage classes are reported exactly",
        "Item295: unset/unknown IBO storage class is reported as unknown, never fabricated shared",
        "Item295: indexed draw without captured IBO facts fails closed as state=unknown storage=none",
        "Item295: IBO row never prints raw GPU VA, native pointer or object identity",
        "Item295: IBO binding diagnostic is read-only (no latch, native acquisition, compile or submit)",
        "Item295: IBO rows share the global 64-line bound with one truncation summary",
    ):
        if tok not in test_c:
            failures.append(f"runtime test missing Item 295 coverage token: {tok}")
    if "test_item295_index_buffer_binding_diag();" not in test_c:
        failures.append("runtime test main does not invoke test_item295_index_buffer_binding_diag")

    # --- Frozen gate/invariant policy ---
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    if not ("return (env && env[0] == '1' && env[1] == '\\0') ? 1 : 0;" in pm_h):
        failures.append("NVMTL_RENDER_G2_PRIVATE_BUF exact-'1' selection missing")
    if not ("return (env && env[0] == '1' && env[1] == '\\0') ? 1 : 0;" in mm_h):
        failures.append("NVMTL_RENDER_G2_MANAGED_BUF exact-'1' selection missing")
    for tok in (
        "gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'",
        "return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||",
    ):
        if tok not in loader_c:
            failures.append(f"GFX_TEX_EXT exact-1 default-OFF invariant missing: {tok}")
    for tok in (
        "opts.wave_size = 32u;",
        "resolve action requires 4x MSAA source",
        "wants_resolve ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
    ):
        if tok not in rt_c:
            failures.append(f"4x MSAA / Wave32 invariant missing: {tok}")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")
    for tok in ("NVMTL_COMPUTE_P3", "nvmtl_vk_native_p3_optin_process"):
        if tok in rt_c:
            failures.append(f"g2_runtime.c must not consult compute P3 gate: {tok}")

    # --- Wiring: Makefile target + offline CI suite + Item 294 cross-reference ---
    if "test-item295-ibo-binding-capture:" not in makefile:
        failures.append("Makefile missing test-item295-ibo-binding-capture target")
    if "tests/test_item295_ibo_binding_capture_diag.py" not in makefile:
        failures.append("Makefile target does not run tests/test_item295_ibo_binding_capture_diag.py")
    if "item295-ibo-binding-capture" not in ci:
        failures.append("tools/nullarc_offline_ci.py missing item295 suite entry")
    if "docs/item295-index-buffer-binding-capture.md" not in doc294:
        failures.append("docs/item294-binding-capture-diagnostics.md missing Item 295 cross-reference")

    # --- Doc contract ---
    for tok in (
        "Item 295", "292fd3d45684b97c288a78b789c51a2f2b492648", "offline",
        "stage=ibo", "offset", "size", "storage", "state=indexed", "state=unknown", "indirect",
        "64", "exact `\"1\"`", "default-OFF", "read-only", "IBO",
        "NVMTL_RENDER_G2_PRIVATE_BUF", "NVMTL_RENDER_G2_MANAGED_BUF",
        "NVMTL_AIR_COMPILER_GFX_TEX_EXT", "NVMTL_RENDER_G2_LOG", "NVMTL_COMPUTE_P3",
        "kKextBuild", "36", "16-byte", "va_align16", "sticky DESYNC",
        "missing evidence", "Implementation boundary", "No SceneKit hardware success claim",
        "owner-approved", "capture-only",
    ):
        if tok not in doc:
            failures.append(f"docs/item295-index-buffer-binding-capture.md missing {tok!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item295_ibo_binding_capture_diag: OK (bounded additive indexed-draw IBO row, same exact "
          "NVMTL_RENDER_G2_LOG=1 gate and 64-line bound, unknown/indirect fail-closed, read-only/no raw VA, "
          "frozen gates/invariants; strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
