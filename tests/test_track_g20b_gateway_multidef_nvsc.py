#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Track G20-B: multi-definition gateway, vertex static-init/scalable retry and
the compositor NVSC v2 contract.

Synthetic bitcode fixtures only (no proprietary metallib bytes are stored or
read):

  * 2-definition vertex module (static ctor at definition index 0, named entry
    at definition index 1) with a function constant, decoded through the strict
    gateway, specialized, compiled through the real Stage 3 NIR/ACO frontend
    and serialized as a legacy-compatible NVSC graphics result.
  * 3-definition fragment module (ctor at 0, pure helper definition at 1, named
    entry at 2) with function-constant specialization, full multi-function
    canonical text and a valid NVSC graphics result.
  * Negative fixtures: missing entry name, ambiguous duplicate entry name,
    out-of-range entry index, unsupported ctor side effect, typed function
    constant mismatch.
  * Bounded helper call-graph guard (cycle, over-depth, duplicate names,
    helper re-entering entry) unit-tested directly against the gateway guard.
  * Compositor NVSC v2 round-trip: version-3 extension carrying multi-RT /
    texture / sampler binding metadata and blend/write-mask compatibility,
    legacy version-2 single-RT compatibility and malformed-header negatives.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
sys.path.insert(0, str(ROOT / "tests"))

from test_track_g12_quartzcore_ubershader import Bitcode, Metadata  # noqa: E402


# ---------------------------------------------------------------------------
# Synthetic AIR bitcode builders (hand-authored, host independent)
# ---------------------------------------------------------------------------

def vertex_static_init(mutation: str | None = None, selector_name: str = "selector") -> bytes:
    """2-definition vertex module: ctor at definition 0 (value 3), entry at
    definition 1 (value 4). The entry loads the ctor-written global, truncates
    to i1 and selects a constant float4 (red when non-zero, blue when zero)."""
    bc = Bitcode()
    names = ""

    def symbol(name: str):
        nonlocal names
        pair = (len(names), len(name))
        names += name
        return pair

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        bc.string(5, "air.fc_initializer")
        bc.string(5, "air.static_init")
        with bc.block(17):
            bc.record(1, 13)
            bc.record(2)               # 0: void
            bc.record(25, 0)           # 1: ptr
            bc.record(7, 32)           # 2: i32
            bc.record(7, 8)            # 3: i8
            bc.record(7, 1)            # 4: i1
            bc.record(3)               # 5: float
            bc.record(12, 4, 5)        # 6: <4 x float>
            bc.record(12, 2, 5)        # 7: <2 x float>
            bc.record(8, 3, 2)         # 8: i8 addrspace(2)*
            bc.record(18, 0, 2, 1, 1)  # 9: {i32, ptr, ptr}
            bc.record(11, 1, 9)        # 10: [1 x {i32, ptr, ptr}]
            bc.record(21, 0, 6)        # 11: <4 x float> ()
            bc.record(21, 0, 0)        # 12: void ()
        # Globals: values 0..2.
        bc.record(7, *symbol("source"), 3, 11, 6, 3, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0)
        bc.record(7, *symbol("bound"), 3, 10, 7, 3, 1, 0)
        bc.record(7, *symbol("llvm.global_ctors"), 10, 2, 16, 2, 0, 0)
        # Definitions: 0 = ctor (value 3), 1 = entry (value 4).
        bc.record(8, *symbol("initialize"), 12, 0, 0, 3, 0, 0, 2, *([0] * 10))
        bc.record(8, *symbol("fixed_vert_lpf_gen"), 11, *([0] * 16))
        with bc.block(11):
            bc.record(1, 3)
            bc.record(3)              # value 5: i8 undef (source)
            bc.record(4, 0)           # value 6: i8 0 (bound)
            bc.record(4, 2)           # value 7: i8 1
            bc.record(4, 4)           # value 8: i8 2
            bc.record(1, 2)
            bc.record(4, 2 * 65535)   # value 9: i32 65535
            bc.record(4, 0)           # value 10: i32 0
            bc.record(4, 2)           # value 11: i32 1
            bc.record(1, 4)
            bc.record(4, 3)           # value 12: i1 true
            bc.record(1, 1)
            bc.record(2)              # value 13: ptr null
            bc.record(1, 9)
            bc.record(7, 9, 3, 13)    # value 14: {i32 65535, ptr @initialize, ptr null}
            bc.record(1, 10)
            bc.record(7, 14)          # value 15: ctor array
            bc.record(1, 6)
            one = 0x3F800000
            bc.record(22, one, 0, 0, one)  # value 16: red
            bc.record(22, 0, one, 0, one)  # value 17: green
            bc.record(22, 0, 0, one, one)  # value 18: blue
        with bc.block(15):
            md = Metadata(bc)
            zero, one = md.value(2, 10), md.value(2, 11)
            type_key = md.string("air.arg_type_name")
            float4 = md.string("float4")
            name_key = md.string("air.arg_name")
            pos = md.node(md.string("air.position"), type_key, float4,
                          name_key, md.string("pos"))
            entry_val = 99 if mutation == "bad-entry-index" else 4
            entry_md = md.node(md.value(1, entry_val), md.node(pos), md.node())
            md.named("air.vertex", entry_md)
            md.named("air.function_constants", md.node(md.value(8, 0), md.string("uchar"),
                                                       md.string(selector_name), zero,
                                                       md.value(4, 12)))
        with bc.block(12):
            # Ctor body (definition 0); module value_count = 19.
            bc.record(1, 1)
            bc.record(20, 19, 3, 1, 0)
            bc.record(44, 20 - 1, 1, 1, 0)
            if mutation == "double-store":
                bc.record(44, 20, 2, 1, 0)  # second store to same global
            bc.record(10)
        with bc.block(12):
            # Entry body (definition 1); 0 params, base value_count = 19.
            bc.record(1, 4)
            bc.record(20, 19 - 1, 3, 1, 0)   # value 19: load i8 @bound
            bc.record(3, 1, 4, 0)            # value 20: trunc i8 -> i1
            bc.record(11, 1, 2, 1)           # cbr -> block1 / block2
            bc.record(11, 3)                 # block1 -> join
            bc.record(11, 3)                 # block2 -> join
            bc.record(16, 6, 2 * (21 - 16), 1, 2 * (21 - 18), 2)  # phi red/blue
            bc.record(10, 1)                 # ret phi (value 21)
    bc.strtab(names)
    return bytes(bc.data)


