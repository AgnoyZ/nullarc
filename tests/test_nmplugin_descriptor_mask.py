#!/usr/bin/env python3
"""Exercise production mask parsing, pipeline initialization and descriptor writing.

Vulkan allocation/update endpoints are CPU doubles; no GPU or driver is needed.
Pass optional SPIR-V fixture paths for additional parser compatibility checks.
"""
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/tests/descriptor_mask"
SOURCE = Path("src/nmplugin/nvmtl_vk.c")
PATCH = ROOT / "tools/build34_refresh_descriptor.patch"
# Re-pinned after the Metal RT descriptor binding changes (nvmtl_vk.c gained the
# acceleration-structure descriptor band); tools/build34_refresh_descriptor.patch
# was regenerated with context against this source instead of line-number-only hunks.
# Re-pinned for Stage 2D Phase 2A r2 (un-lowered Set-0 classification and the
# per-threadgroup native ISA cache); the descriptor refresh patch context is unchanged.
# Re-pinned for P0 zero-copy (persistent VMID B native-backed MTLBuffers and the
# RADV/native coherence boundaries); the descriptor refresh patch context is unchanged.
# Re-pinned for P1 indirect compute rebased onto Phase 5/5C main (MEC 3-payload
# PKT3_DISPATCH_INDIRECT record, runtime commit, and native compute stats); the
# descriptor refresh patch context is unchanged.
# Re-pinned for P2 native compute 2D linear textures + samplers (Set-0 mixed
# descriptor layout, T#/S# encoding, and staged texture read/writeback); the
# descriptor refresh patch context is unchanged.
# Re-pinned for P3B native blit wiring (independent NVMTL_BLIT_BACKEND=native
# opt-in gate, CP-DMA blit record/commit on shared IP_COMPUTE async ring, and
# blit telemetry counters); the descriptor refresh patch context is unchanged.
# Re-pinned for Item 130 VCN browser/system media VT takeover Steps 1-3 (NMXAccel
# first-choice open in nvmtl_phx_mark_open); the descriptor refresh patch context
# is unchanged.
# Re-pinned for Item 137 Phase 2 driver integration (compositor-aware recovery
# resilience in nvmtl_vk_submit_begin_at/finish avoiding permanent g_state=-1
# lockout in WindowServer); the descriptor refresh patch context is unchanged.
# Re-pinned for Item 143 P2B tex_sample_f32 Set-0 AC_UD_CS_STATE extraction
# and trailing compute-queue state SGPR wiring; the descriptor refresh patch
# context is unchanged.
# Re-pinned for Item 176 (main 1aa491d after PR #130-#134);
# tools/build34_refresh_descriptor.patch still applies cleanly with zero
# context drift.
# Re-pinned for Item 197 (Wave 7A / P10-1 Compute P3 live dispatch, Private
# buffer & 2D-Array UAV routing in nvmtl_vk.c); descriptor refresh patch
# applies cleanly with zero context drift.
# Re-pinned for Wave 7A / P10-3a (Item 198: IOSurface VMID-B selector-23 import
# bridge + live G1/G2 shadow-diff commit hooks in nvmtl_vk.c);
# tools/build34_refresh_descriptor.patch still applies cleanly with zero drift.
# Re-pinned for Wave 7A / P11-1 (Stage 3 Phase 15 opt-in FC specialization
# wiring in nvmtl_vk_compute_pipeline_attach_air_fc); tools/build34_refresh_descriptor.patch
# still applies cleanly with zero context drift.
# Re-pinned for Wave 7C / P10-3b (Item 206: multi-pass live commit bridge,
# native present opt-in gate, and G2 Set-0 descriptor table BO in nvmtl_vk.c);
# tools/build34_refresh_descriptor.patch still applies cleanly with zero drift.
# Re-pinned for Item 210 / P13-E (Issue #63/#57 hardening: res2 budget/eviction/
# timeout guard hooks and bounded fence wait policy in nvmtl_vk.c); the
# descriptor refresh patch still applies cleanly with zero context drift.
# Re-pinned for Item 219 / W8-C1b (p3_quant_matmul_gemv native Set-0 inline
# push-constant mask reconciliation in nvmtl_vk_native_compile_var + dispatch
# scalar packing); the descriptor refresh patch still applies cleanly with zero
# context drift.
# Re-pinned for Wave 8A / W8-N2 (Item 218: G2 IOSurface VMID-B lease retention
# across async commit flight in nvmtl_vk.c); the descriptor refresh patch still
# applies cleanly with zero context drift.
# Re-pinned for Wave 9A / W9-NATIVE (Item 227: structured shadow-diff[g2] log sink
# stderr mirror in nvmtl_vk.c); the descriptor refresh patch still applies cleanly
# with zero context drift.
# Re-pinned for Wave 10 / W10-NM1 (Item 231: G2 vertex-input/V# aux staging BO in
# the single-pass G2 commit bridge); the descriptor refresh patch still applies
# cleanly with zero context drift.
# Re-pinned for Wave 11 / W11-NM3 (Item 237: opt-in 64 KiB VMID-B surface backing
# allocator nvmtl_vk_native_buf_create_g2_surface and NVMTL_RENDER_G2_LOG fallback
# error logging in nvmtl_vk.c); the descriptor refresh patch still applies cleanly
# with zero context drift.
# Re-pinned for Wave 11 / W11-NM2 (Item 236: standalone NVMTL_NATIVE_BUS_TAKEOVER
# opt-in gate + nvmtl_vk_native_phxn_connection() export in nvmtl_vk.c); the
# descriptor refresh patch still applies cleanly with zero context drift.
# Re-pinned for Wave 12 / W12-NM2 (Item 240: G2 depth/stencil plane-clear host
# fill bridge nvmtl_render_io_fill_native + nvmtl_vk_native_buf_size in
# nvmtl_vk.c); the descriptor refresh patch still applies cleanly with zero
# context drift.
# Re-pinned for Wave 13 / W13-NM1 (Item 243: comment-only correction in
# nvmtl_render_io_fill_native documenting that GFX11 DB_RENDER_CONTROL clear
# enable bits are a clear-pass mode, not a plane clear); the descriptor refresh
# patch still applies cleanly with zero context drift.
# Re-pinned for Wave 14 / W14-NM2 (Item 250: G2 wait/signal event sync in
# nvmtl_vk_native_render_g2_commit_ex and host event propagation in
# nvmtl_vk_native_event_host_signal); the descriptor refresh patch still applies
# cleanly with zero context drift.
# Re-pinned for Wave 14C / Item 254 (G2 shadow-diff[g2] color0 shadow span API and
# shadow_bytes-validated override in nvmtl_vk_native_render_g2_shadow_diff_start);
# the descriptor refresh patch still applies cleanly with zero context drift.
# Re-pinned for Wave 15 / W15-NM1 (Item 262: multi-pass shadow-diff exact semantics —
# nvmtl_vk_native_render_multipass_shadow_diff_start fails a >=2-pass CB closed to RADV
# with NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED); the descriptor refresh patch still
# applies cleanly with zero context drift.
# Re-pinned for Item 265 (GFX11 hang recovery, honest DEVICE_LOST, first-fault telemetry
# and colour-image spill fix in nvmtl_vk.c); the descriptor refresh patch still applies
# cleanly with zero context drift.
# Re-pinned for Wave 16 integration (Item 266: W16-NM2 G2 surface backing/planner + W16-NM3
# color/sampled VMID-B coherency hooks in nvmtl_vk.c); the descriptor refresh patch still
# applies cleanly with zero context drift.
# Re-pinned for Wave 17 integration (Item 269: nvmtl_vk_native_buf_mark_cpu_upload BOTH_CLEAN
# marker for replaceRegion CPU uploads into linear _g2NativeBuf planes); the descriptor refresh
# patch still applies cleanly with zero context drift.
# Wave 17B (Item 269): re-pinned for the read-only native_buf_host callback wiring in nvmtl_vk.c;
# tools/build34_refresh_descriptor.patch still applies cleanly with zero context drift.
# Re-pinned for Wave 18C / W18C-NM3 (Item 273: clean native release, RADV read/write plane
# classification, full-plane CPU upload desync clear and bounded G2 diagnostics in nvmtl_vk.c);
# tools/build34_refresh_descriptor.patch still applies cleanly with zero context drift.
# Re-pinned for Wave 18C M2 follow-up (Item 277: the isolated shadow-diff G2 native submission no
# longer acquires/checks the user's original G2 planes for coherency in nvmtl_vk.c); the descriptor
# refresh patch context is unchanged.
# Re-pinned for Item 282 (NULL synthetic error CB guard on the recording API entry points in
# nvmtl_vk.c; the descriptor refresh patch context is unchanged).
# Re-pinned for Item 285 (filtered G2 commit native-buffer liveness view) and Item 287 (ordered
# Managed G2 VMID-B snapshot mirror wiring in nvmtl_vk.c); the descriptor refresh patch still
# applies cleanly with zero context drift.
# Re-pinned for Item 328 (dedicated strict standalone compile-time guards around the Vulkan/Turnip
# and NVK loader bodies in nvmtl_vk.c; macro-off default behavior is unchanged and the descriptor
# refresh patch still applies cleanly with zero context drift).
# Re-pinned for P1 standalone zero-Vulkan-header split (Native runtime moved to nvmtl_native_vk_runtime.c); tools/build34_refresh_descriptor.patch still applies cleanly with zero context drift.
# Re-pinned for XNU memory-pressure elasticity + integrated GPU res2/res3 default-off + parked/empty GTT pool trim helpers in nvmtl_vk.c; tools/build34_refresh_descriptor.patch still applies cleanly with zero context drift.
BASELINE_SHA256 = "c6fb99069520182bda4d47b6a333947ce1ad0efb9b174a17b139f4c2ab933b20"


