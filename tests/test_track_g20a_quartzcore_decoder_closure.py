#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only Track G20-A regression coverage for full QuartzCore AIR decoder
closure: scalable constant/CFG/call/cast/opcode support plus fail-closed
negative paths. All fixtures are synthetic hand-authored bitcode; no
proprietary bytes are stored or read."""

from __future__ import annotations

import argparse
import inspect
import os
from pathlib import Path
import subprocess
import tempfile

from test_track_g12_quartzcore_ubershader import Bitcode, Metadata, fragment

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src/nmplugin"

FLOAT_VECTOR = 1
VERTEX_VBO = 8
CMP_SELECT_GEP_PHI = 256
TEX_CALL = 512
STATIC_INIT = 2048
SCALABLE_CFG = 4096
SCALABLE_KERNEL = FLOAT_VECTOR | CMP_SELECT_GEP_PHI | SCALABLE_CFG
G20_FLAGS = (FLOAT_VECTOR | VERTEX_VBO | CMP_SELECT_GEP_PHI |
             STATIC_INIT | SCALABLE_CFG)  # 6409
LEGACY_VERTEX = FLOAT_VECTOR | VERTEX_VBO | CMP_SELECT_GEP_PHI


class FnCtx:
    def __init__(self, bc, vc, const_ids, param_ids):
        self.bc = bc
        self.vc = vc
        self.c = const_ids
        self.p = param_ids

    def rel(self, value_id):
        return self.vc - value_id

    def rec(self, code, *ops, consume=0):
        self.bc.record(code, *ops)
        self.vc += consume


def encode_kernel(types, consts, body, *, name="kernel", fn_type_id=2,
                  param_types=(1,), ret_type=2, stage="air.kernel",
                  decls=(), extra_defs=(), groups=(), lists=(),
                  md_builder=None, md_index_consts=None):
    """Emit a minimal kernel/vertex/fragment module with one main definition
    at module value id 0, optional declarations at ids 1..len(decls), then
    module constants, then the entry body. Returns bytes."""
    bc = Bitcode()
    names = ""

    def symbol(value):
        nonlocal names
        pair = (len(names), len(value))
        names += value
        return pair

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        for gi, gops in enumerate(groups):
            if gi == 0:
                pass
        if groups:
            with bc.block(10):
                for gi, ops in enumerate(groups):
                    bc.record(3, gi + 1, *ops)
        if lists:
            with bc.block(9):
                for gids in lists:
                    bc.record(2, *gids)
        with bc.block(17):
            bc.record(1, len(types))
            for trec in types:
                bc.record(*trec)
        bc.record(8, *symbol(name), fn_type_id, *([0] * 16))
        for decl in decls:
            dname, dtype, dattr = decl
            bc.record(8, *symbol(dname), dtype, 0, 1, 0, dattr, *([0] * 11))
        for edef in extra_defs:
            ename, etype, ecc, elink = edef[0], edef[1], edef[2], edef[3]
            bc.record(8, *symbol(ename), etype, ecc, 0, elink, *([0] * 13))
        const_ids = []
        const_value_base = 1 + len(decls) + len(extra_defs)
        with bc.block(11):
            nxt = const_value_base
            for rec in consts:
                if rec[0] == 1:
                    bc.record(*rec)
                else:
                    bc.record(*rec)
                    const_ids.append(nxt)
                    nxt += 1
        module_value_count = nxt
        with bc.block(15):
            md = Metadata(bc)
            if md_builder is not None:
                md_builder(bc, md, const_ids)
            else:
                fn_md = md.value(fn_type_id, 0)
                idx_md = []
                for pi in range(len(param_types)):
                    cid = md_index_consts[pi]
                    idx_md.append(md.value(2, cid))
                inputs = []
                for pi, imd in enumerate(idx_md):
                    inputs.append(md.node(imd, md.string("air.arg_type_name"),
                                          md.string("uint"), md.string("air.arg_name"),
                                          md.string("a%d" % pi)))
                outputs = md.node() if stage != "air.vertex" else md.node(md.string("air.position"))
                md.named(stage, md.node(fn_md, outputs, md.node(*inputs)))
        with bc.block(12):
            param_ids = list(range(module_value_count,
                                   module_value_count + len(param_types)))
            ctx = FnCtx(bc, module_value_count + len(param_types),
                        const_ids, param_ids)
            body(ctx)
        for edef in extra_defs:
            etype = types[edef[1]]
            eparams = list(etype[3:])
            with bc.block(12):
                param_ids = list(range(module_value_count,
                                       module_value_count + len(eparams)))
                ctx = FnCtx(bc, module_value_count + len(eparams),
                            const_ids, param_ids)
                edef[4](ctx)
    bc.strtab(names)
    return bytes(bc.data)


def const_specs(specs):
    """Build constant records and return (records, value-id map) helpers."""
    return specs


def check_dump(mod, lines):
    return True


def static_cmp_fragment() -> bytes:
    """Static-init constructor containing an ICMP_NE predicate instruction."""
    old = """        with bc.block(12):
            bc.record(1, 1)
            bc.record(20, 19, 3, 1, 0)
            bc.record(44, 20 - 1, 1, 1, 0)
            bc.record(10)"""
    new = """        with bc.block(12):
            bc.record(1, 1)
            bc.record(20, 19, 3, 1, 0)
            bc.record(28, 1, 14, 33)
            bc.record(44, 20, 2, 1, 0)
            bc.record(10)"""
    return mutate_fragment(old, new)


def static_orxor_fragment() -> bytes:
    """Static-init constructor with OR and XOR i8 BINOPs."""
    old = """        with bc.block(12):
            bc.record(1, 1)
            bc.record(20, 19, 3, 1, 0)
            bc.record(44, 20 - 1, 1, 1, 0)
            bc.record(10)"""
    new = """        with bc.block(12):
            bc.record(1, 1)
            bc.record(20, 19, 3, 1, 0)
            bc.record(2, 1, 13, 11)
            bc.record(2, 1, 13, 12)
            bc.record(44, 21, 3, 1, 0)
            bc.record(10)"""
    return mutate_fragment(old, new)


def static_phi60_fragment() -> bytes:
    """Static-init fragment entry with a 60-arm (121-operand) PHI in a
    62-block CFG reached through a scalable switch terminator."""
    old = """        with bc.block(12):
            bc.record(1, 71)
            for block in range(64):
                bc.record(11, block + 1)
            bc.record(20, 21 - 1, 3, 1, 0)  # Value 21: load bound.
            bc.record(3, 1, 4, 0)          # Value 22: trunc i8 to i1.
            bc.record(12, 3, 2, 65, 7, 66, 8, 66)
            bc.record(11, 67)  # Block 65, default.
            bc.record(11, 67)  # Block 66, both cases.
            bc.record(16, 6, 2 * (23 - 16), 65, 2 * (23 - 17), 66)
            bc.record(11, 68, 69, 24 - 22)  # Block 67: fold the i1 branch.
            bc.record(11, 70)  # Block 68, selected switch color.
            bc.record(11, 70)  # Block 69, blue.
            bc.record(16, 6, 2 * (24 - 23), 68, 2 * (24 - 18), 69)
            bc.record(10, 1)"""
    new = """        with bc.block(12):
            with bc.block(11):
                bc.record(1, 3)
                for _i in range(60):
                    bc.record(4, 2 * _i)
            bc.record(1, 62)
            sw = [3, 60, 1]
            for _i in range(60):
                sw.extend((21 + _i, 1 + _i))
            bc.record(12, *sw)
            for _b in range(1, 61):
                bc.record(11, 61)
            phi = [6]
            for _b in range(1, 61):
                phi.extend((2 * (81 - 16), _b))
            bc.record(16, *phi)
            bc.record(10, 1)"""
    return mutate_fragment(old, new)



TINY_TYPES = [
    (2,),          # 0: void
    (25, 0),       # 1: ptr
    (7, 32),       # 2: i32
    (7, 1),        # 3: i1
    (21, 0, 2, 2), # 4: i32 (i32)
]
TINY_CONSTS = [(1, 2), (4, 0), (1, 3), (4, 3)]  # i32 0 (id1), i1 true (id2)


def tiny_kernel(body, *, name="kernel", types=None, consts=None,
                fn_type_id=4, param_types=(2,), ret_type=2,
                md_index_consts=(1,), **kwargs):
    if types is None:
        types = TINY_TYPES
    if consts is None:
        consts = TINY_CONSTS
    return encode_kernel(types, consts, body, name=name, fn_type_id=fn_type_id,
                         param_types=param_types, ret_type=ret_type,
                         md_index_consts=list(md_index_consts), **kwargs)


def unop_kernel(mutation=None):
    types = [
        (2,), (25, 0), (7, 32), (3,), (12, 2, 3),
        (21, 0, 2, 2),  # 5: i32 (i32)
    ]
    consts = [
        (1, 2), (4, 0),                 # value 1: i32 0
        (1, 3), (6, 0x3F800000),        # value 2: f32 1.0
        (1, 4), (22, 0x3F800000, 0x40000000),  # value 3: <2 x float>
    ]

    def body(ctx):
        ctx.rec(1, 1)
        opcode = 0 if mutation != "opcode" else 1
        lhs = ctx.c[1] if mutation != "nonfp" else ctx.c[0]
        ctx.rec(56, ctx.rel(lhs), opcode, 254, consume=1)
        ctx.rec(56, ctx.rel(ctx.c[2]), 0, 254, consume=1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return encode_kernel(types, consts, body, fn_type_id=5,
                         param_types=(2,), ret_type=2, md_index_consts=[1])


def alloca_kernel(mutation=None):
    types = [
        (2,), (25, 0), (7, 32), (8, 2, 0),
        (21, 0, 2, 2),  # 4: i32 (i32)
    ]
    consts = [(1, 2), (4, 0), (4, 2)]  # value1 i32 0, value2 i32 1
    instty = 2 if mutation != "badtype" else 99
    size_abs = 2 if mutation != "size-oob" else 99
    if mutation == "addrspace":
        rec_ops = (instty, 2, size_abs, 67, 1)
    else:
        rec_ops = (instty, 2, size_abs, 67)

    def body(ctx):
        ctx.rec(1, 1)
        ctx.rec(19, *rec_ops, consume=1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return encode_kernel(types, consts, body, fn_type_id=4,
                         param_types=(2,), ret_type=2, md_index_consts=[1])


def f16_kernel():
    types = [
        (2,), (25, 0), (7, 32), (3,), (10,), (7, 16),
        (12, 2, 4), (21, 0, 2, 2),
    ]
    consts = [
        (1, 3), (6, 0x3F800000),              # value1: f32 1.0
        (1, 4), (6, 0x3C00),                  # value2: f16 1.0
        (1, 4), (6, 0),                       # value3: f16 0.0
        (1, 6), (22, 0x3C00, 0x3C00),         # value4: <2 x half> 1.0
        (1, 2), (4, 0),                       # value5: i32 0
    ]

    def body(ctx):
        ctx.rec(1, 1)
        ctx.rec(2, ctx.rel(ctx.c[1]), ctx.rel(ctx.c[1]), 0, 254, consume=1)
        ctx.rec(2, ctx.rel(ctx.c[1]), ctx.rel(ctx.c[1]), 2, 254, consume=1)
        ctx.rec(2, ctx.rel(ctx.c[3]), ctx.rel(ctx.c[3]), 0, 254, consume=1)
        ctx.rec(3, ctx.rel(ctx.c[0]), 4, 7, consume=1)   # fptrunc f32 -> f16
        ctx.rec(3, ctx.rel(ctx.c[1]), 3, 8, consume=1)   # fpext f16 -> f32
        ctx.rec(3, ctx.rel(ctx.c[1]), 5, 11, consume=1)  # bitcast f16 -> i16
        ctx.rec(10, ctx.rel(ctx.c[4]))
    return encode_kernel(types, consts, body, fn_type_id=7,
                         param_types=(2,), ret_type=2, md_index_consts=[5])


def wide_gep_kernel(mutation=None):
    types = [
        (2,), (25, 0), (7, 32),          # 0 void, 1 ptr, 2 i32
        (11, 2, 2), (11, 2, 3), (11, 2, 4), (11, 2, 5),
        (11, 2, 6), (11, 2, 7),          # 3..8: nested arrays depth 6
        (8, 8, 1), (8, 2, 1),            # 9: ptr1 arr6, 10: ptr1 i32
        (21, 0, 2, 9),                   # 11: i32 (ptr1 arr6)
    ]
    consts = [(1, 2), (4, 0)]            # value1: i32 0

    def body(ctx):
        ctx.rec(1, 1)
        nidx = 65 if mutation == "too-wide" else 7
        ops = [1, 8, ctx.rel(ctx.p[0])]
        for _ in range(nidx):
            ops.append(ctx.rel(ctx.c[0]))
        ctx.rec(43, *ops, consume=1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return encode_kernel(types, consts, body, fn_type_id=11,
                         param_types=(9,), ret_type=2, md_index_consts=[1])


def attr_call_kernel(decl_name="air.attr_fn", *, attrs_id=1, mutation=None):
    types = [
        (2,), (25, 0), (7, 32),
        (21, 0, 2, 2, 2, 2, 2),                 # 3: i32 (4 x i32)
        (21, 0, 2, 2, 2, 2, 2, 2, 2, 2, 2),     # 4: i32 (8 x i32)
        (21, 0, 2, 2),                          # 5: i32 (i32)
    ]
    # Unknown string attribute group: tag 3 (string), key "x\0".
    groups = [(0xFFFFFFFF, 3, ord("x"), 0)]
    lists = [(1,)]
    consts = [(1, 2), (4, 0)]  # value3 (after 2 decls): i32 0
    decls = [(decl_name, 3, 1), ("llvm.big_fn", 4, 0)]

    def body(ctx):
        ctx.rec(1, 1)
        if mutation == "nonfmf-count8":
            ops = [attrs_id, 0x8000, 3, ctx.rel(1), ctx.rel(ctx.c[0]),
                   ctx.rel(ctx.c[0]), ctx.rel(ctx.c[0]), ctx.rel(ctx.c[0])]
            ctx.rec(34, *ops, consume=1)
        else:
            # FMF operand inserts before fnty; 4 args => count 9.
            ops = [attrs_id, 0x8000 | 0x20000 | 0x1, 254, 3, ctx.rel(1),
                   ctx.rel(ctx.c[0]), ctx.rel(ctx.c[0]),
                   ctx.rel(ctx.c[0]), ctx.rel(ctx.c[0])]
            ctx.rec(34, *ops, consume=1)
            # 8 args => count 13; must not be routed to texture path.
            ops = [attrs_id, 0x8000 | 0x20000 | 0x1, 254, 4, ctx.rel(2)]
            for _ in range(8):
                ops.append(ctx.rel(ctx.c[0]))
            ctx.rec(34, *ops, consume=1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return encode_kernel(types, consts, body, fn_type_id=5,
                         param_types=(2,), ret_type=2, decls=decls,
                         groups=groups, lists=lists,
                         md_index_consts=[3])


def fastcc_kernel():
    types = [
        (2,), (25, 0), (7, 32),
        (21, 0, 2, 2),  # 3: i32 (i32)
    ]
    consts = [(1, 2), (4, 0)]  # value2 (after defs 0 and 1): i32 0

    def entry(ctx):
        ctx.rec(1, 1)
        # fastcc + tail, no attrs, 1 arg.
        ctx.rec(34, 0, 0x8000 | 0x10 | 0x1, 3, ctx.rel(1),
                ctx.rel(ctx.c[0]), consume=1)
        ctx.rec(10, ctx.rel(ctx.c[0]))

    def helper(ctx):
        ctx.rec(1, 1)
        ctx.rec(10, ctx.rel(ctx.p[0]))

    return encode_kernel(types, consts, entry, fn_type_id=3,
                         param_types=(2,), ret_type=2,
                         extra_defs=[("helper", 3, 8, 3, helper)],
                         md_index_consts=[2])


def local_const_array_kernel():
    types = [
        (2,), (25, 0), (7, 32),
        (11, 16, 2),      # 3: [16 x i32]
        (21, 0, 2, 2),    # 4: i32 (i32)
    ]
    consts = [(1, 2), (4, 0)]  # value1: i32 0

    def body(ctx):
        ctx.rec(1, 1)
        with ctx.bc.block(11):
            ctx.rec(1, 3)      # SETTYPE [16 x i32]
            ctx.rec(3, consume=1)  # UNDEF local constant
            ctx.rec(1, 2)      # SETTYPE i32
            for _ in range(300):
                ctx.rec(4, 0, consume=1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return encode_kernel(types, consts, body, fn_type_id=4,
                         param_types=(2,), ret_type=2, md_index_consts=[1])


def long_name_kernel():
    name = "f_" + ("A" * 238)

    def body(ctx):
        ctx.rec(1, 1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return tiny_kernel(body, name=name)


def cyclic_kernel(mutation=None):
    types = TINY_TYPES
    consts = TINY_CONSTS

    def body(ctx):
        blocks = 4
        ctx.rec(1, blocks)
        if mutation == "oob":
            ctx.rec(11, 9)
        else:
            ctx.rec(11, 1)
        ctx.rec(11, 2, 3, ctx.rel(ctx.c[1]))  # CBR: true=2, false=3
        ctx.rec(11, 1)                         # back edge to block 1
        if mutation == "missing-return":
            return
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return tiny_kernel(body)


def phi_kernel(mutation=None):
    types = TINY_TYPES
    consts = TINY_CONSTS

    def body(ctx):
        ctx.rec(1, 4)
        ctx.rec(11, 1, 2, ctx.rel(ctx.c[1]))  # block0 CBR 1/2
        ctx.rec(11, 3)
        ctx.rec(11, 3)
        if mutation == "too-many-arms":
            ops = [2]
            for i in range(17):
                ops.extend((2 * (ctx.vc - ctx.c[0]), 1 + (i % 3)))
            ctx.rec(16, *ops, consume=1)
        elif mutation == "odd-count":
            ctx.rec(16, 2, 2 * (ctx.vc - ctx.c[0]), 1, 254, consume=1)
        elif mutation == "oob-block":
            ctx.rec(16, 2, 2 * (ctx.vc - ctx.c[0]), 1,
                    2 * (ctx.vc - ctx.c[0]), 99, consume=1)
        else:
            ctx.rec(16, 2, 2 * (ctx.vc - ctx.c[0]), 1,
                    2 * (ctx.vc - ctx.c[0]), 2, consume=1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return tiny_kernel(body)


def overflow_kernel(nfuncs=2, insts=2100):
    types = [
        (2,), (25, 0), (7, 32),
        (21, 0, 2, 2),
    ]
    consts = [(1, 2), (4, 0)]

    def make_body():
        def body(ctx):
            ctx.rec(1, 1)
            for k in range(insts):
                rel = ctx.rel(ctx.p[0])
                ctx.rec(2, rel, rel, 10, consume=1)
            ctx.rec(10, ctx.rel(ctx.c[0]))
        return body

    extra = [("f%d" % i, 3, 0, 0, make_body()) for i in range(1, nfuncs)]
    return encode_kernel(types, consts, make_body(), fn_type_id=3,
                         param_types=(2,), ret_type=2, extra_defs=extra,
                         md_index_consts=[nfuncs])


def many_const_kernel(nconst):
    types = [
        (2,), (25, 0), (7, 32),
        (21, 0, 2, 2),
    ]
    consts = [(1, 2)]
    consts.extend((4, 0) for _ in range(nconst))

    def body(ctx):
        ctx.rec(1, 1)
        ctx.rec(10, ctx.rel(ctx.c[0]))
    return encode_kernel(types, consts, body, fn_type_id=3,
                         param_types=(2,), ret_type=2, md_index_consts=[1])


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 7);
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    const long length = ftell(f);
    CHECK(length > 0);
    CHECK(fseek(f, 0, SEEK_SET) == 0);
    uint8_t *data = malloc((size_t)length);
    CHECK(data);
    CHECK(fread(data, 1, (size_t)length, f) == (size_t)length);
    CHECK(fclose(f) == 0);
    const uint32_t flags = (uint32_t)strtoul(argv[2], NULL, 10);
    const int expected = atoi(argv[3]);
    const uint32_t block = (uint32_t)atoi(argv[4]);
    const uint32_t record = (uint32_t)atoi(argv[5]);
    const char *mode = argv[6];
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int rc = nvmtl_air_decode_semantic_ex(data, (size_t)length, flags,
                                                &info, mod, &err);
    printf("RESULT rc=%d block=%u record=%u bit=%zu\n", rc,
           err.block_id, err.record_code, err.bit_offset);
    if (rc != expected) {
        fprintf(stderr, "rc=%d expected=%d block=%u record=%u bit=%zu\n",
                rc, expected, err.block_id, err.record_code, err.bit_offset);
        return 1;
    }
    if (expected < 0) {
        CHECK(err.status == expected);
        if (block != UINT32_MAX) CHECK(err.block_id == block);
        if (record != UINT32_MAX) CHECK(err.record_code == record);
        CHECK(mod->cfg_storage == NULL);
        nvmtl_air_sem_release_cfg(mod);
        free(mod);
        free(data);
        return 0;
    }
    CHECK(rc == 0 && err.status == 0);
    uint32_t blocks = 0, insts = 0, overflow = 0, maxblocks = 0, maxinst = 0;
    for (uint32_t i = 0; i < mod->func_count; i++) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[i];
        blocks += fn->block_count;
        insts += fn->inst_count;
        overflow += fn->overflow_inst_count;
        if (fn->block_count > maxblocks) maxblocks = fn->block_count;
        if (fn->inst_count > maxinst) maxinst = fn->inst_count;
    }
    printf("COUNTS defs=%u decls=%u globals=%u types=%u consts=%u blocks=%u insts=%u overflow=%u maxblocks=%u maxinst=%u\n",
           mod->func_count, mod->declaration_count, mod->global_count,
           mod->type_count, mod->const_count, blocks, insts, overflow,
           maxblocks, maxinst);
    for (uint32_t i = 0; i < mod->func_count; i++) {
        const char *nm = nullarc_sem_function_name(mod, i);
        CHECK(nm != NULL);
        printf("FUNC %u namelen=%zu blocks=%u insts=%u name=%s\n", i,
               strlen(nm), mod->functions[i].block_count,
               mod->functions[i].inst_count, nm);
    }
    if (strcmp(mode, "dump") == 0) {
        for (uint32_t i = 0; i < mod->func_count; i++) {
            const nvmtl_air_sem_function_t *fn = &mod->functions[i];
            for (uint32_t j = 0; j < fn->inst_count; j++) {
                const nvmtl_air_sem_inst_t *in =
                    nullarc_sem_function_inst(mod, i, j);
                CHECK(in != NULL);
                printf("INST %u %u kind=%u type=%u opcode=%u flags=%u align=%u addrspace=%u elem=%u opcount=%u value=%u\n",
                       i, j, in->kind, in->type_id, in->opcode,
                       in->flags, in->align, in->addrspace, in->elem_type_id,
                       in->operand_count, in->value_id);
                if (in->kind != NVMTL_AIR_SEM_INST_PHI) {
                    for (uint32_t k = 0; k < in->operand_count; k++) {
                        const nvmtl_air_sem_value_t *op =
                            nullarc_sem_inst_operand(mod, in, k);
                        CHECK(op != NULL);
                        printf("OP %u %u %u kind=%u type=%u index=%u\n", i, j,
                               k, op->kind, op->type_id, op->index);
                    }
                } else {
                    for (uint32_t k = 0; k < in->operand_count && k < 2; k++) {
                        const nvmtl_air_sem_value_t *op =
                            nullarc_sem_inst_operand(mod, in, k);
                        CHECK(op != NULL);
                        printf("OP %u %u %u kind=%u type=%u index=%u\n", i, j,
                               k, op->kind, op->type_id, op->index);
                    }
                }
            }
        }
    }
    nvmtl_air_sem_release_cfg(mod);
    free(mod);
    free(data);
    return 0;
}
'''


def mutate_fragment(old, new):
    source = inspect.getsource(fragment)
    source = source.replace("def fragment():", "def _fixture():", 1)
    if old not in source:
        raise AssertionError("fragment fixture source changed")
    namespace = {"Bitcode": Bitcode, "Metadata": Metadata}
    exec(source.replace(old, new, 1), namespace)
    return namespace["_fixture"]()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("NVMTL_", "DYLD_"))}
    env.update(ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="halt_on_error=1")
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    def callee_oob_kernel():
        def body(ctx):
            ctx.rec(1, 1)
            ctx.rec(34, 0, 0x8000, 4, 63, ctx.rel(ctx.c[0]), consume=1)
            ctx.rec(10, ctx.rel(ctx.c[0]))
        return tiny_kernel(body)

    U = 0xFFFFFFFF
    cases = {
        # Static-init constructor coverage.
        "static-cmp": (static_cmp_fragment(), G20_FLAGS, 0, 0, 0, "dump"),
        "static-orxor": (static_orxor_fragment(), G20_FLAGS, 0, 0, 0, "dump"),
        "static-phi60": (static_phi60_fragment(), G20_FLAGS, 0, 0, 0, "dump"),
        # Unary opcodes.
        "unop": (unop_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        "unop-opcode": (unop_kernel("opcode"), SCALABLE_KERNEL, -21, 12, 56, "error"),
        "unop-nonfp": (unop_kernel("nonfp"), SCALABLE_KERNEL, -20, 12, 56, "error"),
        # ALLOCA.
        "alloca": (alloca_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        "alloca-badtype": (alloca_kernel("badtype"), SCALABLE_KERNEL, -20, 12, 19, "error"),
        "alloca-size-oob": (alloca_kernel("size-oob"), SCALABLE_KERNEL, -20, 12, 19, "error"),
        "alloca-addrspace": (alloca_kernel("addrspace"), SCALABLE_KERNEL, -21, 12, 19, "error"),
        # f16 binops and casts.
        "f16": (f16_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        # Wide GEP and extras pool.
        "wide-gep": (wide_gep_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        "wide-gep-too-wide": (wide_gep_kernel("too-wide"), SCALABLE_KERNEL, -22, 12, 43, "error"),
        "wide-gep-legacy-cap": (wide_gep_kernel(), LEGACY_VERTEX, -22, 12, 43, "error"),
        # Calls: count-9/13 FMF, attrs, fastcc, OOB/unknown.
        "attr-call": (attr_call_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        "attr-call-unknown-name": (attr_call_kernel("plain_fn"), SCALABLE_KERNEL,
                                   -21, 12, 34, "error"),
        "call-wide-nonfmf-legacy": (attr_call_kernel(mutation="nonfmf-count8"),
                                    FLOAT_VECTOR, -22, 12, 34, "error"),
        "call-callee-oob": (callee_oob_kernel(), SCALABLE_KERNEL, -20, 12, 34, "error"),
        "fastcc": (fastcc_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        # Function-local constants: ARRAY SETTYPE and >256 local constants.
        "local-const-array": (local_const_array_kernel(), SCALABLE_KERNEL, 0, 0, 0, "summary"),
        "local-const-array-legacy": (local_const_array_kernel(), FLOAT_VECTOR,
                                     -20, 11, 1, "error"),
        # Long internal names.
        "long-name": (long_name_kernel(), SCALABLE_KERNEL, 0, 0, 0, "summary"),
        "long-name-legacy": (long_name_kernel(), FLOAT_VECTOR, -20, 8, 8, "error"),
        # Cyclic CFG.
        "cyclic": (cyclic_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        "cyclic-oob": (cyclic_kernel("oob"), SCALABLE_KERNEL, -20, 12, 11, "error"),
        "cyclic-missing-return": (cyclic_kernel("missing-return"), SCALABLE_KERNEL,
                                  -9, 12, U, "error"),
        "cyclic-legacy": (cyclic_kernel(), FLOAT_VECTOR, -21, 12, U, "error"),
        # PHI limits and malformed forms.
        "phi": (phi_kernel(), SCALABLE_KERNEL, 0, 0, 0, "dump"),
        "phi-odd": (phi_kernel("odd-count"), SCALABLE_KERNEL, -9, 12, 16, "error"),
        "phi-oob-block": (phi_kernel("oob-block"), SCALABLE_KERNEL, -20, 12, 16, "error"),
        "phi-too-many-arms": (phi_kernel("too-many-arms"), SCALABLE_KERNEL,
                              -22, 12, 16, "error"),
        # Global overflow instruction pool.
        "overflow-4170": (overflow_kernel(2, 2100), SCALABLE_KERNEL, 0, 0, 0, "summary"),
        "overflow-ceiling": (overflow_kernel(5, 4095), SCALABLE_KERNEL,
                             -22, 12, 2, "error"),
        "overflow-legacy": (overflow_kernel(2, 2100), FLOAT_VECTOR,
                            -22, 12, 2, "error"),
        # Legacy constant-table ceiling.
        "legacy-const-300": (many_const_kernel(300), FLOAT_VECTOR,
                             -22, 11, 4, "error"),
    }
    checks = {
        "unop": ["kind=27 type=3", "kind=27 type=4", "flags=254"],
        "alloca": ["kind=26 type=3", "align=4", "elem=2", "opcode=1"],
        "f16": ["kind=20 type=4", "kind=20 type=6", "kind=2 type=4 opcode=7",
                "kind=2 type=3 opcode=8", "kind=2 type=5 opcode=11"],
        "wide-gep": ["kind=1 type=10", "flags=1", "elem=8", "opcount=8"],
        "attr-call": ["kind=12 type=2", "opcode=0", "opcount=5", "opcount=9",
                      "decls=2"],
        "fastcc": ["kind=12 type=2", "opcode=0", "flags=16", "defs=2",
                   "kind=1 type=3 index=1"],
        "local-const-array": ["consts=302", "defs=1"],
        "long-name": ["namelen=240", "name=f_" + "A" * 20],
        "cyclic": ["kind=7 type=3", "kind=6 type=4294967295", "blocks=4"],
        "phi": ["kind=15 type=2", "opcode=2", "opcount=2"],
        "static-cmp": ["kind=13 type=4", "opcode=33", "defs=2"],
        "static-orxor": ["kind=22 type=3", "kind=23 type=3"],
        "static-phi60": ["kind=15 type=6", "opcode=60", "opcount=60"],
        "overflow-4170": ["defs=2", "insts=4200", "overflow=4168"],
    }
    with tempfile.TemporaryDirectory(prefix="track-g20a-") as directory:
        work = Path(directory)
        source, binary = work / "harness.c", work / "harness"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-I", SRC, source,
                        SRC / "nvmtl_air_decode.c", "-o", binary], check=True, env=env)
        for name, (data, flags, expected, block, record, mode) in cases.items():
            path = work / (name + ".bc")
            path.write_bytes(data)
            result = subprocess.run([binary, path, str(flags), str(expected),
                                     str(block), str(record), mode],
                                    env=env, text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT)
            if result.returncode:
                print(f"case {name} failed:\n{result.stdout}")
                raise SystemExit(1)
            for needle in checks.get(name, []):
                if needle not in result.stdout:
                    print(f"case {name} missing {needle!r} in:\n{result.stdout}")
                    raise SystemExit(1)
    print(f"Track G20-A: {len(cases)} synthetic decoder cases passed")


if __name__ == "__main__":
    main()
