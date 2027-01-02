#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Track G20-D1: end-to-end CPU strict compile of QuartzCore compositor shaders.

Synthetic bitcode fixtures only (no proprietary metallib bytes are stored or
read):

  * a 2-definition scalable static-init vertex module (constructor at
    definition index 0, named entry at definition index 1) modeling the real
    QuartzCore fixed_vert_lpf_spc / fixed_vert_lpf_gen wrappers: the ctor
    folds a dynamic switch-driven 4-block diamond with ICMP UGT, OR, XOR,
    SELECT and a multi-block PHI; the entry has a dynamic SWITCH, a 3-arm
    PHI, SHUFFLEVECTOR, a module-internal AIR intrinsic CALL and a 13-field
    packed vertex output built with INSERTVALUE.  The module is decoded by the
    strict gateway, specialized with function constants, lowered through the
    real Mesa Stage 3 NIR/ACO dylib and serialized as an NVSC v2 blob.
  * two distinct function-constant specializations produce different canonical
    text and different GFX11 ACO ISA bytes, and a warm gateway cache recompile
    is byte-identical.
  * negative fixtures: malformed packed output count, missing position output,
    unsupported texture input descriptor, out-of-range buffer binding, a
    malformed switch case type and an internal-linkage declaration; plus
    malformed/absent function constant tables, sparse-buffer OOB/duplicate and
    out-of-range graphics binding metadata.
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


# Type ids (all references are backward).
T_VOID, T_PTR, T_I32, T_I8, T_I1, T_F32 = 0, 1, 2, 3, 4, 5
T_V4, T_V2, T_FC_PTR, T_ARR16, T_CFG_PTR = 6, 7, 8, 9, 10
T_STRUCT, T_CTORARR, T_PACK13, T_CTOR_FN = 11, 12, 13, 14
T_MASK4I, T_MASK2I, T_DECL_FN, T_ENTRY_FN = 15, 16, 17, 18

TYPES = [
    (2,),                                   # 0 void
    (25, 0),                                # 1 opaque ptr
    (7, 32),                                # 2 i32
    (7, 8),                                 # 3 i8
    (7, 1),                                 # 4 i1
    (3,),                                   # 5 float
    (12, 4, 5),                             # 6 <4 x float>
    (12, 2, 5),                             # 7 <2 x float>
    (8, 3, 2),                              # 8 i8 addrspace(2)*
    (11, 16, 3),                            # 9 [16 x i8]
    (8, 9, 2),                              # 10 ptr addrspace(2) to [16 x i8]
    (18, 0, 2, 1, 1),                       # 11 {i32, ptr, ptr}
    (11, 1, 11),                            # 12 [1 x {i32, ptr, ptr}]
    (18, 1, 6, 5, 7, 7, 7, 7, 6, 5, 7, 7, 7, 7, 6),  # 13 packed 13-field vertex output
    (21, 0, 0),                             # 14 void ()
    (12, 4, 2),                             # 15 <4 x i32>
    (12, 2, 2),                             # 16 <2 x i32>
    (21, 0, 6, 2),                          # 17 <4 x float> (i32) declaration
    (21, 0, 13, 6, 10),                     # 18 entry: packed13(<4 x float>, ptr as2 [16 x i8])
]

class Body:
    def __init__(self, bc, vc, c, p):
        self.bc = bc; self.vc = vc; self.c = c; self.p = p
    def rel(self, vid): return self.vc - vid
    def rec(self, code, *ops, consume=0):
        self.bc.record(code, *ops); self.vc += consume