def function(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def candidate_source():
    baseline = (ROOT / SOURCE).read_bytes()
    if hashlib.sha256(baseline).hexdigest() != BASELINE_SHA256:
        raise ValueError(f"Refresh candidate source drift: {SOURCE}")
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / SOURCE
        source.parent.mkdir(parents=True)
        source.write_bytes(baseline)
        subprocess.run(["git", "apply", str(PATCH)], cwd=directory, check=True)
        return source.read_text()


def main():
    text = candidate_source()
    pieces = [
        """/* Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#ifdef __APPLE__
#include <mach/mach.h>
#else
typedef unsigned int mach_port_t;
#endif
#include <vulkan/vulkan.h>
#include "nvmtl_vk.h"
#include "nvmtl_rt_desc.h"
#include "nvmtl_srgb_storage_compat.h"
static VkResult logged_allocation_error;
static void nvlog(const char *format, ...) {
    if (!strstr(format, "descriptor set allocation FAILED")) return;
    va_list args;
    va_start(args, format);
    logged_allocation_error = (VkResult)va_arg(args, int);
    va_end(args);
}
""",
        text[text.index("#define NVMTL_NBUF "):text.index("\n", text.index("#define NVMTL_MAX_SETS"))],
        function(text, "static int nvmtl_desc_mask_on(void)"),
        "static int nvmtl_spirv_bmask_x(const void *, size_t, uint64_t [4], int);",
        function(text, "static int nvmtl_spirv_bmask_x(const void *p, size_t n, uint64_t out[4], int skip_fetch)\n{"),
        function(text, "static int nvmtl_spirv_bmask(const void *p, size_t n, uint64_t out[4])\n{"),
        text[text.index("#define NVMTL_EMB_KEYMAX"):text.index("static VkDescriptorSetLayout g_setLayout;")],
        '#include "cpu_stubs.h"',
        function(text, "static VkDescriptorType binding_type(uint32_t i)"),
        function(text, "static VkResult nvmtl_desc_pool_open(void)"),
        function(text, "static int nvmtl_desc_pool_exhausted(VkResult result)"),
        text[text.index("#define NVMTL_DESC_BATCH_MAX"):text.index("int nvmtl_vk_bind_buffer(")],
    ]
    # Read the actual graphics/compute initialization expressions, rather than
    # duplicating their behavior in a test implementation.
    def line(prefix):
        matches = [s.strip() for s in text.splitlines() if s.strip().startswith(prefix)]
        assert len(matches) == 1, prefix
        return matches[0]
    pieces += [
        "static void graphics_masks(const void *vs, size_t vn, const void *fs, size_t fn, const void *td, nvk_pipeline *out) { "
        + line("if (!td) out->gmask_ok =") + line("if (!td) out->gmask2_ok =") + " }",
        "static void compute_masks(const void *cs, size_t n, nvk_pipeline *out) { "
        + line("out->bmask_ok =") + line("out->bmask2_ok =") + " }",
        '#include "cpu_cases.h"',
    ]
    BUILD.mkdir(parents=True, exist_ok=True)
    generated = BUILD / "production.c"
    generated.write_text("\n".join(pieces) + "\n")
    binary = BUILD / "test"
    vulkan_includes = []
    for candidate in [
        os.environ.get("RTPROBE_VULKAN_INCLUDE"),
        str(Path.home() / "gpu/Vulkan-Headers/include"),
        "/usr/local/include",
        "/opt/homebrew/include",
    ]:
        if candidate and (Path(candidate) / "vulkan/vulkan.h").is_file():
            vulkan_includes = ["-I" + candidate]
            break
    command = shlex.split(os.environ.get("CC", "clang")) + [
        "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
        "-I" + str(ROOT / "src/nmplugin"), "-I" + str(ROOT / "tests/descriptor_mask"),
    ] + vulkan_includes + shlex.split(os.environ.get("CPPFLAGS", "")) + [str(generated), "-pthread", "-o", str(binary)]
    subprocess.run(command, check=True)
    for mode in [None, "0", "1"]:
        env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
        if mode is not None:
            env["NVMTL_DESC_MASK"] = mode
        print("NVMTL_DESC_MASK=" + (mode or "unset"), flush=True)
        subprocess.run([str(binary)] + sys.argv[1:], env=env, check=True, timeout=60)
        print()


if __name__ == "__main__":
    main()