def fragment_multi(selector_value: int | None = None) -> bytes:
    """3-definition fragment module: ctor at definition 0 (value 3), pure
    helper definition at 1 (value 4), named entry at 2 (value 5)."""
    del selector_value  # selector is supplied at specialization time
    bc = Bitcode()
    names = ""

    def symbol(name: str):
        nonlocal names
        pair = (len(names), len(name))
        names += name
        return pair

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        bc.string(5, "air.fc_initializer")
        bc.string(5, "air.static_init")
        with bc.block(17):
            bc.record(1, 13)
            bc.record(2)               # 0: void
            bc.record(25, 0)           # 1: ptr
            bc.record(7, 32)           # 2: i32
            bc.record(7, 8)            # 3: i8
            bc.record(7, 1)            # 4: i1
            bc.record(3)               # 5: float
            bc.record(12, 4, 5)        # 6: float4
            bc.record(12, 2, 5)        # 7: float2
            bc.record(8, 3, 2)         # 8: i8 addrspace(2)*
            bc.record(18, 0, 2, 1, 1)  # 9: {i32, ptr, ptr}
            bc.record(11, 1, 9)        # 10: ctor array
            bc.record(21, 0, 6, 6, 7)  # 11: float4(float4, float2)
            bc.record(21, 0, 0)        # 12: void()
        bc.record(7, *symbol("source"), 3, 11, 7, 3, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0)
        bc.record(7, *symbol("bound"), 3, 10, 8, 3, 1, 0)
        bc.record(7, *symbol("llvm.global_ctors"), 10, 2, 17, 2, 0, 0)
        bc.record(8, *symbol("initialize"), 12, 0, 0, 3, 0, 0, 2, *([0] * 10))
        bc.record(8, *symbol("helper_leaf"), 11, 0, 0, 3, 0, 0, 0, *([0] * 10))
        bc.record(8, *symbol("fixed_frag_lpf_cpf"), 11, *([0] * 16))
        with bc.block(11):
            bc.record(1, 3)
            bc.record(3)              # value 6: i8 undef (source)
            bc.record(4, 0)           # value 7: i8 0 (bound)
            bc.record(4, 2)           # value 8: i8 1
            bc.record(4, 4)           # value 9: i8 2
            bc.record(1, 2)
            bc.record(4, 2 * 65535)   # value 10: i32 65535
            bc.record(4, 0)           # value 11: i32 0
            bc.record(4, 2)           # value 12: i32 1
            bc.record(1, 4)
            bc.record(4, 3)           # value 13: i1 true
            bc.record(1, 1)
            bc.record(2)              # value 14: ptr null
            bc.record(1, 9)
            bc.record(7, 10, 3, 14)   # value 15: {i32 65535, ptr @initialize, ptr null}
            bc.record(1, 10)
            bc.record(7, 15)          # value 16: ctor array
            bc.record(1, 6)
            one = 0x3F800000
            bc.record(22, one, 0, 0, one)  # value 17: red
            bc.record(22, 0, one, 0, one)  # value 18: green
            bc.record(22, 0, 0, one, one)  # value 19: blue
        with bc.block(15):
            md = Metadata(bc)
            zero, one = md.value(2, 11), md.value(2, 12)
            name_key = md.string("air.arg_name")
            type_key = md.string("air.arg_type_name")
            float4 = md.string("float4")
            center = md.string("air.center")
            position = md.node(zero, md.string("air.position"), center,
                               md.string("air.no_perspective"), type_key, float4,
                               name_key, md.string("position"), md.string("air.arg_unused"))
            uv = md.node(one, md.string("air.fragment_input"), md.string("user(uv)"),
                         center, md.string("air.perspective"), type_key, md.string("float2"),
                         name_key, md.string("uv"))
            rt = md.node(md.string("air.render_target"), zero, zero, type_key, float4)
            md.named("air.fragment", md.node(md.value(1, 5), md.node(rt), md.node(position, uv)))
            md.named("air.function_constants", md.node(md.value(8, 0), md.string("uchar"),
                                                       md.string("selector"), zero, md.value(4, 13)))
        with bc.block(12):
            # Ctor body (definition 0); module value_count = 20.
            bc.record(1, 1)
            bc.record(20, 20, 3, 1, 0)
            bc.record(44, 20, 1, 1, 0)
            bc.record(10)
        with bc.block(12):
            # Pure helper definition body (definition 1): returns argument 0.
            bc.record(1, 1)
            bc.record(10, 2)
        with bc.block(12):
            # Entry body (definition 2); base value_count = 22.
            bc.record(1, 4)
            bc.record(20, 21, 3, 1, 0)
            bc.record(3, 1, 4, 0)
            bc.record(11, 1, 2, 1)
            bc.record(11, 3)
            bc.record(11, 3)
            bc.record(16, 6, 14, 1, 10, 2)
            bc.record(10, 1)
    bc.strtab(names)
    return bytes(bc.data)


def duplicate_entry_vertex() -> bytes:
    """Minimal 2-definition vertex module with two definitions sharing the
    same name bytes at distinct STRTAB offsets (ambiguous entry)."""
    bc = Bitcode()
    names = ""

    def symbol(name: str):
        nonlocal names
        pair = (len(names), len(name))
        names += name
        return pair

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 6)
            bc.record(2)                 # 0: void
            bc.record(25, 0)             # 1: ptr
            bc.record(7, 32)             # 2: i32
            bc.record(3)                 # 3: float
            bc.record(12, 4, 3)          # 4: float4
            bc.record(21, 0, 4, 4)       # 5: float4(float4)
        bc.record(8, *symbol("dup_vertex"), 5, *([0] * 16))
        bc.record(8, *symbol("dup_vertex"), 5, *([0] * 16))
        with bc.block(11):
            bc.record(1, 2)
            bc.record(4, 0)
        with bc.block(15):
            md = Metadata(bc)
            zero = md.value(2, 2)
            type_key = md.string("air.arg_type_name")
            float4 = md.string("float4")
            name_key = md.string("air.arg_name")
            pos = md.node(md.string("air.position"), type_key, float4, name_key, md.string("pos"))
            arg = md.node(zero, md.string("air.position"), type_key, float4, name_key, md.string("p"))
            md.named("air.vertex", md.node(md.value(1, 0), md.node(pos), md.node(arg)))
        with bc.block(12):
            bc.record(1, 1)
            bc.record(10, 1)
        with bc.block(12):
            bc.record(1, 1)
            bc.record(10, 1)
    bc.strtab(names)
    return bytes(bc.data)


