#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Track G20-D2: end-to-end CPU strict compile of the QuartzCore fragment
uber-shader (fixed_frag_lpf_cpf) through GFX11 ACO and NVSC v3.

Synthetic bitcode fixtures only (no proprietary metallib bytes are stored or
read):

  * a 3-definition scalable static-init fragment module (ctor at definition 0,
    pure helper at 1, named entry fixed_frag_lpf_cpf at 2): the ctor performs
    constant-GEP byte-offset stores into a struct global (fields 0/2 and an
    i32 at offset 4) plus a direct global store derived from one function
    constant; the entry folds those loads and the ctor-derived global back to
    constants, then exercises ALLOCA + private store/load, a dynamic select,
    fneg fast, an internal helper call, insertvalue/extractvalue and a packed
    3-RT struct return with air.sampler_states metadata.  It is compiled by
    nvmtl_air_strict_compile_expected_fc through the real Mesa
    libnullarc_air_nir.dylib into valid GFX11 ACO ISA ending in s_endpgm and
    serialized as an NVSC v3 compositor container.
  * a second function-constant value folds the entry select to the constant
    arm, producing different canonical text and ISA; warm gateway/ISA cache
    recompiles are byte-identical.
  * negative fixtures: out-of-bounds constant-GEP field index in the static
    ctor, recursive helper call, helper call chain beyond the depth cap, a
    packed 9-RT struct return (>8 RTs) and unsafe metadata key, plus wrong /
    missing function-constant tables; all fail closed with no ISA or blob.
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

from test_track_g12_quartzcore_ubershader import Bitcode  # noqa: E402


# Type ids
(T_VOID, T_PTR, T_I32, T_I8, T_I1, T_F32, T_V4, T_V2,
 T_PTR2_I8, T_PTR2_I32, T_S, T_PTR2_S, T_CTOR_ELEM, T_CTOR_ARR,
 T_VOID_FN, T_HELPER_FN, T_PACK3, T_R, T_PTR0_I32, T_OPAQUE, T_SAMPLER_PTR,
 T_ENTRY_FN) = range(22)

TYPES = [
    (2,),                             # 0 void
    (25, 0),                          # 1 ptr opaque as0
    (7, 32),                          # 2 i32
    (7, 8),                           # 3 i8
    (7, 1),                           # 4 i1
    (3,),                             # 5 float
    (12, 4, 5),                       # 6 <4 x float>
    (12, 2, 5),                       # 7 <2 x float>
    (8, 3, 2),                        # 8 ptr as2 -> i8
    (8, 2, 2),                        # 9 ptr as2 -> i32
    (18, 0, 3, 3, 3, 3, 2),           # 10 S = {i8, i8, i8, i8, i32}
    (8, 10, 2),                       # 11 ptr as2 -> S
    (18, 0, 2, 1, 1),                 # 12 {i32, ptr, ptr}
    (11, 1, 12),                      # 13 [1 x {i32, ptr, ptr}]
    (21, 0, 0),                       # 14 void()
    (21, 0, 6, 6, 5),                 # 15 <4 x float>(<4 x float>, float)
    (18, 1, 6, 6, 6),                 # 16 packed3RT <{<4xf>,<4xf>,<4xf>}>
    (18, 0, 6, 3),                    # 17 R = {<4 x float>, i8}
    (8, 2, 0),                        # 18 ptr as0 -> i32
    (6, 0),                           # 19 opaque
    (8, 19, 2),                       # 20 ptr as2 -> opaque (sampler)
    (21, 0, 16, 6, 7, 20),            # 21 packed3RT(<4xf>, <2xf>, ptr as2 opaque)
]

class Body:
    def __init__(self, bc, vc, c):
        self.bc = bc; self.vc = vc; self.c = c
    def rel(self, vid): return self.vc - vid
    def rec(self, code, *ops, consume=0):
        self.bc.record(code, *ops); self.vc += consume

