#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 294 offline contract: capture-only bounded NVMTL_RENDER_G2_LOG VS/PS buffer-binding diagnostic.

Verifies the source-level contract for a read-only, exact-`"1"` default-OFF, bounded diagnostic over
already-captured G2 buffer-slot metadata. Reported fields are stage, shader slot, Metal index, byte offset,
bound size and storage class; raw GPU VAs, native pointers/object identity and unbounded data are never
emitted. Missing/malformed AIR buffer metadata fails closed as state=unknown without fabricating declared
slots, and the diagnostic never acquires native buffers or changes validation/commit behavior.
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

    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    loader_h = read("src/nmplugin/nvmtl_air_nir_loader.h")
    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    objs = read("src/nmplugin/NVMTLObjects.m")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    test_c = read("tests/test_native_render_g2_runtime.c")
    doc = read("docs/item294-binding-capture-diagnostics.md")

    # --- Loader strict argument-list presence helper (does not change Item 285 parser semantics) ---
    for tok in (
        "int nvmtl_air_nir_graphics_arg_list_present(const char *ll, uint32_t stage)",
        "const char *stage_key = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? \"!air.vertex\" : \"!air.fragment\";",
        "return air_gfx_args_list_present(ll, stage_key);",
    ):
        if tok not in loader_c:
            failures.append(f"loader.c missing Item 294 token: {tok}")
    if "int nvmtl_air_nir_graphics_arg_list_present(const char *ll, uint32_t stage);" not in loader_h:
        failures.append("loader.h missing strict argument-list presence declaration")

    # --- Captured diagnostic metadata (bounded, from captured AIR only) ---
    for tok in (
        "g2_rt_buf_diag_meta;",
        "uint32_t n_buffers;   /* dense shader slots 0..n_buffers-1, bounded by NVMTL_G2_MAX_BUFFER_SLOTS */",
        "uint32_t unused_mask; /* bit b: dense shader slot b is explicit !\"air.arg_unused\" */",
        "uint32_t metal_index[NVMTL_G2_MAX_BUFFER_SLOTS]; /* dense shader slot -> Metal [[buffer(N)]] */",
        "g2_rt_buf_diag_meta vs_buf_diag;",
        "g2_rt_buf_diag_meta ps_buf_diag;",
        "if (!diag_out || !nvmtl_air_nir_graphics_arg_list_present(air, stage)) return;",
        "diag_out->n_buffers = u.n_buffers;",
        "diag_out->unused_mask = u.buffer_unused_mask & bits;",
        "diag_out->metal_index[b] = u.buffer_binding[b];",
        "diag_out->valid = 1u;",
        "void nvmtl_g2_runtime_capture_mark_buffer_storage(nvmtl_g2_runtime_capture *cap,",
        "cap->fbufs[slot].storage_class = (uint8_t)storage_class;",
        "cap->vbufs[slot].storage_class = (uint8_t)storage_class;",
        "if (s->storage_class == NVMTL_G2_BUF_STORAGE_PRIVATE) return \"private\";",
        "if (s->storage_class == NVMTL_G2_BUF_STORAGE_MANAGED) return \"managed\";",
        "if (s->storage_class == NVMTL_G2_BUF_STORAGE_SHARED) return \"shared\";",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c missing Item 294 captured-meta token: {tok}")

    # --- Bounded diagnostic contract ---
    for tok in (
        "int nvmtl_g2_runtime_capture_log_buffer_bindings(const nvmtl_g2_runtime_capture *cap);",
        "NVMTL_RENDER_G2_LOG=1",
        "stage=vs|ps slot=<shader slot|none|unknown>",
        "never prints raw GPU VAs, native buffer pointers",
        "missing/malformed AIR buffer metadata fails",
        "never acquires native buffers, never compiles",
    ):
        if tok not in rt_h:
            failures.append(f"g2_runtime.h missing Item 294 API/doc token: {tok}")
    for tok in (
        "#define G2_RT_BINDING_LOG_MAX_LINES 64u",
        "#define G2_RT_BINDING_LOG_LINE_LEN  192u",
        "if (!cap || !nvmtl_g2_runtime_log_enabled()) return 0;",
        "if (ctx->n_seen >= G2_RT_BINDING_LOG_MAX_LINES) {",
        "ctx->truncated = 1;",
        "\"nvmtl-g2: bind stage=%s slot=%s metal_index=%s offset=%llu size=%llu storage=%s state=%s\"",
        "\"nvmtl-g2: bind truncated max=%u\", G2_RT_BINDING_LOG_MAX_LINES",
        "return (int)ctx.n_seen + (ctx.truncated ? 1 : 0);",
        "return \"shared\";",
        "return \"managed\";",
        "return \"private\";",
        "return \"unknown\";",
        "\"unbound\"",
        "\"none\"",
        "\"live\"",
        "\"unused\"",
        "\"missing\"",
        "\"undeclared\"",
        "\"unknown\"",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c missing Item 294 diagnostic token: {tok}")

    # The diagnostic must be gated by the existing exact-"1" log gate only (no new env gate defaults).
    i_block = rt_c.find("/* ---- Item 294: capture-only bounded NVMTL_RENDER_G2_LOG")
    i_block_end = rt_c.find("/* ---- End Item 294 capture-only buffer-binding diagnostic", i_block) if i_block >= 0 else -1
    if i_block < 0 or i_block_end < 0:
        failures.append("g2_runtime.c Item 294 diagnostic block markers missing")
    else:
        block = rt_c[i_block:i_block_end]
        forbidden = (
            "va_b", "va_a", "native_buf", "private_mirror", "managed_mirror", "surface_id",
            "%p", "0x%", "arg_name", "va=", "ptr=", "getenv(", "object_identity",
            "g2_rt_slot_native_backing_ok", "g2_rt_commit_native_buf_needed",
            "g2_rt_native_buf_needed_by_live_slots", "g2_rt_check_capture_usage",
            "g2_rt_capture_latch", "nvmtl_g2_runtime_capture_add_native_buf",
            "nvmtl_g2_runtime_encode_and_submit", "nvmtl_g1_runtime_compile",
            "g2_rt_compile", "nvmtl_g2_runtime_capture_native_buf_count",
            "nvmtl_g2_runtime_capture_native_buf_at", "nvmtl_g2_runtime_capture_log_buffer_bindings(",
        )
        # The public entrypoint name itself appears in its definition; check the helper prefix only.
        check_block = block[:block.rfind("int nvmtl_g2_runtime_capture_log_buffer_bindings(")]
        for tok in forbidden:
            if tok in check_block:
                failures.append(f"Item 294 diagnostic helper contains forbidden token: {tok!r}")
        for tok in (
            "is_private", "is_managed", "slots[s].offset", "slots[s].size",
            "stage=%s slot=%s metal_index=%s offset=%llu size=%llu storage=%s state=%s",
        ):
            if tok not in block:
                failures.append(f"Item 294 diagnostic must report captured field token: {tok!r}")
        if "g2_rt_binding_log_line" not in block or "g2_rt_emit_log_line" not in block:
            failures.append("Item 294 diagnostic must dedup and emit only through the existing log seam")

    # --- ObjC capture-end wiring (capture-only; exact log gate lives in the C entrypoint) ---
    for tok in (
        "nvmtl_g2_runtime_capture_end(_g2Cap);",
        "(void)nvmtl_g2_runtime_capture_log_buffer_bindings(_g2Cap);",
        "Item 294: capture-only bounded VS/PS buffer-binding diagnostic",
        "nvmtl_g2_runtime_capture_mark_buffer_storage(cap, is_fragment, slot, storage_class);",
        "NVMTL_G2_BUF_STORAGE_PRIVATE",
        "NVMTL_G2_BUF_STORAGE_MANAGED",
        "NVMTL_G2_BUF_STORAGE_SHARED",
    ):
        if tok not in objs:
            failures.append(f"NVMTLObjects.m missing Item 294 capture-end token: {tok}")
    i_end = objs.find("nvmtl_g2_runtime_capture_end(_g2Cap);")
    i_log = objs.find("(void)nvmtl_g2_runtime_capture_log_buffer_bindings(_g2Cap);", i_end)
    if i_end < 0 or i_log < 0:
        failures.append("ObjC diagnostic call must follow nvmtl_g2_runtime_capture_end(_g2Cap)")

    # --- C model coverage: live, unused, undeclared, missing, malformed, default-off, bounded, no VA leak ---
    for tok in (
        "test_item294_binding_capture_diag",
        "Item294: binding diagnostic emits nothing when NVMTL_RENDER_G2_LOG is unset (default OFF)",
        "Item294: binding diagnostic requires exact NVMTL_RENDER_G2_LOG=1 (non-1 value fails closed)",
        "Item294: live VS binding reports stage/shader_slot/metal_index/offset/size/storage/shared live",
        "Item294: unused declared VS slot (air.arg_unused) reports private storage and state=unused",
        "Item294: live PS binding reports managed storage class",
        "Item294: declared live PS slot without a bound buffer reports state=missing",
        "Item294: bound-but-undeclared PS slot reports slot=none/state=undeclared",
        "Item294: binding diagnostic never prints raw GPU VA, pointer or object identity",
        "Item294: captured VA/native pointer values never appear in the diagnostic",
        "Item294: binding diagnostic is read-only (no latch, native acquisition, compile or submit)",
        "Item294: missing AIR buffer metadata fails closed as state=unknown with captured binding facts",
        "Item294: missing metadata never fabricates live/unused/undeclared/missing claims",
        "Item294: missing argument metadata list fails closed as unknown with bounded unbound summary",
        "Item294: malformed AIR buffer metadata fails closed as state=unknown",
        "Item294: malformed metadata never reports live/unused/undeclared slots",
        "Item294: ambiguous arg_unused metadata fails closed as live, never unused",
        "Item294: binding diagnostic is bounded to 64 lines for all 32 VS+PS slots",
        "Item294: varying bindings beyond 64 unique lines emit one bounded truncation summary",
        "Item294: no-draw capture reports encoder-level bindings and fails closed on missing PS metadata",
        "Item294: captured storage class reports managed/private without mirror gate flags",
    ):
        if tok not in test_c:
            failures.append(f"runtime test missing Item 294 coverage token: {tok}")
    if "test_item294_binding_capture_diag();" not in test_c:
        failures.append("runtime test main does not invoke test_item294_binding_capture_diag")

    # --- Frozen invariants ---
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    for tok in (
        "int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)",
        "gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'",
        "return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||",
    ):
        if tok not in loader_c:
            failures.append(f"GFX_TEX_EXT exact-1 default-OFF invariant missing: {tok}")
    for tok in (
        "NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
        "resolve action requires 4x MSAA source",
        "opts.wave_size = 32u;",
    ):
        if tok not in rt_c:
            failures.append(f"4x MSAA / Wave32 invariant missing: {tok}")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")

    # --- Docs ---
    for tok in (
        "Item 294", "NVMTL_RENDER_G2_LOG", "exact `\"1\"`", "default-OFF",
        "stage", "slot", "metal_index", "offset", "size", "storage",
        "shared", "managed", "private", "unbound", "none", "unknown",
        "live", "unused", "undeclared", "missing",
        "raw GPU VA", "pointer", "object identity", "unbounded",
        "64", "capture-only", "read-only",
        "GFX_TEX_EXT", "kKextBuild", "36", "offline",
        "No SceneKit hardware success claim", "Item 275 §6",
    ):
        if tok not in doc:
            failures.append(f"docs/item294-binding-capture-diagnostics.md missing {tok!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item294_binding_capture_diag: OK (bounded capture-only VS/PS binding diagnostic contract, "
          "live/unused/undeclared/missing/malformed fail-closed, no raw VA/pointer, frozen gates; strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