# ---------------------------------------------------------------------------
# C harness: gateway, strict compile, NVSC compositor contract
# ---------------------------------------------------------------------------

HARNESS = r'''
#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_nir_gfx_layout.h"
#include "nvmtl_air_nvsc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
static int failures;
#define CHECK(v) do { checks++; if (!(v)) { failures++; \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); } } while (0)
#define CHECK_EQ(a, b) do { long long av = (long long)(a), bv = (long long)(b); \
    checks++; if (av != bv) { failures++; \
    fprintf(stderr, "FAIL line %d: %s=%lld expected %lld\n", __LINE__, #a, av, bv); } } while (0)

static unsigned char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END)) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0 || fseek(f, 0, SEEK_SET)) { fclose(f); return NULL; }
    unsigned char *b = (unsigned char *)malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    fclose(f);
    *size = (size_t)n;
    return b;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4u) << 32);
}

static int valid_endpgm(const uint8_t *isa, size_t bytes)
{
    return isa && bytes >= 4u && (bytes & 3u) == 0u &&
           le32(isa + bytes - 4u) == 0xBFB00000u;
}

static int nvsc_len(const uint8_t *p, size_t total, size_t *out_prefix)
{
    const size_t entry = le32(p + NVMTL_AIR_NVSC_OFF_ENTRY_LEN);
    const uint64_t text = le64(p + NVMTL_AIR_NVSC_OFF_TEXT_LEN);
    const uint64_t isa = le64(p + NVMTL_AIR_NVSC_OFF_ISA_LEN);
    if (entry + text + isa + NVMTL_AIR_NVSC_HEADER_BYTES > total) return 0;
    if (out_prefix) *out_prefix = NVMTL_AIR_NVSC_HEADER_BYTES + entry + text + isa;
    return 1;
}

static void check_gateway_vertex(const uint8_t *air, size_t len,
                                 const char *text_cache)
{
    nvmtl_air_gateway_result_t r1, r2;
    nvmtl_air_gateway_diag_t d1, d2;
    int rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "fixed_vert_lpf_gen", text_cache, 0, &r1, &d1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK(r1.source == NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK(r1.stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK(strcmp(r1.entry_name, "fixed_vert_lpf_gen") == 0);
    CHECK(r1.text && r1.text_len > 0u);
    CHECK(nvmtl_air_nvsc_has_static_init(r1.text, r1.text_len));
    CHECK(strstr(r1.text, "define <4 x float> @fixed_vert_lpf_gen(") != NULL);
    CHECK(strstr(r1.text, "define internal void @initialize()") != NULL);
    CHECK(strstr(r1.text, "section \"air.static_init\"") != NULL);
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "fixed_vert_lpf_gen", text_cache, 0, &r2, &d2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK(r2.source == NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK(r2.text_len == r1.text_len && memcmp(r2.text, r1.text, r1.text_len) == 0);
    CHECK(memcmp(r2.text_sha256, r1.text_sha256, 32u) == 0);

    /* Source-identity auto mode (entry index 1 discovery). */
    nvmtl_air_gateway_result_t a1;
    nvmtl_air_gateway_diag_t ad1;
    rc = nullarc_air_gateway_bytes_to_text_auto(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "fixed_vert_lpf_gen", NULL, 0, &a1, &ad1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK(a1.stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK(strcmp(a1.entry_name, "fixed_vert_lpf_gen") == 0);
    CHECK(a1.text_len == r1.text_len && memcmp(a1.text, r1.text, r1.text_len) == 0);
    nullarc_air_gateway_free(&a1);

    /* Missing entry name fails closed with the mismatch guard reason. */
    nvmtl_air_gateway_result_t miss;
    nvmtl_air_gateway_diag_t md;
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "missing_entry_name", NULL, 0, &miss, &md);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(md.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
    CHECK(miss.text == NULL && miss.text_len == 0u);
    nullarc_air_gateway_free(&miss);

    /* Strict compile + function-constant specialization (selector = 1). */
    nullarc_air_nir_fc_spec_t spec = {.index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8,
                                     .byte_size = 1, .value = {1}};
    nvmtl_air_strict_compile_result_t res1, res2;
    memset(&res1, 0, sizeof res1);
    memset(&res2, 0, sizeof res2);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "fixed_vert_lpf_gen", text_cache, 0,
                                              &spec, 1, NULL, &res1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(res1.status, NVMTL_AIR_GATEWAY_OK);
    CHECK(res1.native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
    CHECK(strstr(res1.text.gw.text, "quartzcore_compositor") == NULL);
    CHECK(strstr(res1.text.gw.text, "ret <4 x float> <float 0x3F800000") != NULL);
    CHECK(res1.graphics.wave_size == 32u);
    CHECK(res1.graphics.stage == NULLARC_AIR_NIR_STAGE_VERTEX);
    CHECK_EQ(res1.graphics.num_outputs, 1u);
    CHECK_EQ(res1.graphics.n_buffers, 0u);
    CHECK(valid_endpgm(res1.graphics.isa, res1.graphics.isa_bytes));

    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "fixed_vert_lpf_gen", text_cache, 0,
                                              &spec, 1, NULL, &res2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(res2.text.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    uint8_t *p1 = NULL, *p2 = NULL;
    size_t l1 = 0u, l2 = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res1, &p1, &l1), 0);
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res2, &p2, &l2), 0);
    CHECK(l1 == l2 && memcmp(p1, p2, l1) == 0);
    CHECK(l1 == NVMTL_AIR_NVSC_HEADER_BYTES + strlen("fixed_vert_lpf_gen") +
                 res1.text.gw.text_len + res1.graphics.isa_bytes);
    CHECK_EQ(le32(p1 + NVMTL_AIR_NVSC_OFF_VERSION), NVMTL_AIR_NVSC_VERSION);
    CHECK_EQ(le32(p1 + NVMTL_AIR_NVSC_OFF_STAGE), NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK_EQ(le32(p1 + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID), 1u);
    nvmtl_air_nvsc_compositor_t comp;
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(p1, l1, &comp), 0);
    free(p1);
    free(p2);

    /* Typed function constant type mismatch fails closed. */
    nullarc_air_nir_fc_spec_t badspec = {.index = 0,
        .data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL, .byte_size = 1, .value = {1}};
    nvmtl_air_strict_compile_result_t badres;
    memset(&badres, 0, sizeof badres);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "fixed_vert_lpf_gen", NULL, 0,
                                              &badspec, 1, NULL, &badres);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    CHECK(badres.status != NVMTL_AIR_GATEWAY_OK);
    nvmtl_air_strict_compile_result_free(&badres);

    nvmtl_air_strict_compile_result_free(&res1);
    nvmtl_air_strict_compile_result_free(&res2);
    nullarc_air_gateway_free(&r1);
    nullarc_air_gateway_free(&r2);
}

static void check_gateway_fragment(const uint8_t *air, size_t len,
                                   const char *text_cache)
{
    nvmtl_air_gateway_result_t r1, r2;
    nvmtl_air_gateway_diag_t d1, d2;
    int rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                               "fixed_frag_lpf_cpf", text_cache, 0, &r1, &d1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK(r1.source == NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK(r1.stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK(r1.text && r1.text_len > 0u);
    CHECK(strstr(r1.text, "define internal void @initialize()") != NULL);
    CHECK(strstr(r1.text, "define internal <4 x float> @helper_leaf(") != NULL);
    CHECK(strstr(r1.text, "define <4 x float> @fixed_frag_lpf_cpf(") != NULL);
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                          "fixed_frag_lpf_cpf", text_cache, 0, &r2, &d2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK(r2.source == NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK(r2.text_len == r1.text_len && memcmp(r2.text, r1.text, r1.text_len) == 0);

    /* Missing entry name fails closed. */
    nvmtl_air_gateway_result_t miss;
    nvmtl_air_gateway_diag_t md;
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                           "fixed_frag_lpf_missing", NULL, 0, &miss, &md);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(md.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
    nullarc_air_gateway_free(&miss);

    nullarc_air_nir_fc_spec_t spec = {.index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8,
                                     .byte_size = 1, .value = {1}};
    nvmtl_air_strict_compile_result_t res1, res2;
    memset(&res1, 0, sizeof res1);
    memset(&res2, 0, sizeof res2);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              &spec, 1, NULL, &res1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK(nvmtl_air_nvsc_is_quartzcore_compositor(res1.text.gw.text, res1.text.gw.text_len));
    CHECK(strstr(res1.text.gw.text, "ret <4 x float> <float 0x3F800000") != NULL);
    CHECK(res1.graphics.wave_size == 32u);
    CHECK(res1.graphics.stage == NULLARC_AIR_NIR_STAGE_FRAGMENT);
    CHECK_EQ(res1.graphics.num_outputs, 1u);
    CHECK_EQ(res1.graphics.num_inputs, 1u);
    CHECK_EQ(res1.graphics.spi_shader_col_format, 4u);
    CHECK_EQ(res1.graphics.cb_shader_mask, 0xFu);
    CHECK(valid_endpgm(res1.graphics.isa, res1.graphics.isa_bytes));

    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              &spec, 1, NULL, &res2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(res2.text.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    uint8_t *p1 = NULL, *p2 = NULL;
    size_t l1 = 0u, l2 = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res1, &p1, &l1), 0);
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res2, &p2, &l2), 0);
    CHECK(l1 == l2 && memcmp(p1, p2, l1) == 0);
    /* Single-RT compositor stays on the legacy version-2 container. */
    CHECK_EQ(le32(p1 + NVMTL_AIR_NVSC_OFF_VERSION), NVMTL_AIR_NVSC_VERSION_LEGACY);
    CHECK(l1 == NVMTL_AIR_NVSC_HEADER_BYTES + strlen("fixed_frag_lpf_cpf") +
                 res1.text.gw.text_len + res1.graphics.isa_bytes);
    nvmtl_air_nvsc_compositor_t comp;
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(p1, l1, &comp), 0);
    free(p1);
    free(p2);
    nvmtl_air_strict_compile_result_free(&res1);
    nvmtl_air_strict_compile_result_free(&res2);
    nullarc_air_gateway_free(&r1);
    nullarc_air_gateway_free(&r2);
}

static void check_negative_fixtures(const uint8_t *dup, size_t dup_len,
                                    const uint8_t *bad, size_t bad_len,
                                    const uint8_t *dbl, size_t dbl_len)
{
    nvmtl_air_gateway_result_t r;
    nvmtl_air_gateway_diag_t d;
    /* Ambiguous duplicate entry name fails closed in keyed and auto modes. */
    int rc = nullarc_air_gateway_bytes_to_text(dup, dup_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "dup_vertex", NULL, 0, &r, &d);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(d.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_AMBIGUOUS);
    CHECK(r.text == NULL);
    rc = nullarc_air_gateway_bytes_to_text_auto(dup, dup_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "dup_vertex", NULL, 0, &r, &d);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(d.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_AMBIGUOUS);
    CHECK(r.text == NULL);
    nullarc_air_gateway_free(&r);

    /* Out-of-range entry metadata function index fails closed. */
    rc = nullarc_air_gateway_bytes_to_text(bad, bad_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "fixed_vert_lpf_gen", NULL, 0, &r, &d);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK && rc < 0);
    CHECK(r.text == NULL);
    CHECK(d.decode_status != 0 || d.guard_reason != NVMTL_AIR_GATEWAY_GUARD_OK);
    nullarc_air_gateway_free(&r);
    rc = nullarc_air_gateway_bytes_to_text_auto(bad, bad_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "fixed_vert_lpf_gen", NULL, 0, &r, &d);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK && rc < 0);
    nullarc_air_gateway_free(&r);

    /* Unsupported ctor side effect (duplicate store) fails closed. */
    rc = nullarc_air_gateway_bytes_to_text(dbl, dbl_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "fixed_vert_lpf_gen", NULL, 0, &r, &d);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK && rc < 0);
    CHECK(r.text == NULL);
    CHECK(d.decode_status != 0 || d.guard_reason != NVMTL_AIR_GATEWAY_GUARD_OK);
    nullarc_air_gateway_free(&r);
    nvmtl_air_strict_compile_result_t res;
    memset(&res, 0, sizeof res);
    rc = nvmtl_air_strict_compile_expected(bad, bad_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "fixed_vert_lpf_gen", NULL, 0, &res);
    CHECK(rc < 0);
    CHECK(res.status < 0);
    nvmtl_air_strict_compile_result_free(&res);
    memset(&res, 0, sizeof res);
    rc = nvmtl_air_strict_compile_expected(dbl, dbl_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "fixed_vert_lpf_gen", NULL, 0, &res);
    CHECK(rc < 0);
    CHECK(res.status < 0);
    nvmtl_air_strict_compile_result_free(&res);
}

/* ---- Compositor NVSC v2 contract round-trip ---- */

static const char *k_multi_text =
    "; nullarc.strict.fragment quartzcore_compositor\n"
    "define <4 x float> @fixed_frag_lpf_cpf(<4 x float> %0, <2 x float> %1) {\n"
    "entry:\n  ret <4 x float> %0\n}\n"
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @fixed_frag_lpf_cpf, !1, !2}\n"
    "!1 = !{!3, !4}\n"
    "!2 = !{!5, !6, !7}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!4 = !{!\"air.render_target\", i32 1, i32 1, !\"air.arg_type_name\", !\"float4\"}\n"
    "!5 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\","
    " !\"air.arg_type_name\", !\"texture2d<float, sample>\", !\"air.arg_name\", !\"tex0\"}\n"
    "!6 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 1, i32 1, !\"air.sample\","
    " !\"air.arg_type_name\", !\"texture2d<float, sample>\", !\"air.arg_name\", !\"tex1\"}\n"
    "!7 = !{i32 2, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1,"
    " !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"samp0\"}\n";

static const char *k_single_text =
    "; nullarc.strict.fragment quartzcore_compositor\n"
    "define <4 x float> @fixed_frag_lpf_cpf() {\n"
    "entry:\n  ret <4 x float> zeroinitializer\n}\n"
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @fixed_frag_lpf_cpf, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n";

static void make_compositor_result(nvmtl_air_strict_compile_result_t *res,
                                   int multi, uint32_t write_mask)
{
    memset(res, 0, sizeof *res);
    const char *text = multi ? k_multi_text : k_single_text;
    res->status = NVMTL_AIR_GATEWAY_OK;
    res->native_kind = NVMTL_AIR_STRICT_NATIVE_GRAPHICS;
    res->text.stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    strcpy(res->text.entry_name, "fixed_frag_lpf_cpf");
    res->text.gw.text = (char *)malloc(strlen(text) + 1u);
    if (res->text.gw.text) strcpy(res->text.gw.text, text);
    res->text.gw.text_len = strlen(text);
    res->text.gw.stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    nullarc_air_nir_graphics_result_t *g = &res->graphics;
    uint8_t *isa = (uint8_t *)malloc(8u);
    if (isa) {
        isa[0] = 0x00; isa[1] = 0x00; isa[2] = 0x80; isa[3] = 0xBF;
        isa[4] = 0x00; isa[5] = 0x00; isa[6] = 0xB0; isa[7] = 0xBF;
    }
    g->stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    g->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    g->isa = isa;
    g->isa_bytes = 8u;
    g->instructions = 2u;
    g->wave_size = 32u;
    g->exec_size = 64u;
    g->rsrc2 = 0u;
    g->scratch_bytes_per_wave = 0u;
    g->num_inputs = 0u;
    g->num_outputs = multi ? 2u : 1u;
    g->spi_shader_col_format = multi ? 0x44u : 0x4u;
    g->cb_shader_mask = write_mask;
    g->spi_ps_input_ena = 0x1u;
    g->spi_ps_input_addr = 0x1u;
    g->spi_ps_in_control = 0x00008000u;
    g->spi_baryc_cntl = 0x00020000u;
    g->db_shader_control = 0x00000010u;
    g->spi_ps_input_cntl_count = 0u;
    g->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    g->arg_buffer_bytes = 0u;
    g->n_buffers = 0u;
    g->n_scalars = 0u;
    g->n_arg_slots = 0u;
    g->has_discard = 0u;
    g->has_textures = multi ? 1u : 0u;
    g->n_textures = multi ? 2u : 0u;
    g->n_samplers = multi ? 1u : 0u;
    g->desc_table_sgpr_offset = multi ? 0u : NULLARC_AIR_NIR_GFX_SGPR_NONE;
    g->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    g->user_sgprs = multi ? 2u : 0u;
}

static void check_nvsc_compositor(void)
{
    nvmtl_air_strict_compile_result_t res;
    nvmtl_air_nvsc_compositor_t meta;
    nvmtl_air_nir_gfx_layout_compositor_info cinfo;
    char err[256];
    err[0] = 0;

    /* Multi-RT + textures/samplers -> version-3 extension round-trip. */
    make_compositor_result(&res, 1, 0xFFu);
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&res.graphics, &cinfo, err, sizeof err), 0);
    CHECK_EQ(cinfo.flags, NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT | NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED);
    CHECK_EQ(cinfo.color_attachment_count, 2u);
    CHECK_EQ(cinfo.color_attachment_formats, 0x44u);
    CHECK_EQ(cinfo.color_attachment_write_mask, 0xFFu);
    CHECK_EQ(cinfo.texture_count, 2u);
    CHECK_EQ(cinfo.sampler_count, 1u);
    CHECK_EQ(cinfo.write_mask_compat_flags, NVMTL_AIR_NVSC_COMP_MASK_FLAG_ALL_FULL);
    uint8_t *blob = NULL;
    size_t len = 0u, prefix = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res, &blob, &len), 0);
    CHECK(blob != NULL);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_VERSION), NVMTL_AIR_NVSC_VERSION_COMPOSITOR);
    CHECK(nvsc_len(blob, len, &prefix));
    CHECK_EQ(len, prefix + NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES);
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(blob, len, &meta), 1);
    CHECK_EQ(meta.flags, NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT | NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED);
    CHECK_EQ(meta.color_attachment_count, 2u);
    CHECK_EQ(meta.color_attachment_formats, 0x44u);
    CHECK_EQ(meta.color_attachment_write_mask, 0xFFu);
    CHECK_EQ(meta.texture_count, 2u);
    CHECK_EQ(meta.texture_binding_mask, 0x3u);
    CHECK_EQ(meta.sampler_count, 1u);
    CHECK_EQ(meta.sampler_binding_mask, 0x1u);
    CHECK_EQ(meta.blend_compat_flags, NVMTL_AIR_NVSC_COMP_BLEND_FLAG_NO_BLEND_REQUIRED |
                                      NVMTL_AIR_NVSC_COMP_BLEND_FLAG_ALPHA_BLEND_OK);
    CHECK_EQ(meta.write_mask_compat_flags, NVMTL_AIR_NVSC_COMP_MASK_FLAG_ALL_FULL);
    CHECK_EQ(len, NVMTL_AIR_NVSC_HEADER_BYTES + strlen("fixed_frag_lpf_cpf") +
                  res.text.gw.text_len + res.graphics.isa_bytes +
                  NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES);

    /* Malformed version-3 container / extension negatives. */
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(blob, len - 1u, &meta), 0);
    uint8_t *extra = (uint8_t *)malloc(len + 1u);
    if (extra) {
        memcpy(extra, blob, len);
        extra[len] = 0u;
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(extra, len + 1u, &meta), 0);
        free(extra);
    }
    uint8_t *corrupt = (uint8_t *)malloc(len);
    if (corrupt) {
        memcpy(corrupt, blob, len);
        corrupt[prefix] ^= 0x5Au; /* extension magic */
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(corrupt, len, &meta), 0);
        memcpy(corrupt, blob, len);
        corrupt[NVMTL_AIR_NVSC_OFF_VERSION] = NVMTL_AIR_NVSC_VERSION_LEGACY;
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(corrupt, len, &meta), 0);
        memcpy(corrupt, blob, len);
        corrupt[prefix + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_RESERVED] = 1u;
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(corrupt, len, &meta), 0);
        memcpy(corrupt, blob, len);
        nvmtl_air_nvsc_store32(corrupt + prefix + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_COUNT, 9u);
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(corrupt, len, &meta), 0);
        memcpy(corrupt, blob, len);
        nvmtl_air_nvsc_store32(corrupt + prefix + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_MASK, 0x1u);
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(corrupt, len, &meta), 0);
        memcpy(corrupt, blob, len);
        nvmtl_air_nvsc_store32(corrupt + prefix + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_COUNT, 17u);
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(corrupt, len, &meta), 0);
        memcpy(corrupt, blob, len);
        nvmtl_air_nvsc_store32(corrupt + prefix + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_FLAGS, 0xFFu);
        CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(corrupt, len, &meta), 0);
        free(corrupt);
    }
    /* Extension encode/decode round-trip and malformed-field negatives. */
    uint8_t ext[NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES];
    nvmtl_air_nvsc_compositor_t dec, badm;
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_encode(ext, &meta), 1);
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_decode(ext, sizeof ext, &dec), 1);
    CHECK_EQ(dec.flags, meta.flags);
    CHECK_EQ(dec.color_attachment_count, meta.color_attachment_count);
    CHECK_EQ(dec.color_attachment_formats, meta.color_attachment_formats);
    CHECK_EQ(dec.color_attachment_write_mask, meta.color_attachment_write_mask);
    CHECK_EQ(dec.texture_count, meta.texture_count);
    CHECK_EQ(dec.texture_binding_mask, meta.texture_binding_mask);
    CHECK_EQ(dec.sampler_count, meta.sampler_count);
    CHECK_EQ(dec.sampler_binding_mask, meta.sampler_binding_mask);
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_decode(ext, sizeof ext - 1u, &dec), 0);
    for (unsigned mut = 0u; mut < 6u; mut++) {
        uint8_t copy[NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES];
        memcpy(copy, ext, sizeof copy);
        if (mut == 0u) copy[NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MAGIC] ^= 0xFFu;
        else if (mut == 1u) nvmtl_air_nvsc_store32(
            copy + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_VERSION, 2u);
        else if (mut == 2u) copy[NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_RESERVED] = 1u;
        else if (mut == 3u) nvmtl_air_nvsc_store32(
            copy + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_COUNT, 0u);
        else if (mut == 4u) nvmtl_air_nvsc_store32(
            copy + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_MASK, 0u);
        else nvmtl_air_nvsc_store32(
            copy + NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_FLAGS, 0x80u);
        CHECK_EQ(nvmtl_air_nvsc_compositor_ext_decode(copy, sizeof copy, &dec), 0);
    }
    badm = meta;
    badm.color_attachment_count = 9u;
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_encode(ext, &badm), 0);
    badm = meta;
    badm.texture_binding_mask = 0x1u; /* popcount 1 != count 2 */
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_encode(ext, &badm), 0);
    badm = meta;
    badm.sampler_count = 17u;
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_encode(ext, &badm), 0);
    badm = meta;
    badm.flags |= 0x80u;
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_encode(ext, &badm), 0);
    badm = meta;
    badm.color_attachment_write_mask = 0u; /* formats set but masks zero */
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_encode(ext, &badm), 0);
    badm = meta;
    badm.flags |= NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK; /* inconsistent */
    CHECK_EQ(nvmtl_air_nvsc_compositor_ext_encode(ext, &badm), 0);
    free(blob);
    nvmtl_air_strict_compile_result_free(&res);

    /* Partial write mask variant (RT1 nibble 0x7). */
    make_compositor_result(&res, 1, 0x7Fu);
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&res.graphics, &cinfo, err, sizeof err), 0);
    CHECK_EQ(cinfo.flags, NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT | NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED |
                          NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK);
    CHECK_EQ(cinfo.write_mask_compat_flags, NVMTL_AIR_NVSC_COMP_MASK_FLAG_PARTIAL);
    blob = NULL; len = 0u; prefix = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res, &blob, &len), 0);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_VERSION), NVMTL_AIR_NVSC_VERSION_COMPOSITOR);
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(blob, len, &meta), 1);
    CHECK_EQ(meta.color_attachment_write_mask, 0x7Fu);
    CHECK_EQ(meta.flags, NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT | NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED |
                         NVMTL_AIR_NVSC_COMP_FLAG_PARTIAL_WRITE_MASK);
    CHECK_EQ(meta.write_mask_compat_flags, NVMTL_AIR_NVSC_COMP_MASK_FLAG_PARTIAL);
    free(blob);
    nvmtl_air_strict_compile_result_free(&res);

    /* Legacy single-RT compositor: version 2, no extension, exact legacy size. */
    make_compositor_result(&res, 0, 0xFu);
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&res.graphics, &cinfo, err, sizeof err), 0);
    CHECK_EQ(cinfo.color_attachment_count, 1u);
    CHECK_EQ(cinfo.texture_count, 0u);
    CHECK_EQ(cinfo.sampler_count, 0u);
    blob = NULL; len = 0u; prefix = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res, &blob, &len), 0);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_VERSION), NVMTL_AIR_NVSC_VERSION_LEGACY);
    CHECK(nvsc_len(blob, len, &prefix));
    CHECK_EQ(len, prefix);
    CHECK_EQ(len, NVMTL_AIR_NVSC_HEADER_BYTES + strlen("fixed_frag_lpf_cpf") +
                  res.text.gw.text_len + res.graphics.isa_bytes);
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(blob, len, &meta), 0);
    free(blob);
    nvmtl_air_strict_compile_result_free(&res);

    /* Layout compositor negatives. */
    make_compositor_result(&res, 1, 0xFFu); /* MRT2 + tex2/samp1 */
    {
        nullarc_air_nir_graphics_result_t g = res.graphics;
        g.stage = NULLARC_AIR_NIR_STAGE_VERTEX;
        CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&g, &cinfo, err, sizeof err), -1);
        g = res.graphics;
        g.num_outputs = 1u;
        CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&g, &cinfo, err, sizeof err), -1);
        g = res.graphics;
        g.spi_shader_col_format = 0x45u; /* RT0 format 5 not FP16_ABGR(4) */
        CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&g, &cinfo, err, sizeof err), -1);
        g = res.graphics;
        g.cb_shader_mask = 0x0Fu; /* only RT0 active, outputs still 2 */
        CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&g, &cinfo, err, sizeof err), -1);
        g = res.graphics;
        g.n_textures = 17u; /* exceeds the NVSC v2 16-texture bound */
        CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&g, &cinfo, err, sizeof err), -1);
        g = res.graphics;
        g.n_samplers = 17u;
        CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_compositor(&g, &cinfo, err, sizeof err), -1);
    }
    nvmtl_air_strict_compile_result_free(&res);

    /* nvmtl_air_nvsc_compositor_required truth table. */
    {
        nvmtl_air_nvsc_compositor_t m;
        memset(&m, 0, sizeof m);
        m.color_attachment_count = 1u;
        m.color_attachment_formats = 0x4u;
        m.color_attachment_write_mask = 0xFu;
        m.blend_compat_flags = NVMTL_AIR_NVSC_COMP_BLEND_FLAG_NO_BLEND_REQUIRED;
        m.write_mask_compat_flags = NVMTL_AIR_NVSC_COMP_MASK_FLAG_ALL_FULL;
        CHECK_EQ(nvmtl_air_nvsc_compositor_required(&m), 0);
        m.color_attachment_count = 2u;
        m.color_attachment_formats = 0x44u;
        m.color_attachment_write_mask = 0xFFu;
        m.flags = NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT;
        CHECK_EQ(nvmtl_air_nvsc_compositor_required(&m), 1);
        m.flags = 0u; m.color_attachment_count = 1u; m.color_attachment_formats = 0x4u;
        m.color_attachment_write_mask = 0xFu;
        m.texture_count = 1u; m.texture_binding_mask = 0x1u;
        m.sampler_count = 1u; m.sampler_binding_mask = 0x1u;
        m.flags = NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED;
        CHECK_EQ(nvmtl_air_nvsc_compositor_required(&m), 1);
    }
}

int main(int argc, char **argv)
{
    if (argc != 9) {
        fprintf(stderr, "usage: %s vertex frag dup bad dbl text_cache isa_cache tag\n", argv[0]);
        return 2;
    }
    size_t vlen = 0, flen = 0, dlen = 0, blen = 0, dblen = 0;
    unsigned char *vertex = read_file(argv[1], &vlen);
    unsigned char *frag = read_file(argv[2], &flen);
    unsigned char *dup = read_file(argv[3], &dlen);
    unsigned char *bad = read_file(argv[4], &blen);
    unsigned char *dbl = read_file(argv[5], &dblen);
    CHECK(vertex && frag && dup && bad && dbl);
    if (vertex && frag) {
        check_gateway_vertex(vertex, vlen, argv[6]);
        check_gateway_fragment(frag, flen, argv[6]);
        check_negative_fixtures(dup, dlen, bad, blen, dbl, dblen);
        check_nvsc_compositor();
    }
    printf("G20-B harness %s: checks=%d failures=%d\n", argv[8], checks, failures);
    free(vertex); free(frag); free(dup); free(bad); free(dbl);
    return failures ? 1 : 0;
}
'''