def fragment_e2e_fixture(mutation=None, chain_depth=0):
    bc = Bitcode()
    names = ""
    def symbol(name):
        nonlocal names
        pair = (len(names), len(name))
        names += name
        return pair

    # Build module constants first (value ids start after globals+functions = 8,
    # or more if a helper chain adds definitions).
    num_helpers = 1 if chain_depth == 0 else chain_depth
    # module values: globals 0..4, functions 5..5+num_helpers+1
    ctor_vid = 5
    helper_vids = [6 + i for i in range(num_helpers)]
    entry_vid = 6 + num_helpers
    module_value_base = entry_vid + 1  # first constant value id

    const_records = []
    const_ids = {}
    nxt = module_value_base
    def cset(tid):
        const_records.append(((1, tid), False))
    def cemit(code, *ops, name=None):
        nonlocal nxt
        const_records.append(((code,) + ops, True))
        if name is not None:
            const_ids[name] = nxt
        nxt += 1

    cset(T_I8)
    cemit(3, name="undef_i8")       # non-executable undef
    cemit(2, name="null_i8")        # zero
    cemit(4, 0, name="i8_0")
    cemit(4, 2, name="i8_1")
    cemit(4, 4, name="i8_2")
    cemit(4, 14, name="i8_7")
    cset(T_I32)
    cemit(4, 0, name="i32_0")
    cemit(4, 2, name="i32_1")
    cemit(4, 4, name="i32_2")
    cemit(4, 8, name="i32_4")
    cemit(4, 10, name="i32_5")
    cemit(4, 16, name="i32_8")
    cemit(4, 2 * 65535, name="i32_65535")
    cemit(4, 14, name="i32_7")
    cset(T_I1)
    cemit(4, 3, name="i1_true")
    cemit(4, 0, name="i1_false")
    cset(T_PTR)
    cemit(2, name="ptr_null")
    cset(T_CTOR_ELEM)
    cemit(7, const_ids["i32_65535"], ctor_vid, const_ids["ptr_null"], name="ctor_elem")
    cset(T_CTOR_ARR)
    cemit(7, const_ids["ctor_elem"], name="ctor_array")
    cset(T_S)
    cemit(2, name="null_S")
    cset(T_PTR2_I8)
    # constant GEPs into S fields 0, 1, 2 (byte offsets 0, 1, 2) and field 4 (i32, offset 4)
    i0 = const_ids["i32_0"]
    f0 = const_ids["i32_0"]; f1 = const_ids["i32_1"]; f2 = const_ids["i32_2"]
    f4 = const_ids["i32_4"]
    if mutation == "oob-gep":
        f0 = const_ids["i32_5"]  # field index 5 is out of range for 5-field S
    cemit(20, T_S, T_PTR2_S, 0, T_I32, i0, T_I32, f0, name="gep_f0")
    cemit(20, T_S, T_PTR2_S, 0, T_I32, i0, T_I32, f1, name="gep_f1")
    cemit(20, T_S, T_PTR2_S, 0, T_I32, i0, T_I32, f2, name="gep_f2")
    cset(T_PTR2_I32)
    cemit(20, T_S, T_PTR2_S, 0, T_I32, i0, T_I32, f4, name="gep_f4")
    cset(T_V4)
    one = 0x3F800000
    cemit(22, one, 0, 0, one, name="red")
    cset(T_F32)
    cemit(6, 0x3F000000, name="half_f32")   # 0.5f
    cset(T_R)
    cemit(3, name="undef_R")
    cset(T_PACK3)
    cemit(3, name="undef_pack3")
    n_out = 3
    extra_types = list(TYPES)
    if mutation == "nine-rt":
        n_out = 9
        extra_types.append((18, 1, *([6] * 9)))  # id 22: packed 9-RT
        extra_types.append((21, 0, 22, 6, 7, 20))  # id 23: entry fn type
        cset(22)
        cemit(3, name="undef_pack9")
        entry_fn_tid = 23
    else:
        entry_fn_tid = T_ENTRY_FN
    # extra constants for the helper chain: all helpers add %0 + %0
    module_value_count = nxt

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        bc.string(5, "air.fc_initializer")
        bc.string(5, "air.static_init")
        with bc.block(17):
            bc.record(1, len(extra_types))
            for trec in extra_types:
                bc.record(*trec)
        # globals: 0 g_struct, 1 g_source, 2 g_bound, 3 g_sampler, 4 global_ctors
        bc.record(7, *symbol("gstruct"), T_S, 10, const_ids["null_S"] + 1, 3, 3, 0)
        bc.record(7, *symbol("source"), T_I8, 11, const_ids["undef_i8"] + 1, 3, 1, 1,
                  0, 0, 0, 1, 0, 0, 0, 1, 0, 0)
        bc.record(7, *symbol("bound"), T_I8, 10, const_ids["null_i8"] + 1, 3, 1, 0)
        bc.record(7, *symbol("sampler_state"), T_I8, 11, const_ids["null_i8"] + 1, 3, 1, 0)
        bc.record(7, *symbol("llvm.global_ctors"), T_CTOR_ARR, 2, const_ids["ctor_array"] + 1, 2, 0, 0)
        # functions: ctor (internal, section air.static_init=2)
        bc.record(8, *symbol("initialize"), T_VOID_FN, 0, 0, 3, 0, 0, 2, *([0] * 10))
        for h in range(num_helpers):
            bc.record(8, *symbol(f"helper_fn{h}" if chain_depth else "helper_fn"),
                      T_HELPER_FN, 0, 0, 3, 0, 0, 0, *([0] * 10))
        bc.record(8, *symbol("fixed_frag_lpf_cpf"), entry_fn_tid, 0, 0, 0, 0, 0, 0, *([0] * 10))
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
            all_strings = [
                "air.arg_type_name", "float4", "float2", "sampler", "air.arg_name",
                "air.center", "air.perspective", "air.render_target",
                "air.fragment_input", "generated(9colorDv4_f)",
                "generated(14texcoordDv2_f)", "air.sampler", "air.location_index",
                "air.fragment", "air.function_constants", "uchar", "selector",
                "air.sampler_states", "air.sampler_state",
            ]
            all_strings += [f"color{i}" for i in range(n_out)]
            all_strings += ["color", "uv", "samp0"]
            if mutation == "unsafe-metadata":
                all_strings.append("air.threadgroup_position_in_grid")
            for t in all_strings:
                sid(t)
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
            bc.put(2, bc.width)
            bc.vbr(4, 5)
            bc.put(1, 1); bc.vbr(35, 8)
            bc.put(0, 1); bc.put(2, 3); bc.vbr(6, 5)
            bc.put(0, 1); bc.put(2, 3); bc.vbr(6, 5)
            bc.put(0, 1); bc.put(5, 3)
            bc.put(4, bc.width)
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
            float4_s = sid("float4"); float2_s = sid("float2"); sampler_s = sid("sampler")
            center = sid("air.center"); persp = sid("air.perspective")
            rt_key = sid("air.render_target")
            fi_key = sid("air.fragment_input")
            zero_i32 = mval(T_I32, const_ids["i32_0"])
            one_i32 = mval(T_I32, const_ids["i32_1"])
            two_i32 = mval(T_I32, const_ids["i32_2"])
            true_i1 = mval(T_I1, const_ids["i1_true"])
            out_nodes = []
            for rt in range(n_out):
                rtval = zero_i32 if rt == 0 else one_i32 if rt == 1 else two_i32 if rt == 2 else zero_i32
                out_nodes.append(mnode(rt_key, rtval, zero_i32, arg_t, float4_s,
                                       arg_n, sid(f"color{rt}")))
            in0 = mnode(zero_i32, fi_key, sid("generated(9colorDv4_f)"), center, persp,
                        arg_t, float4_s, arg_n, sid("color"))
            in1 = mnode(one_i32, fi_key, sid("generated(14texcoordDv2_f)"), center, persp,
                        arg_t, float2_s, arg_n, sid("uv"))
            samp_ops = [two_i32, sid("air.sampler"), sid("air.location_index"),
                        zero_i32, one_i32, arg_t, sampler_s, arg_n, sid("samp0")]
            if mutation == "unsafe-metadata":
                samp_ops.append(sid("air.threadgroup_position_in_grid"))
            in2 = mnode(*samp_ops)
            entry_val = mval(T_PTR, entry_vid)
            out_list = mnode(*out_nodes)
            in_list = mnode(in0, in1, in2)
            entry_md = mnode(entry_val, out_list, in_list)
            mname("air.fragment", entry_md)
            fc_node = mnode(mval(T_PTR2_I8, 1), sid("uchar"), sid("selector"),
                            zero_i32, true_i1)
            mname("air.function_constants", fc_node)
            st_val = mval(T_PTR2_I8, 3)
            st_node = mnode(sid("air.sampler_state"), st_val)
            mname("air.sampler_states", st_node)

        # ---- ctor body (definition 0, value id 5) ----
        with bc.block(12):
            ctx = Body(bc, module_value_count, const_ids)
            ctx.rec(1, 4)  # 4 blocks
            ctx.rec(20, ctx.rel(1), T_I8, 1, 0, consume=1)   # L = load i8 @source
            L = ctx.vc - 1
            ctx.rec(28, ctx.rel(L), ctx.rel(const_ids["i8_0"]), 32, consume=1)  # eq
            eq = ctx.vc - 1
            ctx.rec(28, ctx.rel(L), ctx.rel(const_ids["i8_1"]), 37, consume=1)  # ule (unsigned <=)
            sle = ctx.vc - 1
            ctx.rec(2, ctx.rel(eq), ctx.rel(sle), 11, consume=1)  # or i1
            o = ctx.vc - 1
            ctx.rec(2, ctx.rel(L), ctx.rel(const_ids["i8_1"]), 12, consume=1)  # xor i8
            x = ctx.vc - 1
            ctx.rec(5, ctx.rel(x), ctx.rel(L), ctx.rel(o), consume=1)  # select
            sel = ctx.vc - 1
            ctx.rec(11, 1, 2, ctx.rel(o))  # cbr o -> 1 / 2
            ctx.rec(2, ctx.rel(sel), ctx.rel(const_ids["i8_1"]), 0, consume=1)  # add
            tval = ctx.vc - 1
            ctx.rec(11, 3)
            ctx.rec(2, ctx.rel(sel), ctx.rel(const_ids["i8_2"]), 12, consume=1)  # xor
            fval = ctx.vc - 1
            ctx.rec(11, 3)
            ctx.rec(16, T_I8, 2 * (ctx.vc - tval), 1, 2 * (ctx.vc - fval), 2, consume=1)
            ph = ctx.vc - 1
            ctx.rec(44, ctx.rel(2), ctx.rel(ph), 1, 0)   # store i8 ph -> @bound
            # constant-GEP stores into struct global 0
            ctx.rec(44, ctx.rel(const_ids["gep_f0"]), ctx.rel(ph), 1, 0)
            ctx.rec(44, ctx.rel(const_ids["gep_f2"]), ctx.rel(const_ids["i8_7"]), 1, 0)
            ctx.rec(44, ctx.rel(const_ids["gep_f4"]), ctx.rel(const_ids["i32_5"]), 3, 0)
            ctx.rec(10)  # ret void

        # ---- helper bodies (definitions 1..num_helpers) ----
        hp0 = module_value_count      # param 0 abs value id
        hp1 = module_value_count + 1  # param 1 abs value id
        for h in range(num_helpers):
            with bc.block(12):
                ctx = Body(bc, module_value_count + 2, const_ids)
                ctx.rec(1, 1)
                if mutation == "recursive-helper" and h == 0:
                    # call self with (%0, %1) -> recurse
                    ctx.rec(34, 0, 0x8001, T_HELPER_FN, ctx.rel(helper_vids[0]),
                            ctx.rel(hp0), ctx.rel(hp1), consume=1)
                    ctx.rec(10, ctx.rel(ctx.vc - 1))
                elif chain_depth and h < num_helpers - 1:
                    ctx.rec(34, 0, 0x8001, T_HELPER_FN, ctx.rel(helper_vids[h + 1]),
                            ctx.rel(hp0), ctx.rel(hp1), consume=1)
                    ctx.rec(10, ctx.rel(ctx.vc - 1))
                else:
                    ctx.rec(2, ctx.rel(hp0), ctx.rel(hp0), 0, consume=1)  # fadd %0, %0
                    ctx.rec(10, ctx.rel(ctx.vc - 1))

        # ---- entry body (definition 1+num_helpers, value id entry_vid) ----
        ep0 = module_value_count
        with bc.block(12):
            base = module_value_count + 3  # 3 params
            ctx = Body(bc, base, const_ids)
            ctx.rec(1, 1)  # 1 block
            # alloca i32, i32 1, align 4
            ctx.rec(19, T_I32, T_I32, const_ids["i32_1"], 0x43, consume=1)
            alloca = ctx.vc - 1
            ctx.rec(44, ctx.rel(alloca), ctx.rel(const_ids["i32_7"]), 3, 0)  # store 7
            ctx.rec(20, ctx.rel(alloca), T_I32, 3, 0, consume=1)          # load i32
            ld = ctx.vc - 1
            ctx.rec(28, ctx.rel(ld), ctx.rel(const_ids["i32_8"]), 40, consume=1)  # icmp slt
            dyn = ctx.vc - 1
            # direct global load @bound (value id 2)
            ctx.rec(20, ctx.rel(2), T_I8, 1, 0, consume=1)
            bnd = ctx.vc - 1
            ctx.rec(28, ctx.rel(bnd), ctx.rel(const_ids["i8_1"]), 32, consume=1)  # eq 1
            cond = ctx.vc - 1
            # GEP + LOAD struct fields 0, 1, 2, 4
            def gep_load(field_const, load_tid, align_code, res_ptr_tid):
                nonlocal ctx
                ctx.rec(43, 3, T_S, ctx.rel(0), ctx.rel(const_ids["i32_0"]),
                        ctx.rel(const_ids[field_const]), consume=1)
                gp = ctx.vc - 1
                ctx.rec(20, ctx.rel(gp), load_tid, align_code, 0, consume=1)
                lv = ctx.vc - 1
                return lv
            l0 = gep_load("i32_0", T_I8, 0, T_PTR2_I8)
            ctx.rec(28, ctx.rel(l0), ctx.rel(const_ids["i8_1"]), 32, consume=1)
            c0 = ctx.vc - 1
            l1 = gep_load("i32_1", T_I8, 0, T_PTR2_I8)
            ctx.rec(28, ctx.rel(l1), ctx.rel(const_ids["i8_0"]), 32, consume=1)
            c1 = ctx.vc - 1
            l2 = gep_load("i32_2", T_I8, 0, T_PTR2_I8)
            ctx.rec(28, ctx.rel(l2), ctx.rel(const_ids["i8_7"]), 32, consume=1)
            c2 = ctx.vc - 1
            l4 = gep_load("i32_4", T_I32, 3, T_PTR2_I32)
            ctx.rec(28, ctx.rel(l4), ctx.rel(const_ids["i32_5"]), 32, consume=1)
            c4 = ctx.vc - 1
            # and the five i1 conditions together
            acc = cond
            for ci in (c0, c1, c2, c4):
                ctx.rec(2, ctx.rel(acc), ctx.rel(ci), 10, consume=1)  # and
                acc = ctx.vc - 1
            # dynamic select: sel_dyn = select dyn, %0, red
            ctx.rec(5, ctx.rel(ep0), ctx.rel(const_ids["red"]), ctx.rel(dyn), consume=1)
            sel_dyn = ctx.vc - 1
            # folded select: select acc, sel_dyn, red -> aliases to sel_dyn
            ctx.rec(5, ctx.rel(sel_dyn), ctx.rel(const_ids["red"]), ctx.rel(acc), consume=1)
            sel_fold = ctx.vc - 1
            # fneg fast
            ctx.rec(56, ctx.rel(sel_fold), 0, 254, consume=1)
            neg = ctx.vc - 1
            # call helper(%neg, 0.5f)
            ctx.rec(34, 0, 0x8001, T_HELPER_FN, ctx.rel(helper_vids[0]),
                    ctx.rel(neg), ctx.rel(const_ids["half_f32"]), consume=1)
            callv = ctx.vc - 1
            # insertvalue R undef, callv, 0
            ctx.rec(27, ctx.rel(const_ids["undef_R"]), ctx.rel(callv), 0, consume=1)
            ivr = ctx.vc - 1
            # extractvalue R ivr, 0
            ctx.rec(26, ctx.rel(ivr), 0, consume=1)
            exv = ctx.vc - 1
            # packed 3-RT struct
            if mutation == "nine-rt":
                agg = const_ids["undef_pack9"]
                for k in range(9):
                    ctx.rec(27, ctx.rel(agg), ctx.rel(exv if k == 0 else ep0), k, consume=1)
                    agg = ctx.vc - 1
                ctx.rec(10, ctx.rel(agg))
            else:
                ctx.rec(27, ctx.rel(const_ids["undef_pack3"]), ctx.rel(exv), 0, consume=1)
                p0 = ctx.vc - 1
                ctx.rec(27, ctx.rel(p0), ctx.rel(sel_fold), 1, consume=1)
                p1 = ctx.vc - 1
                ctx.rec(27, ctx.rel(p1), ctx.rel(neg), 2, consume=1)
                p2 = ctx.vc - 1
                ctx.rec(10, ctx.rel(p2))
    bc.strtab(names)
    return bytes(bc.data)


