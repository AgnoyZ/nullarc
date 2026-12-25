#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 282 offline contract and production-source regression for the NULL synthetic error CB guard.

Evidence (Item 278 / Item 280 audit): after a GPU fence stall disabled the NVMTL backend,
WindowServer's synthetic error-returning command buffer (nvk_cmdbuf.cb == NULL) reached
nvmtl_vk_cmd_set_blend_color() -> pvkCmdSetBlendConstants(NULL, rgba) and crashed inside
RADV radv_CmdSetBlendConstants.

What this suite pins without any GPU use:
  1. nvmtl_vk_cmd_begin() zeroes the caller's nvk_cmdbuf before the backend-down refusal,
     so a synthetic error CB always carries cb == NULL; the queue synthetic branch still
     records NVMTL_CB_FAULT_LOST and still returns the error CB (no nil regression).
  2. The render encoder refuses early on a synthetic error CB (no RADV setup, inert encoder,
     existing fault preserved) before nvmtl_vk_cmd_set_blend_color/default state or build pass.
  3. Every recording entry point in the render/compute/blit/pass API class carries the shared
     fail-closed guard nvmtl_cmd_cb_guard.h and returns its API failure value when cb is NULL.
  4. The real production setter/pass/barrier/copy/fill/dispatch functions are cut out of
     nvmtl_vk.c and executed against fake RADV entry points under ASan/UBSan: a NULL cb
     invokes no RADV setter, a healthy non-NULL cb still records normally, and the existing
     error propagation (first fault retained, completion ERROR) is unchanged.