# ---------------------------------------------------------------------------
# C harness: bounded helper call-graph guard (includes gateway.c for static
# guard access; no production ABI change)
# ---------------------------------------------------------------------------

GUARD_HARNESS = r'''
#include "nvmtl_air_gateway.c"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(v) do { if (!(v)) { failures++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); } } while (0)

static void reset_module(nvmtl_air_sem_module_t *m, unsigned nfuncs)
{
    memset(m, 0, sizeof *m);
    m->type_count = 2u;
    m->types[0].kind = NVMTL_AIR_SEM_TYPE_FUNCTION;
    m->types[0].ret_type = 1u;
    m->types[1].kind = NVMTL_AIR_SEM_TYPE_VOID;
    m->func_count = nfuncs;
    m->air_entry_function = 0u;
    for (unsigned i = 0; i < nfuncs; i++) {
        nvmtl_air_sem_function_t *fn = &m->functions[i];
        fn->type_id = 0u;
        fn->ret_type = 1u;
        fn->has_return = 1;
        fn->return_void = 1;
        fn->linkage = NVMTL_AIR_SEM_LINK_INTERNAL;
        fn->calling_conv = 0u;
        fn->param_count = 0u;
        fn->block_count = 1u;
        snprintf(fn->name, sizeof fn->name, "f%u", i);
    }
    m->value_count = 0u;
}

static void add_call(nvmtl_air_sem_module_t *m, unsigned def, unsigned slot,
                     unsigned target_def, int is_decl)
{
    nvmtl_air_sem_function_t *fn = &m->functions[def];
    const uint32_t vid = m->value_count++;
    m->values[vid].kind = NVMTL_AIR_SEM_VALUE_FUNCTION;
    m->values[vid].type_id = 0u;
    m->values[vid].index = is_decl ? NVMTL_AIR_SEM_NO_INDEX : target_def;
    nvmtl_air_sem_inst_t *in = &fn->insts[slot];
    memset(in, 0, sizeof *in);
    in->kind = NVMTL_AIR_SEM_INST_CALL;
    in->value_id = NVMTL_AIR_SEM_NO_INDEX;
    in->type_id = 1u;
    in->operand_count = 1u;
    in->operands[0].kind = NVMTL_AIR_SEM_VALUE_FUNCTION;
    in->operands[0].type_id = 0u;
    in->operands[0].index = vid;
    fn->inst_count = slot + 1u;
}

int main(void)
{
    nvmtl_air_sem_module_t m;

    /* Valid chain entry -> f1 -> f2. */
    reset_module(&m, 3u);
    add_call(&m, 0u, 0u, 1u, 0);
    add_call(&m, 1u, 0u, 2u, 0);
    CHECK(gw_guard_module_definitions(&m, 0u) == 1);

    /* Calls to declarations (module values with NO_INDEX) stay allowed. */
    reset_module(&m, 2u);
    add_call(&m, 0u, 0u, 0u, 1);
    add_call(&m, 1u, 0u, 0u, 1);
    CHECK(gw_guard_module_definitions(&m, 0u) == 1);

    /* Direct recursion fails closed. */
    reset_module(&m, 2u);
    add_call(&m, 0u, 0u, 1u, 0);
    add_call(&m, 1u, 0u, 1u, 0);
    CHECK(gw_guard_module_definitions(&m, 0u) == 0);

    /* Indirect cycle fails closed. */
    reset_module(&m, 3u);
    add_call(&m, 0u, 0u, 1u, 0);
    add_call(&m, 1u, 0u, 2u, 0);
    add_call(&m, 2u, 0u, 1u, 0);
    CHECK(gw_guard_module_definitions(&m, 0u) == 0);

    /* Depth 8 (entry + 8 helpers) is admitted; depth 9 fails closed. */
    reset_module(&m, 9u);
    for (unsigned i = 0; i < 8u; i++) add_call(&m, i, 0u, i + 1u, 0);
    CHECK(gw_guard_module_definitions(&m, 0u) == 1);
    reset_module(&m, 10u);
    for (unsigned i = 0; i < 9u; i++) add_call(&m, i, 0u, i + 1u, 0);
    CHECK(gw_guard_module_definitions(&m, 0u) == 0);

    /* Duplicate definition names fail closed. */
    reset_module(&m, 2u);
    snprintf(m.functions[1].name, sizeof m.functions[1].name, "%s", m.functions[0].name);
    CHECK(gw_guard_module_definitions(&m, 0u) == 0);

    /* A helper may not re-enter the entry point. */
    reset_module(&m, 2u);
    add_call(&m, 0u, 0u, 1u, 0);
    add_call(&m, 1u, 0u, 0u, 0);
    CHECK(gw_guard_module_definitions(&m, 0u) == 0);

    printf("G20-B helper guard: failures=%d\n", failures);
    return failures ? 1 : 0;
}
'''


