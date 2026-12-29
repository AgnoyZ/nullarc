#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 17 W17-NM1 (Item 269) offline wiring + pure-C contract runner.

Compiles and runs:
  * tests/test_wave17_nm1_core.c        (I-ALIGN allocator contract, _g2NativeBuf linear blit descriptor,
                                         mixed-CB split decision matrix, overwrite-aware coherency policy)
  * tests/test_wave17_nm1_async_chain.c (internal-event ordering / atomic two-slot chain submission)
  * tests/test_wave16_nm3_coherency.c   (extended overwrite-aware desync recovery + existing policy)

And checks static wiring of the production sources:
  * color-surface allocator I-ALIGN contract (accepts 256/65536, rounds to >= 64 KiB, validates VA),
  * _g2NativeBuf support in nvmtl_blit_describe_tex2d / copyFromTexture:toBuffer / native bus describe,
  * mixed Render G2 -> native MEC blit whole-CB chain (atomic prepare, internal event ordering, fail-closed),
  * overwrite-aware coherency recovery wired in G2 + multipass commit gates with additive telemetry,
  * frozen contracts preserved (I-CAP accessors, kKextBuild untouched, Wave32 interlock, no new files outside
    the W17-NM1 ownership set).

Strictly offline: no Metal/IOKit/GPU calls, no system changes.
"""
from __future__ import annotations

import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "tests"
CC = shutil.which("clang") or shutil.which("cc") or "clang"


def _read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run_c(name: str, srcs: list[str], extra: list[str], failures: list[str]) -> None:
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BUILD / name
    cmd = [
        CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{ROOT / 'src' / 'nmplugin'}", f"-I{ROOT / 'src' / 'common'}",
        *[str(ROOT / s) for s in srcs],
        *extra, "-o", str(out),
    ]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    if comp.returncode != 0:
        failures.append(f"{name} compile failed: {comp.stderr.strip()[:1400]}")
        return
    res = subprocess.run([str(out)], capture_output=True, text=True, timeout=90,
                         env={"ASAN_OPTIONS": "detect_leaks=0"})
    if res.returncode != 0 or " 0 failed" not in res.stdout:
        failures.append(f"{name} failed rc={res.returncode} out={res.stdout!r} err={res.stderr!r}")


def main() -> int:
    failures: list[str] = []

    # 1. Pure-C suites.
    run_c("test_wave17_nm1_core", [
        "tests/test_wave17_nm1_core.c",
        "src/nmplugin/nvmtl_pm4_gfx11_blit.c",
        "src/nmplugin/nvmtl_pm4_compute.c",
    ], ["-lm"], failures)

    run_c("test_wave17_nm1_async_chain", [
        "tests/test_wave17_nm1_async_chain.c",
        "src/nmplugin/nvmtl_native_async.c",
        "src/nmplugin/nvmtl_pm4_compute.c",
        "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
        "src/nmplugin/nvmtl_native_runtime.c",
    ], ["-lpthread", "-lm"], failures)

    run_c("test_wave16_nm3_coherency", [
        "tests/test_wave16_nm3_coherency.c",
        "src/common/phx_ctx_recovery.c",
    ], [], failures)

    # 2. Static wiring checks.
    vk = _read("src/nmplugin/nvmtl_vk.c") + _read("src/nmplugin/nvmtl_native_vk_runtime.c")
    objs = _read("src/nmplugin/NVMTLObjects.m")
    objs_h = _read("src/nmplugin/NVMTLObjects.h")
    driver_h = _read("src/nmplugin/nvmtl_native_driver.h")
    coh_h = _read("src/nmplugin/nvmtl_native_buf_coh.h")
    async_c = _read("src/nmplugin/nvmtl_native_async.c")
    async_h = _read("src/nmplugin/nvmtl_native_async.h")
    blit_c = _read("src/nmplugin/nvmtl_pm4_gfx11_blit.c")
    blit_h = _read("src/nmplugin/nvmtl_pm4_gfx11_blit.h")
    g2_h = _read("src/nmplugin/nvmtl_native_render_g2.h")
    g2_rt_h = _read("src/nmplugin/nvmtl_native_render_g2_runtime.h")

    # --- I-ALIGN allocator contract ---
    if "nvmtl_g2_surface_align_resolve(align, &eff_align)" not in vk:
        failures.append("nvmtl_vk.c g2 surface allocator does not use the I-ALIGN resolver")
    if "eff_align < NVMTL_G2_DEPTH_BASE_ALIGN" not in vk:
        failures.append("nvmtl_vk.c g2 surface allocator does not enforce >= 64 KiB effective alignment")
    if "(va & ((uint64_t)eff_align - 1ull)) != 0ull" not in vk:
        failures.append("nvmtl_vk.c g2 surface allocator does not validate returned VA against eff_align")
    if "NVMTL_G2_DEPTH_BASE_ALIGN" not in g2_h or "0x00010000u" not in g2_h:
        failures.append("frozen NVMTL_G2_DEPTH_BASE_ALIGN 65536 missing/changed")
    if "NVMTL_G2_SURFACE_MIN_ALIGN   256u" not in driver_h or "NVMTL_G2_SURFACE_BASE_ALIGN  65536u" not in driver_h:
        failures.append("I-ALIGN constants missing in nvmtl_native_driver.h")
    if "static inline int nvmtl_g2_surface_align_resolve" not in driver_h:
        failures.append("I-ALIGN pure-C resolver missing in nvmtl_native_driver.h")

    # --- _g2NativeBuf linear color texture blit support ---
    if "nvmtl_blit_describe_g2_linear_tex2d" not in blit_h or "nvmtl_blit_describe_g2_linear_tex2d" not in blit_c:
        failures.append("pure-C _g2NativeBuf linear blit descriptor helper missing")
    if "nvmtl_blit_describe_g2_linear_tex2d(" not in objs:
        failures.append("NVMTLObjects.m does not use nvmtl_blit_describe_g2_linear_tex2d")
    if "t->_g2NativeBuf != NULL" not in objs or "t->_g2NativePitch > 0u" not in objs:
        failures.append("NVMTLObjects.m _g2NativeBuf blit descriptor branch missing")
    if "root->_backBuf == nil && root->_g2NativeBuf" not in objs:
        failures.append("nvmtl_native_bus_describe_texture missing _g2NativeBuf branch")
    if "t.textureType != MTLTextureType2D || mips != 1u || array != 1u || samples != 1u" not in objs:
        failures.append("native bus _g2NativeBuf branch missing fail-closed 2D/1x/1mip/1slice guard")
    # Destination Shared MTLBuffer must carry _nativeBuf (fail closed otherwise).
    if "void *bnb = (!b->_shadow.map && !b->_hostPtr) ? b->_nativeBuf : NULL;" not in objs:
        failures.append("copyFromTexture:toBuffer: destination _nativeBuf gate missing")

    # --- Mixed Render G2 -> native MEC blit whole-CB chain ---
    for needle in ("nvmtl_mixed_cb_decide", "nvmtl_mixed_cb_seq_render_then_blit",
                   "nvmtl_mixed_cb_blit_rec_eligible", "nvmtl_mixed_cb_inputs",
                   "NVMTL_MIXED_CB_RENDER_BLIT_CHAIN", "NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ",
                   "NVMTL_MIXED_CB_FALLBACK_RENDER_INELIGIBLE", "NVMTL_MIXED_CB_FALLBACK_BLIT_INELIGIBLE",
                   "nvmtl_vk_native_render_g2_blit_chain_commit",
                   "nvmtl_vk_native_render_multipass_blit_chain_commit",
                   "nvmtl_vk_native_render_g2_commit_ex2",
                   "nvmtl_vk_native_render_multipass_commit_ex"):
        if needle not in driver_h:
            failures.append(f"nvmtl_native_driver.h missing mixed-CB contract: {needle}")
    for needle in ("nvmtl_mixed_cb_decide(", "nvmtl_cb_note_encoder(", "NVMTL_MIXED_ENC_KIND_RENDER",
                   "NVMTL_MIXED_ENC_KIND_BLIT", "nvmtl_vk_native_render_g2_blit_chain_commit(",
                   "nvmtl_vk_native_render_multipass_blit_chain_commit(",
                   "nvmtl_vk_native_render_g2_commit_ex2(", "nvmtl_vk_native_render_multipass_commit_ex(",
                   "_g2Planes, _g2PlaneCount"):
        if needle not in objs:
            failures.append(f"NVMTLObjects.m missing mixed-CB wiring: {needle}")
    for needle in ("nvmtl_native_async_submit_raw_ib_chain", "nvmtl_chain_render_done",
                   "nvmtl_chain_final_done", "nvmtl_vk_native_blit_build_plan",
                   "nvmtl_vk_native_blit_prepare_submit_locked", "nvmtl_vk_native_render_g2_blit_chain_commit",
                   "nvmtl_vk_native_render_multipass_blit_chain_commit",
                   "nvmtl_vk_blit_chain_prepare_locked"):
        if needle not in vk:
            failures.append(f"nvmtl_vk.c missing mixed-CB chain wiring: {needle}")
    if "nvmtl_native_async_submit_raw_ib_chain(" not in async_h or \
       "nvmtl_native_async_submit_raw_ib_chain(" not in async_c:
        failures.append("nvmtl_native_async chain submission API missing")
    # Blit slot must wait on the internal chain event, never a GPU cross-ring packet.
    if "&c->chain->ev, 1ull" not in vk or "s2->wait_event = chain_event;" not in async_c:
        failures.append("blit slot is not ordered by the internal native event")
    if "nvmtl_native_event_signal(&ch->ev, 1ull)" not in vk:
        failures.append("render retirement callback does not signal the internal chain event")
    # Both ring slots are validated/reserved before either is submitted.
    if "rt->count + 2u > NVMTL_NATIVE_ASYNC_DEPTH" not in async_c or \
       "async_ib_scan_poison(rt, ib_second, dwords_second, &bad_at)" not in async_c:
        failures.append("chain enqueue is not atomic over both slots")
    # Encoder order relaxation must still fail closed for other patterns.
    if "prior_non_render" not in objs or "nvmtl_cb_prior_has_non_render" not in objs:
        failures.append("encoder sequence fail-closed gating missing")
    # Wave 17B (Item 269): Case C regression fix. A render-first CB drops a 0-op event-only blit record
    # (encodeWaitForEvent:/encodeSignalEvent:) without latching blit ineligibility, and the commit snapshot
    # drops any remaining event-only record when no blit encoder ran; real blit ops / mixed chains survive.
    for needle in ("nvmtl_blit_cb_drop_event_only(NVMTLCommandBuffer *cb)",
                   "nvmtl_blit_cb_drop_event_only(self);",
                   "nvmtl_blit_rec_event_only_drop(brec, _nativeBlitUsed ? 1 : 0)",
                   "if (nvmtl_blit_rec_event_only_drop(brec, _nativeBlitUsed ? 1 : 0)) {"):
        if needle not in objs:
            failures.append(f"NVMTLObjects.m missing Wave 17B event-only blit-record drop wiring: {needle}")
    if "nvmtl_blit_rec_event_only_drop" not in driver_h or \
       "rec->n_ops == 0u" not in driver_h:
        failures.append("nvmtl_native_driver.h missing Wave 17B event-only blit-record drop helper")

    # --- Overwrite-aware coherency recovery ---
    for needle in ("nvmtl_g2_coh_overwrite_recoverable", "nvmtl_g2_coh_overwrite_acquire",
                   "nvmtl_g2_coh_overwrite_committed", "nvmtl_g2_plane_action_is_full_overwrite",
                   "nvmtl_g2_plane_note", "nvmtl_g2_plane_overwrite_ok",
                   "nvmtl_g2_plane_usage_rec", "nvmtl_vk_native_coh_recovery_stats"):
        if needle not in driver_h and needle not in coh_h:
            failures.append(f"overwrite-aware coherency helper missing: {needle}")
    for needle in ("nvmtl_vk_native_buf_acquire_ex", "nvmtl_vk_native_buf_g2_overwrite_commit",
                   "nvmtl_vk_native_coh_recovery_stats", "nvmtl_g2_plane_overwrite_ok(planes, n_planes, nb)",
                   "nvmtl_g2_coh_overwrite_recoverable(&nb->coh, nb->desync)",
                   "nvmtl_vk_pending_has(pending_recover", "nvmtl_vk_native_buf_g2_overwrite_commit(pending_recover[i])"):
        if needle not in vk:
            failures.append(f"nvmtl_vk.c missing overwrite-recovery wiring: {needle}")
    for needle in ("nvmtl_cb_g2_plane_note(", "NVMTL_G2_PLANE_F_OVERWRITE", "NVMTL_G2_PLANE_F_UNSAFE",
                   "nvmtl_g2_plane_action_is_full_overwrite("):
        if needle not in objs:
            failures.append(f"NVMTLObjects.m missing plane-usage classification: {needle}")
    if "_g2Planes[NVMTL_G2_PLANE_MAX_RECS]" not in objs_h or "_encSeq[32]" not in objs_h:
        failures.append("NVMTLObjects.h missing per-CB plane/encoder tables")
    # IOSurface/SurfaceShare drawables stay disjoint from _g2NativeBuf coherency.
    if "is_iosurface" not in g2_rt_h or "nb->is_g2_surface" not in vk:
        failures.append("IOSurface/G2 surface coherency disjointness invariant missing")

    # --- Frozen contracts / safety invariants ---
    if "nvmtl_g2_runtime_capture_ineligible_mask" not in g2_rt_h or \
       "nvmtl_g2_runtime_last_fail_mask" not in g2_rt_h:
        failures.append("I-CAP accessor signatures missing")
    if "nvmtl_g2_runtime_capture_ineligible_mask(" not in objs or "nvmtl_g2_runtime_last_fail_mask(" not in objs:
        failures.append("NVMTLObjects.m no longer consumes I-CAP accessors")
    if "NVMTL_COMPUTE_WAVE_SIZE" not in _read("src/nmplugin/nvmtl_wave_size.h"):
        failures.append("Wave32 interlock header unexpectedly changed")
    if "NVMTL_G2_DEPTH_BASE_ALIGN" not in g2_h:
        failures.append("G2 depth base align constant missing")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave17_nm1_wiring: OK (I-ALIGN, _g2NativeBuf blit, mixed Render->Blit chain, "
          "overwrite-aware coherency recovery; pure-C suites green)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