def scalable_vertex_fixture(entry_name: str = "g20d1_vertex", mutation: str | None = None) -> bytes:
    """Synthetic scalable static-init vertex shader with the G20-D1 shape:
    ctor(3-block CMP/OR/XOR/SELECT/PHI diamond) + entry(dynamic SWITCH,
    multi-arm PHI, SHUFFLEVECTOR, intrinsic CALL, 13-field INSERTVAL)."""
    bc = Bitcode()
    names = ""
    def symbol(name):
        nonlocal names
        pair = (len(names), len(name))
        names += name
        return pair

    # Module value layout: globals 0,1,2; defs 3,4; decl 5; constants 6+.
    # Build the constant list first so global initializer ids are known.
    const_records = []   # (ops_tuple, consumes_value)
    const_ids = {}
    nxt = 6
    def cset(tid):
        const_records.append(((1, tid), False))
    def cemit(code, *ops, name=None):
        nonlocal nxt
        const_records.append(((code,) + ops, True))
        if name is not None:
            const_ids[name] = nxt
        nxt += 1
    cset(T_I8)
    cemit(3, name="undef_i8")        # 6
    cemit(4, 0, name="i8_0")         # 7
    cemit(4, 2, name="i8_1")         # 8
    cemit(4, 4, name="i8_2")         # 9
    cset(T_I32)
    cemit(4, 0, name="i32_0")        # 10
    cemit(4, 2, name="i32_1")        # 11
    cemit(4, 2 * 65535, name="i32_65535")  # 12
    cset(T_I1)
    cemit(4, 3, name="i1_true")      # 13
    cemit(4, 0, name="i1_false")     # 14
    cset(T_PTR)
    cemit(2, name="ptr_null")        # 15
    cset(T_STRUCT)
    cemit(7, 12, 3, 15, name="ctor_elem")   # 16
    cset(T_CTORARR)
    cemit(7, 16, name="ctor_array")         # 17
    cset(T_V4)
    one = 0x3F800000
    cemit(22, one, 0, 0, one, name="red")     # 18
    cemit(22, 0, one, 0, one, name="green")   # 19
    cemit(22, 0, 0, one, one, name="blue")    # 20
    cemit(26, name="poison_v4")               # 21
    cset(T_MASK4I)
    cemit(22, 1, 1, 1, 1, name="mask_bcast")  # 22
    cemit(22, 0, 1, 2, 3, name="mask_ident")  # 23
    cset(T_MASK2I)
    cemit(22, 0, 1, name="mask_v2_lo")        # 24
    cemit(22, 2, 3, name="mask_v2_hi")        # 25
    cset(T_PACK13)
    cemit(3, name="undef_pack13")             # 26
    cset(T_I32)
    cemit(4, 4, name="i32_2")                 # 2 as signed value
    cemit(4, 32, name="i32_16")               # 16 as signed value
    cset(T_I8)
    cemit(4, 6, name="i8_3")                  # 3 as signed value
    cemit(4, 8, name="i8_4")                  # 4 as signed value
    module_value_count = nxt

    # GLOBALVAR records reference the constant value ids computed above.
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        bc.string(5, "air.fc_initializer")
        bc.string(5, "air.static_init")
        with bc.block(17):
            bc.record(1, len(TYPES))
            for trec in TYPES:
                bc.record(*trec)
        # 0: function constant global (i8 addrspace(2) constant, section 1).
        bc.record(7, *symbol("source"), T_I8, 11, const_ids["undef_i8"] + 1, 3, 1, 1,
                  0, 0, 0, 1, 0, 0, 0, 1, 0, 0)
        # 1: ctor-derived global (i8 addrspace(2), init 0).
        bc.record(7, *symbol("bound"), T_I8, 10, const_ids["i8_0"] + 1, 3, 1, 0)
        # 2: llvm.global_ctors
        bc.record(7, *symbol("llvm.global_ctors"), T_CTORARR, 2, const_ids["ctor_array"] + 1, 2, 0, 0)
        # Function records: value 3 ctor, value 4 entry, value 5 declaration.
        bc.record(8, *symbol("initialize"), T_CTOR_FN, 0, 0, 3, 0, 0, 2, *([0] * 10))
        bc.record(8, *symbol(entry_name), T_ENTRY_FN, 0, 0, 0, 0, 0, 0, *([0] * 10))
        if mutation == "bad-decl-linkage":
            bc.record(8, *symbol("air.unpack.unorm4x8.v4f32"), T_DECL_FN, 0, 1, 3, 0, 0, 0, *([0] * 10))
        else:
            bc.record(8, *symbol("air.unpack.unorm4x8.v4f32"), T_DECL_FN, 0, 1, 0, 0, 0, 0, *([0] * 10))
        with bc.block(11):
            for ops, _ in const_records:
                bc.record(*ops)

        # ---- metadata (shared METADATA_STRINGS table, record 35) ----
        with bc.block(15, 3):
            strings = []
            def sid(text):
                if text not in strings:
                    strings.append(text)
                return strings.index(text) + 1
            # Pre-register every string used below so ids follow table order.
            for t in ("air.arg_type_name", "float4", "air.arg_name", "air.position",
                      "position", "air.point_size", "float", "psize0",
                      "air.vertex_output", "float2", "tc0", "tc1", "tc2", "tc3",
                      "color0", "psize1", "td0", "td1", "td2", "td3", "color1",
                      "air.vertex_input", "air.location_index", "air.buffer",
                      "air.read", "air.address_space", "air.arg_type_size",
                      "air.arg_type_align_size", "uchar", "config",
                      "air.vertex", "air.function_constants", "selector",
                      "air.texture", "texture2d<float, sample>", "tex"):
                sid(t)
            # Encode the shared string blob: VBR6 lengths, zero pad to 4, bytes.
            hdr = bytearray()
            bitpos = 0
            def put_hdr(value, width=6):
                nonlocal bitpos
                cont = 1 << (width - 1)
                while value >= cont:
                    for sh in range(width):
                        b = (value & (cont - 1)) | cont
                        byte, bit = divmod(bitpos, 8)
                        if bit == 0: hdr.append(0)
                        hdr[byte] |= ((b >> sh) & 1) << bit
                        bitpos += 1
                    value >>= width - 1
                for sh in range(width):
                    byte, bit = divmod(bitpos, 8)
                    if bit == 0: hdr.append(0)
                    hdr[byte] |= ((value >> sh) & 1) << bit
                    bitpos += 1
            for t in strings:
                put_hdr(len(t))
            while len(hdr) % 4: hdr.append(0)
            off = len(hdr)
            blob = bytes(hdr) + "".join(strings).encode("ascii")
            # Local abbreviation: literal 35, VBR6 count, VBR6 offset, Blob.
            bc.put(2, bc.width)          # DEFINE_ABBREV
            bc.vbr(4, 5)                 # 4 abbrev operands
            bc.put(1, 1); bc.vbr(35, 8)  # op0: literal record code 35
            bc.put(0, 1); bc.put(2, 3); bc.vbr(6, 5)  # op1: VBR6
            bc.put(0, 1); bc.put(2, 3); bc.vbr(6, 5)  # op2: VBR6
            bc.put(0, 1); bc.put(5, 3)   # op3: Blob
            bc.put(4, bc.width)          # first user abbreviation id = 4
            bc.vbr(len(strings))
            bc.vbr(off)
            bc.vbr(len(blob))
            bc.align()
            for byte in blob:
                bc.put(byte, 8)
            bc.align()

            state = {"next": len(strings) + 1}
            def mval(tid, vid):
                n = state["next"]; state["next"] += 1
                bc.record(2, tid, vid)
                return n
            def mnode(*ops):
                n = state["next"]; state["next"] += 1
                bc.record(3, *ops)
                return n
            def mname(text, node):
                bc.string(4, text)
                bc.record(10, node - 1)

            arg_t = sid("air.arg_type_name"); arg_n = sid("air.arg_name")
            float4_s = sid("float4"); float2_s = sid("float2"); float_s = sid("float")
            pos_key = sid("air.position"); psize_key = sid("air.point_size")
            vout_key = sid("air.vertex_output")
            outputs = []
            outputs.append(mnode(pos_key, arg_t, float4_s, arg_n, sid("position")))
            outputs.append(mnode(psize_key, arg_t, float_s, arg_n, sid("psize0")))
            for i in range(4):
                outputs.append(mnode(vout_key, arg_t, float2_s, arg_n, sid(f"tc{i}")))
            outputs.append(mnode(vout_key, arg_t, float4_s, arg_n, sid("color0")))
            outputs.append(mnode(psize_key, arg_t, float_s, arg_n, sid("psize1")))
            for i in range(4):
                outputs.append(mnode(vout_key, arg_t, float2_s, arg_n, sid(f"td{i}")))
            outputs.append(mnode(vout_key, arg_t, float4_s, arg_n, sid("color1")))
            assert len(outputs) == 13
            out_list = mnode(*outputs)

            in_attrs = mnode(
                mval(T_I32, const_ids["i32_0"]), sid("air.vertex_input"),
                sid("air.location_index"), mval(T_I32, const_ids["i32_0"]),
                mval(T_I32, const_ids["i32_1"]), arg_t, float4_s, arg_n,
                sid("position"))
            if mutation == "oob-binding":
                loc_md = mval(T_I32, const_ids["i32_65535"])
            else:
                loc_md = mval(T_I32, const_ids["i32_0"])
            in_buf = mnode(
                mval(T_I32, const_ids["i32_1"]), sid("air.buffer"),
                sid("air.location_index"), loc_md,
                mval(T_I32, const_ids["i32_1"]), sid("air.read"),
                sid("air.address_space"), mval(T_I32, const_ids["i32_2"]),
                sid("air.arg_type_size"), mval(T_I32, const_ids["i32_16"]),
                sid("air.arg_type_align_size"), mval(T_I32, const_ids["i32_16"]),
                arg_t, sid("uchar"), arg_n, sid("config"))
            if mutation == "texture-input":
                in_buf = mnode(
                    mval(T_I32, const_ids["i32_1"]), sid("air.texture"),
                    sid("air.location_index"), mval(T_I32, const_ids["i32_0"]),
                    mval(T_I32, const_ids["i32_1"]), arg_t,
                    sid("texture2d<float, sample>"), arg_n, sid("tex"))
            if mutation == "malformed-output":
                out_list = mnode(*outputs[:12])  # field count mismatch (12 vs 13)
            if mutation == "missing-position":
                outputs[0] = mnode(psize_key, arg_t, float_s, arg_n, sid("psize0"))
                out_list = mnode(*outputs)
            in_list = mnode(in_attrs, in_buf)
            entry_val = mval(T_PTR, 4)
            entry_md = mnode(entry_val, out_list, in_list)
            mname("air.vertex", entry_md)
            mname("air.function_constants", mnode(
                mval(T_FC_PTR, 0), sid("uchar"), sid("selector"),
                mval(T_I32, const_ids["i32_0"]), mval(T_I1, const_ids["i1_true"])))

        # ---- ctor body (value 3, base = module_value_count) ----
        with bc.block(12):
            ctx = Body(bc, module_value_count, const_ids, [])
            ctx.rec(1, 4)                                  # 4 blocks
            ctx.vc += 0
            # entry block: load fc global, eq/sle compares, OR, XOR, SELECT, CBR.
            ctx.rec(20, ctx.rel(0), T_I8, 1, 0, consume=1)         # L  (vid M)
            L = ctx.vc - 1
            ctx.rec(28, ctx.rel(L), ctx.rel(const_ids["i8_0"]), 32, consume=1)  # eq -> i1
            eq = ctx.vc - 1
            ctx.rec(28, ctx.rel(L), ctx.rel(const_ids["i8_1"]), 34, consume=1)  # sle -> i1 (new predicate)
            sle = ctx.vc - 1
            ctx.rec(2, ctx.rel(eq), ctx.rel(sle), 11, consume=1)   # OR i1
            o = ctx.vc - 1
            ctx.rec(2, ctx.rel(L), ctx.rel(const_ids["i8_1"]), 12, consume=1)  # XOR i8
            x = ctx.vc - 1
            ctx.rec(5, ctx.rel(x), ctx.rel(L), ctx.rel(o), consume=1)  # select cond o, x, L -> i8
            sel = ctx.vc - 1
            ctx.rec(11, 1, 2, ctx.rel(o))                           # CBR o -> 1 / 2
            # block1: add sel, 1 -> br 3
            ctx.rec(2, ctx.rel(sel), ctx.rel(const_ids["i8_1"]), 0, consume=1)
            tval = ctx.vc - 1
            ctx.rec(11, 3)
            # block2: xor sel, 2 -> br 3
            ctx.rec(2, ctx.rel(sel), ctx.rel(const_ids["i8_2"]), 12, consume=1)
            fval = ctx.vc - 1
            ctx.rec(11, 3)
            # block3: phi [tval, 1], [fval, 2]; store to bound(1); ret void
            ctx.rec(16, T_I8, 2 * (ctx.vc - tval), 1, 2 * (ctx.vc - fval), 2, consume=1)
            ph = ctx.vc - 1
            ctx.rec(44, ctx.rel(1), ctx.rel(ph), 1, 0)              # STORE i8 -> global bound
            ctx.rec(10)                                             # ret void

        # ---- entry body (value 4) ----
        with bc.block(12):
            p0, p1 = module_value_count, module_value_count + 1
            ctx = Body(bc, module_value_count + 2, const_ids, [p0, p1])
            ctx.rec(1, 5)                                           # 5 blocks
            # Load the ctor-derived global and compare it to 0; the result is a
            # constant after specialization, so the join select and emitted code
            # depend on the function-constant specialization.
            ctx.rec(20, ctx.rel(1), T_I8, 1, 0, consume=1)           # load i8 @bound
            bnd = ctx.vc - 1
            ctx.rec(28, ctx.rel(bnd), ctx.rel(const_ids["i8_3"]), 34, consume=1)  # ugt 3 -> i1
            scond = ctx.vc - 1
            # GEP config buffer [16 x i8] at index [0,0] -> ptr as2 i8
            ctx.rec(43, 1, T_ARR16, ctx.rel(p1),
                    ctx.rel(const_ids["i32_0"]), ctx.rel(const_ids["i32_0"]), consume=1)
            gp = ctx.vc - 1
            ctx.rec(20, ctx.rel(gp), T_I8, 1, 0, consume=1)          # load i8 sel
            selv = ctx.vc - 1
            if mutation == "malformed-switch":
                # case value type mismatch: use i32 constant as i8 case id
                ctx.rec(12, T_I8, ctx.rel(selv), 3,
                        const_ids["i32_0"], 1, const_ids["i8_1"], 2)
            else:
                ctx.rec(12, T_I8, ctx.rel(selv), 3,
                        const_ids["i8_0"], 1, const_ids["i8_1"], 2)
            # armA block1: shuffle phi source: broadcast lane 1 of %0, br join(4)
            ctx.rec(8, ctx.rel(p0), ctx.rel(const_ids["poison_v4"]),
                    ctx.rel(const_ids["mask_bcast"]), consume=1)
            va = ctx.vc - 1
            ctx.rec(11, 4)
            # armB block2: tail call intrinsic; br join(4)
            callee = 5  # declaration module value id
            ctx.rec(34, 0, 0x8001, T_DECL_FN, ctx.rel(callee),
                    ctx.rel(const_ids["i32_0"]), consume=1)
            vb = ctx.vc - 1
            ctx.rec(11, 4)
            # armC block3 (default): identity shuffle of %0, br join(4)
            ctx.rec(8, ctx.rel(p0), ctx.rel(const_ids["poison_v4"]),
                    ctx.rel(const_ids["mask_ident"]), consume=1)
            vc_ = ctx.vc - 1
            ctx.rec(11, 4)
            # join block4: 3-arm PHI <4 x float>
            ctx.rec(16, T_V4, 2 * (ctx.vc - va), 1, 2 * (ctx.vc - vb), 2,
                    2 * (ctx.vc - vc_), 3, consume=1)
            phi = ctx.vc - 1
            # shufflevector broadcast x and <2 x float> slices + extract scalar
            ctx.rec(8, ctx.rel(phi), ctx.rel(const_ids["poison_v4"]),
                    ctx.rel(const_ids["mask_bcast"]), consume=1)
            bx = ctx.vc - 1
            ctx.rec(8, ctx.rel(phi), ctx.rel(const_ids["poison_v4"]),
                    ctx.rel(const_ids["mask_v2_lo"]), consume=1)
            v2lo = ctx.vc - 1
            ctx.rec(8, ctx.rel(phi), ctx.rel(const_ids["poison_v4"]),
                    ctx.rel(const_ids["mask_v2_hi"]), consume=1)
            v2hi = ctx.vc - 1
            ctx.rec(6, ctx.rel(phi), ctx.rel(const_ids["i32_0"]), consume=1)  # extractelement 0
            fsc = ctx.vc - 1
            # select cond, phi, bx  (cond is constant after specialization)
            ctx.rec(5, ctx.rel(phi), ctx.rel(bx), ctx.rel(scond), consume=1)
            sel4 = ctx.vc - 1
            # 13-field insertvalue chain
            field_vals = [sel4, fsc, v2lo, v2hi, v2lo, v2hi, bx, fsc, v2lo, v2hi, v2lo, v2hi, bx]
            agg = const_ids["undef_pack13"]
            for idx, fv in enumerate(field_vals):
                ctx.rec(27, ctx.rel(agg), ctx.rel(fv), idx, consume=1)
                agg = ctx.vc - 1
            ctx.rec(10, ctx.rel(agg))
    bc.strtab(names)
    return bytes(bc.data)