HARNESS = r"""#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_nir_fc_encode.h"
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
    /* Gateway cold/warm/auto on the static-init scalable compositor fragment. */
    nvmtl_air_gateway_result_t r1, r2, a1;
    nvmtl_air_gateway_diag_t d1, d2, ad1;
    memset(&r1, 0, sizeof r1); memset(&r2, 0, sizeof r2); memset(&a1, 0, sizeof a1);
    int rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                               "fixed_frag_lpf_cpf", text_cache, 0, &r1, &d1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(r1.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(r1.stage, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK(strcmp(r1.entry_name, "fixed_frag_lpf_cpf") == 0);
    CHECK(r1.text != NULL);
    CHECK_EQ(r1.text_len, strlen(NVMTL_AIR_NVSC_STATIC_INIT) + 1u);
    CHECK(strncmp(r1.text, NVMTL_AIR_NVSC_STATIC_INIT, strlen(NVMTL_AIR_NVSC_STATIC_INIT)) == 0);
    CHECK(nvmtl_air_nvsc_has_static_init(r1.text, r1.text_len));
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                           "fixed_frag_lpf_cpf", text_cache, 0, &r2, &d2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(r2.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(r2.text_len, r1.text_len);
    CHECK(memcmp(r2.text, r1.text, r1.text_len) == 0);
    CHECK(memcmp(r2.text_sha256, r1.text_sha256, 32u) == 0);

    rc = nullarc_air_gateway_bytes_to_text_auto(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                "fixed_frag_lpf_cpf", NULL, 0, &a1, &ad1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(a1.stage, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK(strcmp(a1.entry_name, "fixed_frag_lpf_cpf") == 0);
    CHECK_EQ(a1.text_len, r1.text_len);
    CHECK(memcmp(a1.text, r1.text, r1.text_len) == 0);
    nullarc_air_gateway_free(&a1);

    /* Missing entry and wrong stage fail closed. */
    nvmtl_air_gateway_result_t miss;
    nvmtl_air_gateway_diag_t md;
    memset(&miss, 0, sizeof miss);
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                           "missing_entry", NULL, 0, &miss, &md);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(md.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
    CHECK(miss.text == NULL && miss.text_len == 0u);
    nullarc_air_gateway_free(&miss);
    memset(&miss, 0, sizeof miss);
    rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "fixed_frag_lpf_cpf", NULL, 0, &miss, &md);
    CHECK(rc < 0);
    CHECK(miss.text == NULL);
    nullarc_air_gateway_free(&miss);

    /* Strict compile: FC selector=1 -> helper call, ALLOCA, EXTRACTVALUE, fneg,
     * packed 3-RT return, NVSC v3 compositor container. */
    nullarc_air_nir_fc_spec_t spec1, spec0;
    add_spec(&spec1, 0u, NULLARC_AIR_NIR_FC_TYPE_UINT8, 1u);
    add_spec(&spec0, 0u, NULLARC_AIR_NIR_FC_TYPE_UINT8, 0u);
    nvmtl_air_strict_compile_result_t s1, s2;
    memset(&s1, 0, sizeof s1);
    memset(&s2, 0, sizeof s2);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              &spec1, 1u, NULL, &s1);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s1.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s1.native_status, 0);
    CHECK_EQ(s1.native_kind, NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
    CHECK(s1.native_error[0] == 0);
    const nullarc_air_nir_graphics_result_t *g = &s1.graphics;
    CHECK_EQ(g->stage, NULLARC_AIR_NIR_STAGE_FRAGMENT);
    CHECK_EQ(g->wave_size, 32u);
    CHECK_EQ(g->num_outputs, 3u);
    CHECK_EQ(g->num_inputs, 2u);
    CHECK_EQ(g->n_buffers, 0u);
    CHECK_EQ(g->n_scalars, 0u);
    CHECK_EQ(g->n_textures, 0u);
    CHECK_EQ(g->n_samplers, 1u);
    CHECK_EQ(g->has_textures, 1u);
    CHECK_EQ(g->has_discard, 0u);
    CHECK_EQ(g->desc_table_sgpr_offset, 0u);
    CHECK_EQ(g->user_sgprs, 2u);
    CHECK_EQ(g->spi_shader_col_format, 0x444u);
    CHECK_EQ(g->cb_shader_mask, 0xfffu);
    CHECK(valid_endpgm(g->isa, g->isa_bytes));
    CHECK(g->isa_bytes > 100u);
    char lerr[NULLARC_AIR_NIR_DIAG_MAX];
    lerr[0] = 0;
    nvmtl_air_nir_gfx_layout_info info;
    memset(&info, 0, sizeof info);
    CHECK_EQ(nvmtl_air_nir_gfx_layout_validate(g, NULL, &info, lerr, sizeof lerr), 0);
    CHECK_EQ(info.n_buffer_slots, 0u);

    const char *txt = s1.text.gw.text;
    CHECK(txt != NULL);
    CHECK_EQ(s1.text.gw.text_len, strlen(txt));
    CHECK(strcmp(s1.text.entry_name, "fixed_frag_lpf_cpf") == 0);
    CHECK(nvmtl_air_nvsc_is_quartzcore_compositor(txt, s1.text.gw.text_len));
    CHECK(strstr(txt, "define internal <4 x float> @helper_fn(<4 x float> %0, float %1)") != NULL);
    CHECK(strstr(txt, "  %3 = alloca i32, i32 1, align 4\n") != NULL);
    CHECK(strstr(txt, "  store i32 7, ptr %3, align 4\n") != NULL);
    CHECK(strstr(txt, "  %4 = load i32, ptr %3, align 4\n") != NULL);
    CHECK(strstr(txt, "  %5 = icmp slt i32 %4, 8\n") != NULL);
    CHECK(strstr(txt, "  %6 = select i1 %5, <4 x float> %0, <4 x float> <float 0x3F800000") != NULL);
    CHECK(strstr(txt, "  %7 = fneg fast <4 x float> %6\n") != NULL);
    CHECK(strstr(txt, "  %8 = tail call <4 x float> @helper_fn(<4 x float> %7, float 0x3F000000)\n") != NULL);
    CHECK(strstr(txt, "  %9 = insertvalue { <4 x float>, i8 } undef, <4 x float> %8, i32 0\n") != NULL);
    CHECK(strstr(txt, "  %10 = extractvalue { <4 x float>, i8 } %9, i32 0\n") != NULL);
    CHECK_EQ(count_substr(txt, " = insertvalue <{ <4 x float>, <4 x float>, <4 x float> }> "), 3);
    CHECK(strstr(txt, "ret <{ <4 x float>, <4 x float>, <4 x float> }> %13\n") != NULL);
    CHECK(strstr(txt, "!\"air.sampler\", !\"air.location_index\", i32 0, i32 1, "
                      "!\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"samp0\"") != NULL);
    /* The static ctor's constant-GEP byte stores and the entry's GEP/global
     * loads folded away: no globals, no GEP, no folded icmp remains. */
    CHECK(strstr(txt, "@g") == NULL);
    CHECK(strstr(txt, "getelementptr") == NULL);
    CHECK(strstr(txt, "icmp eq ") == NULL);
    CHECK(strstr(txt, "define <{ <4 x float>, <4 x float>, <4 x float> }> @fixed_frag_lpf_cpf(") != NULL);

    uint8_t *blob = NULL;
    size_t blen = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&s1, &blob, &blen), 0);
    CHECK(blob != NULL);
    const size_t entry_len = strlen("fixed_frag_lpf_cpf");
    CHECK_EQ(blen, NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + s1.text.gw.text_len +
                   g->isa_bytes + NVMTL_AIR_NVSC_COMPOSITOR_EXT_BYTES);
    CHECK(memcmp(blob, NVMTL_AIR_NVSC_MAGIC, 4u) == 0);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_VERSION), NVMTL_AIR_NVSC_VERSION_COMPOSITOR);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_STAGE), NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_NATIVE_KIND), NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID), 1u);
    CHECK_EQ(le32(blob + NVMTL_AIR_NVSC_OFF_ENTRY_LEN), (uint32_t)entry_len);
    CHECK_EQ(le64(blob + NVMTL_AIR_NVSC_OFF_ISA_LEN), (uint64_t)g->isa_bytes);
    CHECK_EQ(le64(blob + NVMTL_AIR_NVSC_OFF_TEXT_LEN), (uint64_t)s1.text.gw.text_len);
    CHECK(memcmp(blob + NVMTL_AIR_NVSC_HEADER_BYTES, "fixed_frag_lpf_cpf", entry_len) == 0);
    nvmtl_air_nvsc_compositor_t comp;
    memset(&comp, 0, sizeof comp);
    CHECK_EQ(nvmtl_air_nvsc_parse_compositor_ext(blob, blen, &comp), 1);
    CHECK_EQ(comp.color_attachment_count, 3u);
    CHECK_EQ(comp.color_attachment_formats, 0x444u);
    CHECK_EQ(comp.color_attachment_write_mask, 0xfffu);
    CHECK_EQ(comp.texture_count, 0u);
    CHECK_EQ(comp.texture_binding_mask, 0u);
    CHECK_EQ(comp.sampler_count, 1u);
    CHECK_EQ(comp.sampler_binding_mask, 1u);
    CHECK_EQ(comp.flags, NVMTL_AIR_NVSC_COMP_FLAG_MULTI_RT | NVMTL_AIR_NVSC_COMP_FLAG_TEXTURED);
    CHECK_EQ(comp.blend_compat_flags, NVMTL_AIR_NVSC_COMP_BLEND_FLAG_NO_BLEND_REQUIRED |
                                      NVMTL_AIR_NVSC_COMP_BLEND_FLAG_ALPHA_BLEND_OK);
    CHECK_EQ(comp.write_mask_compat_flags, NVMTL_AIR_NVSC_COMP_MASK_FLAG_ALL_FULL);

    /* Warm compile: gateway cache hit and byte-identical serialization. */
    nvmtl_air_strict_compile_result_t w1;
    memset(&w1, 0, sizeof w1);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              &spec1, 1u, NULL, &w1);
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

    /* A different FC value folds the entry select to the constant red arm,
     * changing canonical text and the compiled ISA. */
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              &spec0, 1u, NULL, &s2);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s2.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(s2.graphics.stage, NULLARC_AIR_NIR_STAGE_FRAGMENT);
    CHECK_EQ(s2.graphics.wave_size, 32u);
    CHECK_EQ(s2.graphics.num_outputs, 3u);
    CHECK_EQ(s2.graphics.n_samplers, 1u);
    CHECK(valid_endpgm(s2.graphics.isa, s2.graphics.isa_bytes));
    CHECK(memcmp(s2.text.gw.text_sha256, s1.text.gw.text_sha256, 32u) != 0);
    CHECK(strcmp(s2.text.gw.text, s1.text.gw.text) != 0);
    CHECK(strstr(s2.text.gw.text, "  %4 = fneg fast <4 x float> <float 0x3F800000") != NULL);
    CHECK(strstr(s2.text.gw.text, "icmp slt") == NULL);
    uint8_t *b2 = NULL;
    size_t l2 = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&s2, &b2, &l2), 0);
    CHECK(b2 != NULL && (l2 != blen || memcmp(b2, blob, blen) != 0));
    free(b2);

    /* Negative function-constant specializations fail closed. */
    nullarc_air_nir_fc_spec_t bad;
    nvmtl_air_strict_compile_result_t nres;
    memset(&nres, 0, sizeof nres);
    add_spec(&bad, 0u, NULLARC_AIR_NIR_FC_TYPE_BOOL, 1u);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              &bad, 1u, NULL, &nres);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    CHECK(nres.status != NVMTL_AIR_GATEWAY_OK);
    CHECK(nres.graphics.isa == NULL);
    nvmtl_air_strict_compile_result_free(&nres);
    memset(&nres, 0, sizeof nres);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              NULL, 0u, NULL, &nres);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    CHECK(nres.status != NVMTL_AIR_GATEWAY_OK);
    nvmtl_air_strict_compile_result_free(&nres);
    memset(&nres, 0, sizeof nres);
    add_spec(&bad, 3u, NULLARC_AIR_NIR_FC_TYPE_UINT8, 1u);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", text_cache, 0,
                                              &bad, 1u, NULL, &nres);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    nvmtl_air_strict_compile_result_free(&nres);

    free(blob);
    nvmtl_air_strict_compile_result_free(&s1);
    nvmtl_air_strict_compile_result_free(&s2);
    nvmtl_air_strict_compile_result_free(&w1);
    nullarc_air_gateway_free(&r1);
    nullarc_air_gateway_free(&r2);
}

static void check_negative(const uint8_t *air, size_t len, int expect_decode_fail,
                           uint32_t expect_guard_reason)
{
    nvmtl_air_gateway_result_t r;
    nvmtl_air_gateway_diag_t d;
    memset(&r, 0, sizeof r);
    memset(&d, 0, sizeof d);
    int rc = nullarc_air_gateway_bytes_to_text(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                               "fixed_frag_lpf_cpf", NULL, 0, &r, &d);
    CHECK(rc < 0);
    CHECK(r.text == NULL && r.text_len == 0u);
    if (expect_decode_fail) {
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
        CHECK(d.decode_status < 0);
    } else {
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
        CHECK_EQ(d.decode_status, 0);
        CHECK_EQ(d.guard_reason, expect_guard_reason);
    }
    nvmtl_air_strict_compile_result_t res;
    memset(&res, 0, sizeof res);
    nullarc_air_nir_fc_spec_t spec;
    add_spec(&spec, 0u, NULLARC_AIR_NIR_FC_TYPE_UINT8, 1u);
    rc = nvmtl_air_strict_compile_expected_fc(air, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                              "fixed_frag_lpf_cpf", NULL, 0,
                                              &spec, 1u, NULL, &res);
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

int main(int argc, char **argv)
{
    if (argc != 9) {
        fprintf(stderr, "usage: harness ok.bc oob_gep.bc recursive_helper.bc chain10.bc "
                        "nine_rt.bc unsafe_metadata.bc text_cache tag\n");
        return 2;
    }
    size_t len = 0u;
    unsigned char *air = read_file(argv[1], &len);
    if (!air) return 2;
    check_positive(air, len, argv[7]);
    free(air);
    static const int expect_decode[5] = { 1, 0, 0, 0, 0 };
    static const uint32_t expect_reason[5] = {
        0u, NVMTL_AIR_GATEWAY_GUARD_FUNCTION, NVMTL_AIR_GATEWAY_GUARD_FUNCTION,
        NVMTL_AIR_GATEWAY_GUARD_METADATA, NVMTL_AIR_GATEWAY_GUARD_METADATA,
    };
    for (int i = 0; i < 5; i++) {
        size_t nlen = 0u;
        unsigned char *neg = read_file(argv[2 + i], &nlen);
        if (!neg) return 2;
        check_negative(neg, nlen, expect_decode[i], expect_reason[i]);
        free(neg);
    }
    printf("G20-D2 e2e harness %s: checks=%d failures=%d\n", argv[8], checks, failures);
    return failures != 0;
}
"""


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

    with tempfile.TemporaryDirectory(prefix="track-g20d2-") as directory:
        work = Path(directory)
        dylib = build_dylib(work, env)
        text_cache = work / "text"
        isa_cache = work / "isa"
        text_cache.mkdir()
        isa_cache.mkdir()
        env.update(NVMTL_AIR_NIR_DYLIB=str(dylib), NVMTL_AIR_COMPILER_FC="1",
                   NVMTL_AIR_NIR_CACHE="1", NVMTL_AIR_NIR_CACHE_DIR=str(isa_cache))

        fixtures = {
            "ok": fragment_e2e_fixture(),
            "oob_gep": fragment_e2e_fixture(mutation="oob-gep"),
            "recursive_helper": fragment_e2e_fixture(mutation="recursive-helper"),
            "chain10": fragment_e2e_fixture(chain_depth=10),
            "nine_rt": fragment_e2e_fixture(mutation="nine-rt"),
            "unsafe_metadata": fragment_e2e_fixture(mutation="unsafe-metadata"),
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

    print("Track G20-D2 QuartzCore fragment e2e compile checks passed"
          + (" with ASan/UBSan" if args.asan else ""))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