Strictly offline: no GPU, no Metal/Vulkan device, no sudo, no system operations.
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
VK_C = "src/nmplugin/nvmtl_vk.c"
VK_H = "src/nmplugin/nvmtl_vk.h"
GUARD_H = "src/nmplugin/nvmtl_cmd_cb_guard.h"
OBJS_M = "src/nmplugin/" + "NVMTLObjects.m"
DOC = "docs/ITEM282-NULLCB-GUARD.md"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def function(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def definition(text: str, name: str) -> str:
    """Return the unique top-level function definition named `name` (skip prototypes)."""
    pat = re.compile(
        r"(?m)^(?:static\s+)?(?:inline\s+)?[A-Za-z_][A-Za-z0-9_ *]*?\b"
        + re.escape(name)
        + r"\s*\("
    )
    matches = []
    for m in pat.finditer(text):
        j = m.end() - 1
        depth = 1
        in_str = False
        esc = False
        while j + 1 < len(text) and depth:
            j += 1
            ch = text[j]
            if in_str:
                if esc:
                    esc = False
                elif ch == "\\":
                    esc = True
                elif ch == '"':
                    in_str = False
            else:
                if ch == '"':
                    in_str = True
                elif ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
        k = text.find("{", j + 1)
        if k < 0 or ";" in text[j + 1 : k]:
            continue
        brace = k
        depth = 1
        end = brace + 1
        while depth:
            depth += (text[end] == "{") - (text[end] == "}")
            end += 1
        matches.append(text[m.start() : end])
    if len(matches) != 1:
        raise AssertionError(f"{name}: expected 1 definition, found {len(matches)}")
    return matches[0]


def first_statement(body: str) -> str:
    brace = body.index("{")
    rest = body[brace + 1 :].lstrip()
    return rest.splitlines()[0].strip()


# (function name, expected guard return statement)
GUARDED_FIRST = [
    # render / pass / state
    ("nvmtl_vk_cmd_begin_pass", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_begin_render_ms", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_empty_pass", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_clear_image", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_attachment_view", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_attachment_view_fmt", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_attachment_view_n", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_retire_view", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_end_render", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_blend_color", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_stencil_ref", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_stencil", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_depth", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_depth_bias", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_line_width", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_viewport", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_scissor", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_cull", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_provoking_last", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_set_polygon_mode", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_set_depth_clip", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_set_topology", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_vertex_inputs", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_bind_pipeline", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_bind_set", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_draw", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_draw_indexed", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_draw_indirect", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_draw_indexed_indirect", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_draw_patches", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_buffer", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_buffer_offset", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_texture", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_sampler", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_texel_view", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_texture_view", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_storage_view", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_bind_as", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    # compute
    ("nvmtl_vk_cmd_dispatch", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_dispatch_threads", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_dispatch_indirect_tg", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_dispatch_indirect", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    # blit / transfers / barriers
    ("nvmtl_vk_cmd_barrier", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_barrier_c2c", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_fill_buffer", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_write_word", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_buffer", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_image", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_buffer_to_image_layer", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_buffer_to_image_level_layer", None),  # guard is second (after multisample refusal)
    ("nvmtl_vk_cmd_copy_image_to_buffer_layer", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_image_to_buffer_level_layer", None),  # guard is second
    ("nvmtl_vk_cmd_image_gen_mipmaps", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_image_sub3", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_image_sub", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    # occlusion query helpers
    ("nvmtl_vk_cmd_sum_occlusion", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_begin_occlusion", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_end_occlusion", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    ("nvmtl_vk_cmd_copy_occlusion", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_retire_occlusion", "if (!NVMTL_CMD_CB_READY(c)) return;"),
    # acceleration structures
    ("nvmtl_vk_cmd_build_accel", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
    ("nvmtl_vk_cmd_copy_accel", "if (!NVMTL_CMD_CB_READY(c)) return -1;"),
]

ALREADY_GUARDED = [
    ("nvmtl_vk_cmd_dispatch_sass", "!c || !c->cb"),
    ("nvmtl_vk_cmd_alloc_occlusion", "!c || !c->cb"),
    ("nvmtl_vk_cmd_ts_write", "!c || !c->cb"),
    ("nvmtl_vk_cmd_ts_resolve", "!c || !c->cb"),
]


class NullCbStaticContract(unittest.TestCase):
    def test_shared_guard_header_and_include(self) -> None:
        guard = read(GUARD_H)
        for token in (
            "static inline int nvmtl_cmd_cb_valid(const void *cb)",
            "return cb != NULL;",
            "static inline int nvmtl_cmd_cb_ready(const void *cmd, const void *cb)",
            "return cmd != NULL && nvmtl_cmd_cb_valid(cb);",
            "#define NVMTL_CMD_CB_READY(c) nvmtl_cmd_cb_ready((c), (c) ? (c)->cb : NULL)",
        ):
            self.assertIn(token, guard)
        self.assertIn('#include "nvmtl_cmd_cb_guard.h"', read(VK_H))

    def test_cmd_begin_zeroes_out_before_refusal(self) -> None:
        begin = definition(read(VK_C), "nvmtl_vk_cmd_begin")
        self.assertIn("if (!out) return -1;", begin)
        self.assertIn("memset(out, 0, sizeof *out);", begin)
        self.assertLess(begin.index("memset(out, 0, sizeof *out);"),
                        begin.index("if (nvmtl_vk_init())"))
        self.assertLess(begin.index("if (nvmtl_vk_init())"),
                        begin.index("nvmtl_opaque_AllocateCommandBuffers"))

    def test_every_recording_entry_point_has_the_shared_guard(self) -> None:
        vk = read(VK_C)
        for name, expected in GUARDED_FIRST:
            body = definition(vk, name)
            if expected is not None:
                self.assertEqual(first_statement(body), expected,
                                 f"{name}: recording entry point must fail closed first")
            else:
                # Multisample refusal contract remains the first statement; the NULL guard is next.
                lines = body[body.index("{") + 1 :].lstrip().splitlines()
                self.assertIn("nvmtl_vk_reject_multisample_copy", lines[0], name)
                self.assertEqual(lines[1].strip(), "if (!NVMTL_CMD_CB_READY(c)) return -1;", name)
        for name, token in ALREADY_GUARDED:
            body = definition(vk, name)
            self.assertIn(token, body, f"{name}: must reject NULL cb")
        prep = definition(vk, "nvmtl_vk_cmd_prepare_sampled_image")
        self.assertIn("if (!NVMTL_CMD_CB_READY(c) || !img || c->in_rp) return -1;", prep)

    def test_objc_render_encoder_early_refusal_and_queue_contract_preserved(self) -> None:
        objs = read(OBJS_M)
        method = function(objs, "- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {")
        refusal = method.index("if (!NVMTL_CMD_CB_READY(&_c)) {")
        self.assertLess(refusal, method.index("nvmtl_vk_cmd_set_blend_color(&_c, defaultBlend);"))
        self.assertLess(refusal, method.index("nvmtlBuildPass"))
        early = method[refusal : method.index("return e;", refusal) + len("return e;")]
        self.assertIn("e->_refused = YES;", early)
        self.assertIn("e->_cb = self;", early)
        self.assertIn("NVMTLRenderCommandEncoder *e = [NVMTLRenderCommandEncoder new];", early)
        self.assertIn("nvmtl_cb_note_encoder(self, NVMTL_MIXED_ENC_KIND_RENDER);", early)

        queue = function(objs, "- (id<MTLCommandBuffer>)commandBuffer {")
        synth = queue[queue.index("if (nvmtl_vk_use_synthetic_error_cb()) {"):]
        synth = synth[: synth.index("return cb;") + len("return cb;")]
        self.assertIn("nvmtl_vk_use_synthetic_error_cb()", synth)
        self.assertIn("nvmtlNoteFault:NVMTL_CB_FAULT_LOST", synth)
        self.assertIn("return cb;", synth)
        self.assertIn("nvmtl_vk_cmd_begin(&_q, &cb->_c)", queue)

        # The render encoder's default RADV setters are now also guarded at the RADV boundary,
        # so an encoder method invoked after an early synthetic refusal remains a no-op.
        for token in (
            "nvmtl_vk_cmd_set_blend_color(&_c, defaultBlend);",
            "nvmtl_vk_cmd_set_line_width(&_c, 1.0f);",
            "nvmtl_vk_cmd_set_depth_bias(&_c, 0.0f, 0.0f, 0.0f);",
        ):
            self.assertIn(token, objs)

    def test_doc_and_frozen_invariants(self) -> None:
        doc = read(DOC)
        self.assertIn("radv_CmdSetBlendConstants", doc)
        self.assertIn("NVMTL_CMD_CB_READY", doc)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        self.assertIn("static constexpr uint32_t kKextBuild = 36;", tables)
        self.assertNotIn("kKextBuild = 37", tables)
        home_markers = ("/" + "Users/", "/" + "home/")
        for rel in (VK_C, VK_H, OBJS_M, GUARD_H, DOC,
                    "tests/test_item282_nullcb_guard.c", "tests/test_item282_nullcb_guard.py"):
            txt = read(rel)
            for marker in home_markers:
                self.assertNotIn(marker, txt, f"personal path in {rel}")


class NullCbProductionExecution(unittest.TestCase):
    """Compile the real production recording functions from nvmtl_vk.c with fake RADV calls."""

    def test_production_recording_api_never_calls_radv_with_null_cb(self) -> None:
        vk = read(VK_C)
        names = [
            "nvmtl_vk_cmd_set_blend_color",
            "nvmtl_vk_cmd_set_stencil_ref",
            "nvmtl_vk_cmd_set_stencil",
            "nvmtl_vk_cmd_set_depth_bias",
            "nvmtl_vk_cmd_set_line_width",
            "nvmtl_vk_cmd_set_viewport",
            "nvmtl_vk_cmd_set_scissor",
            "nvmtl_vk_cmd_set_cull",
            "nvmtl_vk_cmd_set_provoking_last",
            "nvmtl_vk_cmd_set_polygon_mode",
            "nvmtl_vk_cmd_set_depth_clip",
            "nvmtl_vk_cmd_set_depth",
            "nvmtl_vk_cmd_begin_pass",
            "nvmtl_vk_cmd_end_render",
            "nvmtl_vk_cmd_barrier",
            "nvmtl_vk_cmd_barrier_c2c",
            "nvmtl_vk_cmd_fill_buffer",
            "nvmtl_vk_cmd_copy_buffer",
            "nvmtl_vk_cmd_dispatch_indirect",
        ]
        prod = "\n\n".join(definition(vk, n) for n in names)
        harness = r'''
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nvmtl_cmd_cb_guard.h"

typedef struct {
    void *cb;
    uint32_t st_ref[2], st_wmask[2];
    int depth_write, in_rp, nobind;
    unsigned diag_draw_count;
    void *pt_pool;
    unsigned pt_n;
    int pt_open;
    int encoding_error;
} nvk_cmdbuf;
typedef struct { int unused; } nvk_pass;
typedef struct { void *pipe; } nvk_pipeline;
typedef struct { void *buf; size_t size; } nvk_buffer;

typedef void *VkBuffer;
typedef void *VkPipeline;
typedef void *VkPipelineLayout;
typedef void *VkQueryPool;
typedef int VkStencilOp;
typedef int VkCompareOp;
typedef uint32_t VkStencilFaceFlags;
enum {
    VK_STRUCTURE_TYPE_MEMORY_BARRIER = 1,
    VK_STENCIL_FACE_FRONT_BIT = 1,
    VK_STENCIL_FACE_BACK_BIT = 2,
    VK_CULL_MODE_NONE = 0,
    VK_CULL_MODE_FRONT_BIT = 1,
    VK_CULL_MODE_BACK_BIT = 2,
    VK_FRONT_FACE_COUNTER_CLOCKWISE = 1,
    VK_FRONT_FACE_CLOCKWISE = 0,
    VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT = 0,
    VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT = 1,
    VK_POLYGON_MODE_FILL = 0,
    VK_POLYGON_MODE_LINE = 1,
    VK_TRUE = 1,
    VK_FALSE = 0,
    VK_PIPELINE_BIND_POINT_GRAPHICS = 0,
    VK_PIPELINE_BIND_POINT_COMPUTE = 1,
    VK_QUERY_CONTROL_PRECISE_BIT = 1,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 1,
    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT = 2,
    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT = 3,
    VK_ACCESS_MEMORY_WRITE_BIT = 4,
    VK_ACCESS_MEMORY_READ_BIT = 8,
    VK_ACCESS_SHADER_WRITE_BIT = 16,
    VK_ACCESS_SHADER_READ_BIT = 32,
    VK_ACCESS_UNIFORM_READ_BIT = 64
};
typedef struct { float x, y, width, height, minDepth, maxDepth; } VkViewport;
typedef struct { struct { int32_t x, y; } offset; struct { uint32_t width, height; } extent; } VkRect2D;
typedef struct { int sType; const void *pNext; int srcAccessMask, dstAccessMask; } VkMemoryBarrier;
typedef struct { uint64_t srcOffset, dstOffset, size; } VkBufferCopy;

static char g_vk_marker;
static int g_calls, g_null_calls;
static void *g_last_cb;
static int g_last_i0, g_last_i1;
static float g_last_f0, g_last_f1, g_last_f2;
static float g_last_rgba[4];
static int g_wide = 1, g_provoking = 1, g_dyn3 = 1, g_clip = 1, g_pt_left;
static int g_begin_impl_result, g_begin_impl_calls;

static void note_call(void *cb)
{
    g_calls++;
    if (!cb) g_null_calls++;
    g_last_cb = cb;
}
static void pvkCmdSetBlendConstants(void *cb, const float rgba[4])
{
    note_call(cb);
    memcpy(g_last_rgba, rgba, sizeof g_last_rgba);
}
static void pvkCmdSetStencilReference(void *cb, uint32_t face, uint32_t ref)
{
    note_call(cb); g_last_i0 = (int)face; g_last_i1 = (int)ref;
}
static void pvkCmdSetStencilTestEnable(void *cb, int enable) { note_call(cb); g_last_i0 = enable; }
static void pvkCmdSetStencilOp(void *cb, uint32_t face, VkStencilOp fail, VkStencilOp pass,
                               VkStencilOp depth_fail, VkCompareOp compare)
{
    note_call(cb);
    (void)face; (void)fail; (void)pass; (void)depth_fail; (void)compare;
}
static void pvkCmdSetStencilCompareMask(void *cb, uint32_t face, uint32_t mask)
{
    note_call(cb); g_last_i0 = (int)face; g_last_i1 = (int)mask;
}
static void pvkCmdSetStencilWriteMask(void *cb, uint32_t face, uint32_t mask)
{
    note_call(cb); g_last_i0 = (int)face; g_last_i1 = (int)mask;
}
static void pvkCmdSetDepthBiasEnable(void *cb, int enable) { note_call(cb); g_last_i0 = enable; }
static void pvkCmdSetDepthBias(void *cb, float constant, float slope, float clamp)
{
    note_call(cb); g_last_f0 = constant; g_last_f1 = slope; g_last_f2 = clamp;
}
static void pvkCmdSetLineWidth(void *cb, float width) { note_call(cb); g_last_f0 = width; }
static void pvkCmdSetViewport(void *cb, uint32_t first, uint32_t count, const VkViewport *vp)
{
    note_call(cb); g_last_i0 = (int)first; g_last_i1 = (int)count;
    if (vp) { g_last_f0 = vp->x; g_last_f1 = vp->y; g_last_f2 = vp->width; }
}
static void pvkCmdSetScissor(void *cb, uint32_t first, uint32_t count, const VkRect2D *r)
{
    note_call(cb); g_last_i0 = (int)first; g_last_i1 = (int)count;
    if (r) { g_last_f0 = (float)r->offset.x; g_last_f1 = (float)r->offset.y; }
}
static void pvkCmdSetCullMode(void *cb, int mode) { note_call(cb); g_last_i0 = mode; }
static void pvkCmdSetFrontFace(void *cb, int face) { note_call(cb); g_last_i1 = face; }
static void pvkCmdSetProvokingVertexModeEXT(void *cb, int mode) { note_call(cb); g_last_i0 = mode; }
static void (*pvkCmdSetPolygonModeEXT)(void *, int);
static void fake_set_polygon_mode(void *cb, int mode) { note_call(cb); g_last_i0 = mode; }
static void (*pvkCmdSetDepthClipEnableEXT)(void *, int);
static void fake_set_depth_clip(void *cb, int enable) { note_call(cb); g_last_i0 = enable; }
static void pvkCmdSetDepthTestEnable(void *cb, int enable) { note_call(cb); g_last_i0 = enable; }
static void pvkCmdSetDepthWriteEnable(void *cb, int enable) { note_call(cb); g_last_i1 = enable; }
static void pvkCmdSetDepthCompareOp(void *cb, VkCompareOp op) { note_call(cb); (void)op; }
static void pvkCmdEndRenderPass(void *cb) { note_call(cb); }
static void pvkCmdWriteTimestamp(void *cb, int stage, VkQueryPool pool, uint32_t idx)
{
    note_call(cb); (void)stage; (void)pool; (void)idx;
}
static void pvkCmdPipelineBarrier(void *cb, ...) { note_call(cb); }
static void pvkCmdFillBuffer(void *cb, VkBuffer buf, uint64_t offset, uint64_t size, uint32_t word)
{
    note_call(cb); (void)buf; (void)offset; (void)size; (void)word;
}
static void pvkCmdCopyBuffer(void *cb, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *bc)
{
    note_call(cb); (void)src; (void)dst; (void)count;
    if (bc) { g_last_f0 = (float)bc->srcOffset; g_last_f1 = (float)bc->dstOffset; }
}
static void pvkCmdBindPipeline(void *cb, int bind_point, VkPipeline pipe)
{
    note_call(cb); g_last_i0 = bind_point; (void)pipe;
}
static void pvkCmdDispatchIndirect(void *cb, VkBuffer buf, size_t off)
{
    note_call(cb); (void)buf; (void)off;
}
static void nvmtl_cb_diag_pipe(nvk_cmdbuf *c, const nvk_pipeline *p, uint32_t kind, uint32_t shaders)
{
    (void)c; (void)p; (void)kind; (void)shaders;
}
static int nvmtl_counter_flush(nvk_cmdbuf *c) { (void)c; return 0; }
static int nvmtl_vk_cmd_begin_pass_impl(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p)
{
    (void)c; (void)ps; (void)p;
    g_begin_impl_calls++;
    return g_begin_impl_result;
}
''' + prod + r'''

static int g_checks, g_failures;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_failures++; fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)
static void reset(void)
{
    g_calls = g_null_calls = 0; g_last_cb = NULL;
    g_last_i0 = g_last_i1 = 0; g_last_f0 = g_last_f1 = g_last_f2 = 0.0f;
    memset(g_last_rgba, 0, sizeof g_last_rgba);
}

int main(void)
{
    const float rgba[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    uint32_t st_enable[6] = { 1, 2, 3, 4, 0x11, 0x22 };
    uint32_t st_back[6] = { 1, 2, 3, 4, 0x33, 0x44 };
    nvk_cmdbuf syn;
    memset(&syn, 0, sizeof syn);
    nvk_cmdbuf ok;
    nvk_buffer src = { .buf = &g_vk_marker, .size = 64 };
    nvk_buffer dst = { .buf = &g_vk_marker, .size = 64 };
    nvk_pipeline pipe = { .pipe = &g_vk_marker };
    nvk_pass pass;
    memset(&pass, 0, sizeof pass);
    pvkCmdSetPolygonModeEXT = fake_set_polygon_mode;
    pvkCmdSetDepthClipEnableEXT = fake_set_depth_clip;

    /* The synthetic error CB (cb == NULL) must not invoke any RADV entry point. */
    reset(); nvmtl_vk_cmd_set_blend_color(&syn, rgba);
    CHECK(g_calls == 0 && g_null_calls == 0);
    reset(); nvmtl_vk_cmd_set_blend_color(NULL, rgba);
    CHECK(g_calls == 0 && g_null_calls == 0);
    reset(); nvmtl_vk_cmd_set_stencil_ref(&syn, 7, 9);
    CHECK(g_calls == 0 && syn.st_ref[0] == 0 && syn.st_ref[1] == 0);
    reset(); nvmtl_vk_cmd_set_stencil(&syn, 1, st_enable, st_back);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_set_depth_bias(&syn, 1.0f, 2.0f, 3.0f);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_set_line_width(&syn, 4.0f);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_set_viewport(&syn, 1, 2, 3, 4, 0, 1);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_set_scissor(&syn, 1, 2, 3, 4);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_set_cull(&syn, 1);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_set_provoking_last(&syn, 1);
    CHECK(g_calls == 0);
    reset(); CHECK(nvmtl_vk_cmd_set_polygon_mode(&syn, 1) == -1 && g_calls == 0);
    reset(); CHECK(nvmtl_vk_cmd_set_depth_clip(&syn, 1) == -1 && g_calls == 0);
    reset(); nvmtl_vk_cmd_set_depth(&syn, 1, 1, 1);
    CHECK(g_calls == 0 && syn.depth_write == 0);
    reset(); g_begin_impl_calls = 0; g_begin_impl_result = 0;
    CHECK(nvmtl_vk_cmd_begin_pass(&syn, &pass, &pipe) == -1);
    CHECK(g_begin_impl_calls == 0 && syn.encoding_error == 0);
    reset(); nvmtl_vk_cmd_end_render(&syn);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_barrier(&syn);
    CHECK(g_calls == 0);
    reset(); nvmtl_vk_cmd_barrier_c2c(&syn);
    CHECK(g_calls == 0);
    reset(); CHECK(nvmtl_vk_cmd_fill_buffer(&syn, &dst, 0, 16, 0xab) == -1 && g_calls == 0);
    reset(); CHECK(nvmtl_vk_cmd_copy_buffer(&syn, &src, 0, &dst, 0, 16) == -1 && g_calls == 0);
    reset(); nvmtl_vk_cmd_dispatch_indirect(&syn, &pipe, &src, 0);
    CHECK(g_calls == 0);

    /* Healthy command buffers keep recording, forwarding arguments to the same RADV entry points. */
    memset(&ok, 0, sizeof ok); ok.cb = &g_vk_marker;
    reset(); nvmtl_vk_cmd_set_blend_color(&ok, rgba);
    CHECK(g_calls == 1 && g_null_calls == 0 && g_last_cb == &g_vk_marker);
    CHECK(g_last_rgba[0] == 0.25f && g_last_rgba[1] == 0.5f && g_last_rgba[2] == 0.75f && g_last_rgba[3] == 1.0f);
    reset(); nvmtl_vk_cmd_set_stencil_ref(&ok, 7, 9);
    CHECK(g_calls == 2 && g_null_calls == 0 && g_last_cb == &g_vk_marker);
    CHECK(ok.st_ref[0] == 7 && ok.st_ref[1] == 9 && g_last_i1 == 9);
    reset(); nvmtl_vk_cmd_set_stencil(&ok, 1, st_enable, st_back);
    CHECK(g_calls == 7 && g_null_calls == 0 && ok.st_wmask[0] == 0x22 && ok.st_wmask[1] == 0x44);
    reset(); nvmtl_vk_cmd_set_depth_bias(&ok, 1.0f, 2.0f, 3.0f);
    CHECK(g_calls == 2 && g_last_f0 == 1.0f && g_last_f1 == 3.0f && g_last_f2 == 2.0f);
    reset(); nvmtl_vk_cmd_set_line_width(&ok, 4.0f);
    CHECK(g_calls == 1 && g_null_calls == 0 && g_last_f0 == 4.0f);
    reset(); nvmtl_vk_cmd_set_viewport(&ok, 1, 2, 3, 4, 0, 1);
    CHECK(g_calls == 1 && g_null_calls == 0);
    reset(); nvmtl_vk_cmd_set_scissor(&ok, 1, 2, 3, 4);
    CHECK(g_calls == 1 && g_null_calls == 0);
    reset(); nvmtl_vk_cmd_set_cull(&ok, 1);
    CHECK(g_calls == 2 && g_null_calls == 0);
    reset(); nvmtl_vk_cmd_set_provoking_last(&ok, 1);
    CHECK(g_calls == 1 && g_last_i0 == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT);
    reset(); CHECK(nvmtl_vk_cmd_set_polygon_mode(&ok, 1) == 0 && g_calls == 1 && g_null_calls == 0);
    reset(); CHECK(nvmtl_vk_cmd_set_depth_clip(&ok, 1) == 0 && g_calls == 1 && g_null_calls == 0);
    reset(); nvmtl_vk_cmd_set_depth(&ok, 1, 1, 3);
    CHECK(g_calls == 3 && g_null_calls == 0 && ok.depth_write == 1);
    reset(); g_begin_impl_calls = 0; g_begin_impl_result = 0;
    CHECK(nvmtl_vk_cmd_begin_pass(&ok, &pass, &pipe) == 0);
    CHECK(g_begin_impl_calls == 1 && ok.encoding_error == 0);
    reset(); g_begin_impl_calls = 0; g_begin_impl_result = -1;
    CHECK(nvmtl_vk_cmd_begin_pass(&ok, &pass, &pipe) == -1 && ok.encoding_error == 1);
    memset(&ok, 0, sizeof ok); ok.cb = &g_vk_marker; ok.in_rp = 1;
    reset(); nvmtl_vk_cmd_end_render(&ok);
    CHECK(g_calls == 1 && g_null_calls == 0 && ok.in_rp == 0 && g_last_cb == &g_vk_marker);
    reset(); nvmtl_vk_cmd_barrier(&ok);
    CHECK(g_calls == 1 && g_null_calls == 0 && g_last_cb == &g_vk_marker);
    reset(); nvmtl_vk_cmd_barrier_c2c(&ok);
    CHECK(g_calls == 1 && g_null_calls == 0 && g_last_cb == &g_vk_marker);
    reset(); CHECK(nvmtl_vk_cmd_fill_buffer(&ok, &dst, 0, 16, 0xab) == 0);
    CHECK(g_calls == 3 && g_null_calls == 0 && g_last_cb == &g_vk_marker);
    reset(); CHECK(nvmtl_vk_cmd_copy_buffer(&ok, &src, 0, &dst, 0, 16) == 0);
    CHECK(g_calls == 3 && g_null_calls == 0 && g_last_cb == &g_vk_marker);
    reset(); nvmtl_vk_cmd_dispatch_indirect(&ok, &pipe, &src, 0);
    CHECK(g_calls == 2 && g_null_calls == 0 && g_last_cb == &g_vk_marker);

    if (g_failures) {
        fprintf(stderr, "production nullcb harness: FAILED %d/%d\n", g_failures, g_checks);
        return 1;
    }
    printf("production nullcb harness: PASS (%d checks, null_radv_calls=0)\n", g_checks);
    return 0;
}
'''
        compiler = shlex.split(os.environ.get("CC", "clang"))
        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / "nullcb_production.c"
            exe = Path(tmp) / "nullcb_production"
            src_path.write_text(harness)
            build = subprocess.run(
                compiler + [
                    "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-fno-omit-frame-pointer", "-I" + str(ROOT / "src/nmplugin"),
                    str(src_path), "-lm", "-o", str(exe),
                ],
                capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            env = dict(os.environ, ASAN_OPTIONS=os.environ.get("ASAN_OPTIONS", "detect_leaks=0"))
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, env=env)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("null_radv_calls=0", run.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