HARNESS = r'''#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_nir_gfx_layout.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_fc_encode.h"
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

static int count_substr(const char *hay, const char *needle)
{
    int n = 0;
    const size_t nl = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += nl) n++;
    return n;
}

static void add_spec(nullarc_air_nir_fc_spec_t *s, uint32_t idx, uint32_t ty, uint32_t val)
{
    memset(s, 0, sizeof *s);
    s->index = idx;
    s->data_type = ty;
    s->byte_size = nvmtl_air_nir_fc_type_bytes(ty);
    for (unsigned k = 0; k < s->byte_size; k++) s->value[k] = (uint8_t)(val >> (8 * k));
}

static void check_positive(const uint8_t *air, size_t len, const char *text_cache)
{
    nvmtl_air_gateway_result_t r1, r2;
    nvmtl_air_gateway_diag_t d1, d2;
    memset(&r1, 0, sizeof r1);
    memset(&r2, 0, sizeof r2);
    int rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "g20d1_vertex", text_cache, 0, &r1, &d1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(r1.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(r1.stage, NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK(strcmp(r1.entry_name, "g20d1_vertex") == 0);
    CHECK(r1.text != NULL);
    CHECK_EQ(r1.text_len, strlen(NVMTL_AIR_NVSC_STATIC_INIT) + 1u);
    CHECK(strncmp(r1.text, NVMTL_AIR_NVSC_STATIC_INIT, strlen(NVMTL_AIR_NVSC_STATIC_INIT)) == 0);
    CHECK(nvmtl_air_nvsc_has_static_init(r1.text, r1.text_len));
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "g20d1_vertex", text_cache, 0, &r2, &d2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(r2.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(r2.text_len, r1.text_len);
    CHECK(memcmp(r2.text, r1.text, r1.text_len) == 0);
    CHECK(memcmp(r2.text_sha256, r1.text_sha256, 32u) == 0);

    /* Source-identity auto mode resolves stage and entry by name. */
    nvmtl_air_gateway_result_t a1;
    nvmtl_air_gateway_diag_t ad1;
    memset(&a1, 0, sizeof a1);
    rc = nullarc_air_gateway_bytes_to_text_auto(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "g20d1_vertex", NULL, 0, &a1, &ad1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(a1.stage, NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK(strcmp(a1.entry_name, "g20d1_vertex") == 0);
    CHECK_EQ(a1.text_len, r1.text_len);
    CHECK(memcmp(a1.text, r1.text, r1.text_len) == 0);
    nullarc_air_gateway_free(&a1);

    /* Missing entry name and wrong stage fail closed. */
    nvmtl_air_gateway_result_t miss;
    nvmtl_air_gateway_diag_t md;
    memset(&miss, 0, sizeof miss);
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "missing_entry", NULL, 0, &miss, &md);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(md.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
    CHECK(miss.text == NULL && miss.text_len == 0u);
    nullarc_air_gateway_free(&miss);
    memset(&miss, 0, sizeof miss);
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                           "g20d1_vertex", NULL, 0, &miss, &md);
    CHECK(rc < 0);
    CHECK(miss.text == NULL);
    nullarc_air_gateway_free(&miss);

    /* Strict compile + canonical text + GFX11 ACO + NVSC for two distinct
     * function-constant specializations. */
    nullarc_air_nir_fc_spec_t spec1, spec2;
    add_spec(&spec1, 0u, NULLARC_AIR_NIR_FC_TYPE_UINT8, 1u);
    add_spec(&spec2, 0u, NULLARC_AIR_NIR_FC_TYPE_UINT8, 2u);
    nvmtl_air_strict_compile_result_t s1, s2;
    memset(&s1, 0, sizeof s1);
    memset(&s2, 0, sizeof s2);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "g20d1_vertex", text_cache, 0, &spec1, 1u, NULL, &s1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s1.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s1.native_status, 0);
    CHECK_EQ(s1.native_kind, NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
    CHECK(s1.native_error[0] == 0);
    const nullarc_air_nir_graphics_result_t *g = &s1.graphics;
    CHECK_EQ(g->stage, NULLARC_AIR_NIR_STAGE_VERTEX);
    CHECK_EQ(g->wave_size, 32u);
    CHECK_EQ(g->num_outputs, 13u);
    CHECK_EQ(g->num_inputs, 1u);
    CHECK_EQ(g->n_buffers, 1u);
    CHECK_EQ(g->n_scalars, 0u);
    CHECK_EQ(g->n_textures, 0u);
    CHECK_EQ(g->n_samplers, 0u);
    CHECK_EQ(g->has_textures, 0u);
    CHECK_EQ(g->has_discard, 0u);
    CHECK_EQ(g->vs_has_attr_ring, 1u);
    CHECK_EQ(g->attr_ring_sgpr_offset, 2u);
    CHECK_EQ(g->user_sgprs, 8u);
    CHECK_EQ(g->vs_param_exports, 10u);
    CHECK_EQ(g->spi_vs_out_config, 0x12u);
    CHECK_EQ(g->spi_shader_pos_format, 0x44u);
    CHECK_EQ(g->pa_cl_vs_out_cntl & ~0x01210000u, 0u);
    CHECK_EQ(g->arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ(g->n_arg_slots, 2u);
    if (g->n_arg_slots == 2u) {
        CHECK_EQ(g->arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
        CHECK_EQ(g->arg_slots[0].index, 0u);
        CHECK_EQ(g->arg_slots[0].offset, 0u);
        CHECK_EQ(g->arg_slots[0].size, 2u);
        CHECK_EQ(g->arg_slots[1].kind, NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE);
        CHECK_EQ(g->arg_slots[1].index, 0u);
        CHECK_EQ(g->arg_slots[1].offset, 6u);
        CHECK_EQ(g->arg_slots[1].size, 2u);
    }
    CHECK(valid_endpgm(g->isa, g->isa_bytes));
    CHECK(g->isa_bytes > 100u);
    char lerr[NULLARC_AIR_NIR_DIAG_MAX];
    lerr[0] = 0;
    nvmtl_air_nir_gfx_layout_info info;
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate(g, NULL, &info, lerr, sizeof lerr), 0);
    CHECK_EQ(info.n_buffer_slots, 1u);
    CHECK_EQ(info.vertex_input_sgpr_offset, 6u);
    CHECK_EQ(info.attr_ring_sgpr_offset, 2u);

    const char *txt = s1.text.gw.text;
    CHECK(txt != NULL);
    CHECK_EQ(s1.text.gw.text_len, strlen(txt));
    CHECK(strcmp(s1.text.entry_name, "g20d1_vertex") == 0);
    CHECK(strstr(txt, "switch i8 %") != NULL);
    CHECK(strstr(txt, "phi <4 x float> [ %") != NULL);
    CHECK(strstr(txt, "shufflevector <4 x float> %") != NULL);
    CHECK(strstr(txt, "tail call <4 x float> @air.unpack.unorm4x8.v4f32(i32 0)") != NULL);
    CHECK(strstr(txt, "getelementptr inbounds [16 x i8], ptr addrspace(2) %1") != NULL);
    /* The ctor-derived comparison and the constant-condition select are folded
     * away during specialization (no icmp / select remains in the entry). */
    CHECK(strstr(txt, "icmp ") == NULL);
    CHECK(strstr(txt, "select i1 ") == NULL);
    CHECK_EQ(count_substr(txt, " = insertvalue "), 13);
    CHECK(strstr(txt, "insertvalue <{ <4 x float>, float, <2 x float>, <2 x float>, "
                      "<2 x float>, <2 x float>, <4 x float>, float, <2 x float>, "
                      "<2 x float>, <2 x float>, <2 x float>, <4 x float> }> ") != NULL);

    uint8_t *blob = NULL;
    size_t blen = 0u, prefix = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&s1, &blob, &blen), 0);
    CHECK(blob != NULL);
    const size_t entry_len = strlen("g20d1_vertex");
    CHECK_EQ(blen, NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + s1.text.gw.text_len + g->isa_bytes);
    CHECK(memcmp(blob, NVMTL_AIR_NVSC_MAGIC, 4u) == 0);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_VERSION), NVMTL_AIR_NVSC_VERSION_LEGACY);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_STAGE), NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_NATIVE_KIND), NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID), 1u);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_ENTRY_LEN), (uint32_t)entry_len);
    CHECK_EQ(le64(blob + NVMTL_AIR_NVSC_OFF_ISA_LEN), (uint64_t)g->isa_bytes);
    CHECK_EQ(le64(blob + NVMTL_AIR_NVSC_OFF_TEXT_LEN), (uint64_t)s1.text.gw.text_len);
    CHECK(memcmp(blob + NVMTL_AIR_NVSC_HEADER_BYTES, "g20d1_vertex", entry_len) == 0);
    nvmtl_air_nvsc_compositor_t comp;
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(blob, blen, &comp), 0);
    (void)prefix;

    /* Warm compile: gateway cache hit and byte-identical serialization. */
    nvmtl_air_strict_compile_result_t w1;
    memset(&w1, 0, sizeof w1);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "g20d1_vertex", text_cache, 0, &spec1, 1u, NULL, &w1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(w1.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(w1.text.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(w1.text.gw.text_len, s1.text.gw.text_len);
    CHECK(memcmp(w1.text.gw.text, s1.text.gw.text, s1.text.gw.text_len) == 0);
    uint8_t *wblob = NULL;
    size_t wblen = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&w1, &wblob, &wblen), 0);
    CHECK(wblen == blen && memcmp(wblob, blob, blen) == 0);
    free(wblob);

    /* A different function-constant specialization changes canonical text. */
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "g20d1_vertex", text_cache, 0, &spec2, 1u, NULL, &s2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s2.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s2.graphics.stage, NULLARC_AIR_NIR_STAGE_VERTEX);
    CHECK_EQ(s2.graphics.wave_size, 32u);
    CHECK_EQ(s2.graphics.num_outputs, 13u);
    CHECK_EQ(s2.graphics.num_inputs, 1u);
    CHECK_EQ(s2.graphics.n_buffers, 1u);
    CHECK(valid_endpgm(s2.graphics.isa, s2.graphics.isa_bytes));
    CHECK(s2.text.gw.text_len > 0u);
    CHECK(memcmp(s2.text.gw.text_sha256, s1.text.gw.text_sha256, 32u) != 0);
    CHECK(strcmp(s2.text.gw.text, s1.text.gw.text) != 0);
    uint8_t *b2 = NULL;
    size_t l2 = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&s2, &b2, &l2), 0);
    CHECK(b2 != NULL && (l2 != blen || memcmp(b2, blob, blen) != 0));
    free(b2);

    /* Negative function-constant specializations fail closed. */
    nullarc_air_nir_fc_spec_t bad;
    add_spec(&bad, 0u, NULLARC_AIR_NIR_FC_TYPE_BOOL, 1u);
    nvmtl_air_strict_compile_result_t nres;
    memset(&nres, 0, sizeof nres);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "g20d1_vertex", text_cache, 0, &bad, 1u, NULL, &nres);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    CHECK(nres.status != NVMTL_AIR_GATEWAY_OK);
    CHECK(nres.graphics.isa == NULL);
    nvmtl_air_strict_compile_result_free(&nres);
    memset(&nres, 0, sizeof nres);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "g20d1_vertex", text_cache, 0, NULL, 0u, NULL, &nres);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    CHECK(nres.status != NVMTL_AIR_GATEWAY_OK);
    nvmtl_air_strict_compile_result_free(&nres);
    add_spec(&bad, 7u, NULLARC_AIR_NIR_FC_TYPE_UINT8, 1u);
    memset(&nres, 0, sizeof nres);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                              "g20d1_vertex", text_cache, 0, &bad, 1u, NULL, &nres);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    nvmtl_air_strict_compile_result_free(&nres);

    free(blob);
    nvmtl_air_strict_compile_result_free(&s1);
    nvmtl_air_strict_compile_result_free(&s2);
    nvmtl_air_strict_compile_result_free(&w1);
    nullarc_air_gateway_free(&r1);
    nullarc_air_gateway_free(&r2);
}

static void check_negative(const char *label, const uint8_t *air, size_t len,
                           int expect_guard_metadata)
{
    (void)label;
    nvmtl_air_gateway_result_t r;
    nvmtl_air_gateway_diag_t d;
    memset(&r, 0, sizeof r);
    int rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "g20d1_vertex", NULL, 0, &r, &d);
    CHECK(rc < 0);
    CHECK(r.text == NULL && r.text_len == 0u);
    if (expect_guard_metadata) {
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
        CHECK_EQ(d.guard_reason, NVMTL_AIR_GATEWAY_GUARD_METADATA);
    }
    nvmtl_air_strict_compile_result_t res;
    memset(&res, 0, sizeof res);
    rc = nvmtl_air_strict_compile_expected(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "g20d1_vertex", NULL, 0, &res);
    CHECK(rc < 0);
    CHECK(res.status < 0);
    CHECK(res.graphics.isa == NULL);
    uint8_t *blob = NULL;
    size_t blen = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&res, &blob, &blen), -1);
    CHECK(blob == NULL && blen == 0u);
    nvmtl_air_strict_compile_result_free(&res);
    nullarc_air_gateway_free(&r);
}

static void check_binding_negatives(void)
{
    uint32_t bad[1] = { 31u };
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(bad, 1u, NULL, NULL, 0), -1);
    uint32_t dup[2] = { 1u, 1u };
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(dup, 2u, NULL, NULL, 0), -1);
    uint32_t nine[9] = { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(nine, 9u, NULL, NULL, 0), -1);
    uint32_t ok[2] = { 30u, 0u };
    uint32_t compact[2] = { 0u, 0u };
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(ok, 2u, compact, NULL, 0), 0);
    CHECK_EQ(compact[0], 0u);
    CHECK_EQ(compact[1], 1u);

    const char *oob =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @shader, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 40, i32 1, "
        "!\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 16, "
        "!\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"uchar\", "
        "!\"air.arg_name\", !\"config\"}\n";
    const char *okb =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @shader, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, "
        "!\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 16, "
        "!\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"uchar\", "
        "!\"air.arg_name\", !\"config\"}\n";
    nvmtl_air_nir_gfx_binding_map bm;
    char err[160];
    err[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(oob, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   1u, 0u, 0u, &bm, err, sizeof err), 0);
    CHECK(err[0] != 0);
    err[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(okb, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   1u, 0u, 0u, &bm, err, sizeof err), 1);
    CHECK_EQ(bm.n_buffers, 1u);
    CHECK_EQ(bm.buffer_binding[0], 0u);
    err[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(okb, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   2u, 0u, 0u, &bm, err, sizeof err), 0);
}

int main(int argc, char **argv)
{
    if (argc != 10) {
        fprintf(stderr, "usage: harness ok.bc malformed_output.bc missing_position.bc "
                        "texture_input.bc oob_binding.bc malformed_switch.bc "
                        "bad_decl_linkage.bc text_cache tag\n");
        return 2;
    }
    size_t len = 0u;
    unsigned char *air = read_file(argv[1], &len);
    if (!air) return 2;
    check_positive(air, len, argv[8]);
    free(air);
    static const char *const names[6] = {
        "malformed-output", "missing-position", "texture-input",
        "oob-binding", "malformed-switch", "bad-decl-linkage",
    };
    for (int i = 0; i < 6; i++) {
        size_t nlen = 0u;
        unsigned char *neg = read_file(argv[2 + i], &nlen);
        if (!neg) return 2;
        check_negative(names[i], neg, nlen, i < 3);
        free(neg);
    }
    check_binding_negatives();
    printf("G20-D1 e2e harness %s: checks=%d failures=%d\n", argv[9], checks, failures);
    return failures != 0;
}
'''