def build_dylib(work: Path, env: dict[str, str]) -> Path:
    dylib = ROOT / "build" / "item328_native_standalone" / "libnullarc_air_nir.dylib"
    if dylib.is_file():
        return dylib
    out = work / "libnullarc_air_nir.dylib"
    env = dict(env)
    env.setdefault("MESA_DIR", str(Path.home() / "gpu/stage3-phase0/mesa-min"))
    env.setdefault("MESA_BUILD", str(Path(env["MESA_DIR"]) / "build"))
    subprocess.run(["sh", str(ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"), str(out)],
                   env=env, check=True)
    return out


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()

    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("NVMTL_", "DYLD_"))}
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    env["UBSAN_OPTIONS"] = "halt_on_error=1"
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []

    with tempfile.TemporaryDirectory(prefix="track-g20b-") as directory:
        work = Path(directory)
        dylib = build_dylib(work, env)
        text_cache = work / "text"
        isa_cache = work / "isa"
        text_cache.mkdir()
        isa_cache.mkdir()
        env.update(NVMTL_AIR_NIR_DYLIB=str(dylib), NVMTL_AIR_COMPILER_FC="1",
                   NVMTL_AIR_NIR_CACHE="1", NVMTL_AIR_NIR_CACHE_DIR=str(isa_cache))

        fixtures = {
            "vertex": vertex_static_init(),
            "fragment": fragment_multi(),
            "duplicate": duplicate_entry_vertex(),
            "bad_entry": vertex_static_init(mutation="bad-entry-index"),
            "double_store": vertex_static_init(mutation="double-store"),
        }
        paths = {}
        for name, data in fixtures.items():
            path = work / f"{name}.bc"
            path.write_bytes(data)
            paths[name] = path

        harness_src = work / "harness.c"
        harness_src.write_text(HARNESS, encoding="utf-8")
        harness = work / "harness"
        sources = ("nvmtl_air_decode.c", "nvmtl_air_gateway.c", "nvmtl_air_loader_strict.c",
                   "nvmtl_air_strict_compile.c", "nvmtl_air_nir_loader.c")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", "-Wl,-dead_strip", *sanitizer,
                        "-I", str(SRC), str(harness_src),
                        *(SRC / name for name in sources), "-o", str(harness)],
                       check=True, env=env)

        guard_src = work / "guard.c"
        guard_src.write_text(GUARD_HARNESS, encoding="utf-8")
        guard = work / "guard"
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer,
                        "-I", str(SRC), str(guard_src), str(SRC / "nvmtl_air_decode.c"),
                        "-o", str(guard)], check=True, env=env)

        subprocess.run([str(guard)], check=True, env=env)
        tag = "asan" if args.asan else "cpu"
        subprocess.run([str(harness), str(paths["vertex"]), str(paths["fragment"]),
                        str(paths["duplicate"]), str(paths["bad_entry"]),
                        str(paths["double_store"]), str(text_cache), str(isa_cache), tag],
                       check=True, env=env)

    print("Track G20-B gateway multi-def + NVSC v2 checks passed"
          + (" with ASan/UBSan" if args.asan else ""))


if __name__ == "__main__":
    main()