def build_dylib(work: Path, env: dict[str, str]) -> Path:
    dylib = ROOT / "build" / "item328_native_standalone" / "libnullarc_air_nir.dylib"
    if dylib.is_file():
        return dylib
    out = work / "libnullarc_air_nir.dylib"
    build_env = dict(env)
    build_env.setdefault("MESA_DIR", str(Path.home() / "gpu/stage3-phase0/mesa-min"))
    build_env.setdefault("MESA_BUILD", str(Path(build_env["MESA_DIR"]) / "build"))
    subprocess.run(["sh", str(ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"), str(out)],
                   env=build_env, check=True)
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()

    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("NVMTL_", "DYLD_"))}
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    env["UBSAN_OPTIONS"] = "halt_on_error=1"
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []

    with tempfile.TemporaryDirectory(prefix="track-g20d1-") as directory:
        work = Path(directory)
        dylib = build_dylib(work, env)
        text_cache = work / "text"
        isa_cache = work / "isa"
        text_cache.mkdir()
        isa_cache.mkdir()
        env.update(NVMTL_AIR_NIR_DYLIB=str(dylib), NVMTL_AIR_COMPILER_FC="1",
                   NVMTL_AIR_NIR_CACHE="1", NVMTL_AIR_NIR_CACHE_DIR=str(isa_cache))

        fixtures = {
            "ok": scalable_vertex_fixture(),
            "malformed_output": scalable_vertex_fixture(mutation="malformed-output"),
            "missing_position": scalable_vertex_fixture(mutation="missing-position"),
            "texture_input": scalable_vertex_fixture(mutation="texture-input"),
            "oob_binding": scalable_vertex_fixture(mutation="oob-binding"),
            "malformed_switch": scalable_vertex_fixture(mutation="malformed-switch"),
            "bad_decl_linkage": scalable_vertex_fixture(mutation="bad-decl-linkage"),
        }
        paths = []
        for name, data in fixtures.items():
            path = work / f"{name}.bc"
            path.write_bytes(data)
            paths.append(path)

        harness_src = work / "harness.c"
        harness_src.write_text(HARNESS, encoding="utf-8")
        harness = work / "harness"
        sources = ("nvmtl_air_decode.c", "nvmtl_air_gateway.c", "nvmtl_air_nir_fc_encode.c",
                   "nvmtl_air_loader_strict.c", "nvmtl_air_strict_compile.c",
                   "nvmtl_air_nir_loader.c")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", "-Wl,-dead_strip", *sanitizer,
                        "-I", str(SRC), str(harness_src),
                        *(SRC / name for name in sources), "-o", str(harness)],
                       check=True, env=env)
        tag = "asan" if args.asan else "cpu"
        subprocess.run([str(harness), *[str(p) for p in paths], str(text_cache), tag],
                       check=True, env=env)

    print("Track G20-D1 QuartzCore compositor e2e compile checks passed"
          + (" with ASan/UBSan" if args.asan else ""))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
