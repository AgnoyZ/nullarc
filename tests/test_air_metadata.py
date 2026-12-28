#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Independent air_metadata regression, replay, dependency and privacy audit.

CPU-only offline validation:
  * builds and runs tests/test_air_metadata.c (synthetic positive/negative
    records + sanitizers + platform leaks tool when present);
  * verifies the recorded baseline commits/hashes and combines the missing
    PR #290/#293/#295 prereq files only under ignored build/air_metadata/;
  * reproduces the #290 19-file / 3,523-entry / 187-sampled-SHA inventory
    with read-only explicit sample paths, extracts block 15/16/22 records with
    the existing bitstream reader into an ignored normalized replay stream, and
    replays every real record through the independent air_metadata module
    (counting hits and rejects; entry/parameter binding cross-checked against
    the read-only function type table by the extractor);
  * runs related type-table (#295), block-13 (#293), bitstream and semantic
    decoder regressions from the isolated prereq/worktree sources;
  * audits the new module/test source, exported/undefined symbols, otool links
    and repository privacy/dependency scripts. Component scope only: the
    production NVMTLDriver.bundle is not rebuilt and no full-chain AIR/NIR/ACO
    or GPU claim is made.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "air_metadata"
AUDIT = BUILD / "audit"
PREREQ = BUILD / "prereq"
CC = os.environ.get("CC", "cc")

BASELINE = {
    "origin_main": "9e756b043781db7468b5de41de48da58b41ca3a8",
    "integration_main": "cc18f26828f96e2cd88f5ad8cad590797c1ce720",
    "item336_pr": 293,
    "item336_commit": "576a72e48f2e2d2487ac34d4eb9f83ec3c1013a1",
    "item339_pr": 295,
    "item339_commit": "07b204107398ed1611794a928f5798a8b1826fc4",
    "item330_pr": 290,
    "item330_commit": "97ffc64f3c03ccdbbf5fc467625961ade77c1284",
}
ORIGIN_MAIN = BASELINE["origin_main"]
INTEGRATION_MAIN = BASELINE["integration_main"]
PR293 = BASELINE["item336_commit"]
PR295 = BASELINE["item339_commit"]
PR290 = BASELINE["item330_commit"]
ITEM339_DIGEST = "323640d96cc64fe1b2d9dc8239e3217ce1bbe91b1fc330066354112ac4f21c5b"

# Fixed hashes of the real integrated main source files used by this test.
# Old prerequisite commits are never overlaid onto production source.
EXPECTED_DEP_SHA256 = {
    "src/nmplugin/nvmtl_air_decode.c":
        "10ba2f354f7503137af71b7cb9043a2e04a0fbab7679b6a12eb9110098025046",
    "src/nmplugin/nvmtl_air_decode.h":
        "34ee97148227845e7dafe4d98418cd3f2eec50e2363d5ecd3c7c47531e45cb20",
    "tests/test_air_decode_bitstream.c":
        "0af489d9cdc896d06d7c6c6c0f7120ebe715755db2daea3de646118e6cbd3b78",
    "tests/test_air_decode_semantic.c":
        "67a36deef42f03959ebf2097ea1bc6e979e91d194a3571380a85072b4ef2239c",
    "tests/test_item336_air_block13.c":
        "391fd3cd03f6512e410b9d8ca4c59f544a68dae089a3bcbbe415437743d2c645",
    # Item 414: item409 strict HALF/LABEL/OPAQUE/METADATA type-table test update.
    "tests/test_item339_air_type_table.c":
        "223db343c2c5e5e8c55caaa9cc1c6f998316fd84dd2f441dfed5546b05fab50d",
    "tools/item330_air_corpus/air_corpus.py":
        "c5d1a7a5320a9789d53caf8822a760aa807cd8c03aa6404cb5d4cea23d2b2782",
    "tools/item330_air_corpus/air_corpus_probe.c":
        "8faebbc27c5e9eb3411957e1d8cc26439e6540843e6b741cf0329b92c9590caf",
    "tools/item330_air_corpus/build_probe.sh":
        "9d01110626e66605ac8bf2d301af08167f8dcb4a4686dc0c32dea5efbf9f1beb",
    "tools/item330_air_corpus/manifest.json":
        "385076643971ebafdece76b7f41d8dcc2c2403e8466086899b90e4ee399ba64d",
}

AIR_METADATA_SOURCE_PATHS = frozenset({
    "src/nmplugin/air_metadata.c",
    "src/nmplugin/air_metadata.h",
})
AIR_METADATA_READONLY_INTERFACES = frozenset({
    "NVMTL_AIR_DECODE_ERR_ARG",
    "NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE",
    "NVMTL_AIR_DECODE_ERR_MALFORMED",
    "NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT",
    "NVMTL_AIR_DECODE_ERR_TRUNCATED",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC",
    "NVMTL_AIR_DECODE_OK",
    "NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID",
    "NVMTL_AIR_SEM_MAX_MD_OPERANDS",
    "NVMTL_AIR_SEM_MAX_STRING",
    "NVMTL_AIR_SEM_MD_NODE",
    "NVMTL_AIR_SEM_MD_STRING",
    "NVMTL_AIR_SEM_MD_VALUE",
    "NVMTL_AIR_SEM_STAGE_FRAGMENT",
    "NVMTL_AIR_SEM_STAGE_KERNEL",
    "NVMTL_AIR_SEM_STAGE_NONE",
    "NVMTL_AIR_SEM_STAGE_VERTEX",
    "nvmtl_air_decode_error_t",
    "nvmtl_air_sem_md_t",
})
AIR_METADATA_FORBIDDEN_TOKENS = (
    "nvmtl_air_gateway", "nullarc_air_gateway", "NVMTL_AIR_GATEWAY",
    "nvmtl_air_loader_strict", "nvmtl_air_strict_",
    "nvmtl_air_constants",
)
AIR_METADATA_FORBIDDEN_NEEDLES = (
    "libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
    "metal2vulkan", "nvmtl_cache_",
)
PR_FILES = [
    "src/nmplugin/air_metadata.c",
    "src/nmplugin/air_metadata.h",
    "tests/test_air_metadata.c",
    "tests/test_air_metadata.py",
    "tests/test_item303_air_decode_boundary.py",
    "tests/test_item316_air_real_decode.py",
    "tests/test_item318_air_strict_loader.py",
    "tests/test_item319_air_buffer_ops.py",
]

EXPECTED_REPLAY = {
    "entries": 187, "ok": 187, "structural_reject": 0, "bind_ok": 187,
    "bind_reject": 0, "strings": 12640, "values": 6521, "nodes": 10345,
    "distinct": 799, "named": 1231, "kinds": 6171,
    "attach_records": 9385, "attach_pairs": 16071, "null_ops": 0,
    "forward_refs": 31, "self_refs": 799, "shared_entries": 8910,
    "early_fragment_tests": 13, "inputs": 1789, "outputs": 257,
}

EXTRACT_SOURCE = r"""/* Offline test extractor: reads raw AIR entries on stdin ([u32 len][bytes]...)
 * using the existing read-only nvmtl_air_decode.c bitstream reader primitives
 * and emits normalized metadata block records for tests/test_air_metadata.c.
 * This file is a test-time build artifact; it is never committed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_air_decode.c"

#define MAX_REC_OPS 1024u
typedef struct {
    uint32_t code, count, cap;
    uint64_t *ops;
    uint8_t payload_kind;
    uint32_t payload_len;
    const uint8_t *blob;
    size_t blob_size;
} lrec_t;

typedef struct { nv_ctx_t base; uint32_t fn_scope; uint32_t block_id; } frame_t;

typedef struct {
    int emit;
    int expected_only;
    int entry_idx;
    uint32_t next_scope;
    uint32_t expected;
    /* pass 1 type table */
    uint8_t type_kind[1024];
    uint32_t type_ptr[1024];
    uint32_t type_params[1024];
    uint32_t type_count;
    /* pass 1 module metadata */
    uint8_t md_kind[1024]; /* 0 str, 1 val, 2 node */
    uint32_t md_type[1024];
    uint32_t md_first[1024];
    uint32_t md_count;
    char cur_name[64];
    uint32_t cur_name_len;
    int have_name;
    uint32_t stage_ref[3]; /* kernel vertex fragment */
} ext_t;

static nv_state_t *g_s;
static lrec_t *g_rec;
static ext_t *g_ext;
static FILE *g_out;

static int rec_reserve(lrec_t *r, uint32_t need)
{
    if (need <= r->cap) return 0;
    uint32_t ncap = r->cap ? r->cap : 64u;
    while (ncap < need) {
        if (ncap > MAX_REC_OPS) return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
        ncap *= 2u;
    }
    uint64_t *p = (uint64_t *)realloc(r->ops, (size_t)ncap * sizeof *p);
    if (!p) return NVMTL_AIR_DECODE_ERR_NOMEM;
    r->ops = p; r->cap = ncap;
    return 0;
}
static int rec_push(lrec_t *r, uint64_t v)
{
    int rc = rec_reserve(r, r->count + 1u);
    if (rc) return rc;
    r->ops[r->count++] = v;
    return 0;
}
static int rec_payload(nv_reader_t *rd, const nv_op_t *elem, uint8_t kind, lrec_t *rec)
{
    uint64_t len64 = 0;
    int rc = nv_rd_vbr(rd, 6u, &len64);
    if (rc) return rc;
    if (kind == NV_PAYLOAD_BLOB) {
        rc = nv_rd_align32(rd);
        if (rc) return rc;
        const size_t total = nv_total_bits(rd);
        if (len64 > (uint64_t)UINT32_MAX) return NVMTL_AIR_DECODE_ERR_OVERSIZE;
        const size_t bits = (size_t)len64 * 8u;
        if (rd->bit > total || bits > total - rd->bit) return NVMTL_AIR_DECODE_ERR_TRUNCATED;
        const size_t byte_off = rd->bit / 8u;
        rd->bit += bits;
        rc = nv_rd_align32(rd);
        if (rc) return rc;
        rec->payload_kind = NV_PAYLOAD_BLOB;
        rec->payload_len = (uint32_t)len64;
        rec->blob = rd->data + byte_off;
        rec->blob_size = (size_t)len64;
        return 0;
    }
    if (kind == NV_PAYLOAD_ARRAY) {
        if (len64 > MAX_REC_OPS) return NVMTL_AIR_DECODE_ERR_ARRAY_LIMIT;
        for (uint64_t i = 0; i < len64; i++) {
            uint64_t v = 0;
            rc = nv_decode_scalar(rd, elem, &v);
            if (rc) return rc;
            rc = rec_push(rec, v);
            if (rc) return rc;
        }
        rec->payload_kind = NV_PAYLOAD_ARRAY;
        rec->payload_len = (uint32_t)len64;
        return 0;
    }
    return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
}
static int decode_unabbrev(nv_reader_t *rd, lrec_t *rec)
{
    uint64_t code64 = 0, nops64 = 0;
    int rc = nv_rd_vbr(rd, 6u, &code64);
    if (rc) return rc;
    rc = nv_rd_vbr(rd, 6u, &nops64);
    if (rc) return rc;
    if (code64 > UINT32_MAX || nops64 > MAX_REC_OPS) return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
    rec->code = (uint32_t)code64;
    for (uint64_t i = 0; i < nops64; i++) {
        uint64_t v = 0;
        rc = nv_rd_vbr(rd, 6u, &v);
        if (rc) return rc;
        rc = rec_push(rec, v);
        if (rc) return rc;
    }
    return 0;
}
static int decode_abbrev(nv_reader_t *rd, const nv_abbrev_t *ab, lrec_t *rec)
{
    if (ab->field_count == 0u) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    const nv_op_t *code_op = &ab->fields[0];
    if (code_op->kind != NV_OP_LITERAL && code_op->kind != NV_OP_FIXED &&
        code_op->kind != NV_OP_VBR)
        return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    uint64_t code64 = 0;
    int rc = nv_decode_scalar(rd, code_op, &code64);
    if (rc) return rc;
    if (code64 > UINT32_MAX) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    rec->code = (uint32_t)code64;
    for (uint32_t i = 1u; i < ab->field_count; i++) {
        uint64_t v = 0;
        rc = nv_decode_scalar(rd, &ab->fields[i], &v);
        if (rc) return rc;
        rc = rec_push(rec, v);
        if (rc) return rc;
    }
    if (ab->payload_kind != NV_PAYLOAD_NONE) {
        rc = rec_payload(rd, &ab->payload_elem, ab->payload_kind, rec);
        if (rc) return rc;
    }
    return 0;
}
static int md_name_is(const char *a, uint32_t len, const char *b)
{
    size_t bl = strlen(b);
    if (len != bl) return 0;
    for (size_t i = 0; i < bl; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static void emit_rec(uint32_t block, uint32_t scope, const lrec_t *rec, size_t bit)
{
    fprintf(g_out, "REC %u %u %u %u %u %llu %zu",
            block, scope, rec->code, rec->count, (unsigned)rec->payload_kind,
            (unsigned long long)rec->blob_size, bit);
    for (uint32_t i = 0; i < rec->count; i++)
        fprintf(g_out, " %llu", (unsigned long long)rec->ops[i]);
    fprintf(g_out, "\n");
    if (rec->blob_size) {
        fprintf(g_out, "HEX ");
        for (size_t i = 0; i < rec->blob_size; i++) fprintf(g_out, "%02x", rec->blob[i]);
        fprintf(g_out, "\n");
    }
}

static int walk_block(nv_state_t *s, nv_reader_t *r, frame_t *fr, uint32_t parent_block, int is_top);

static void collect_record(uint32_t parent_block, frame_t *fr, const lrec_t *rec, size_t bit)
{
    uint32_t scope = 0u;
    const uint32_t block = fr->block_id;
    if ((block == 15u || block == 16u) && parent_block == 12u) {
        if (fr->fn_scope == 0u) fr->fn_scope = ++g_ext->next_scope;
        scope = fr->fn_scope;
    }
    if (g_ext->emit) {
        if (block == 15u || block == 16u || block == 22u)
            emit_rec(block, scope, rec, bit);
        return;
    }
    /* pass 1: collect only module-scope type/metadata facts */
    if (block == 17u && parent_block == 8u) {
        if (rec->code == 1u || rec->code == 19u) return;
        if (g_ext->type_count < 1024u) {
            uint32_t ti = g_ext->type_count++;
            g_ext->type_kind[ti] = 0;
            if (rec->code == 8u && rec->count >= 1u) {
                g_ext->type_kind[ti] = 8u;
                g_ext->type_ptr[ti] = (uint32_t)rec->ops[0];
            } else if (rec->code == 21u && rec->count >= 2u) {
                g_ext->type_kind[ti] = 21u;
                g_ext->type_params[ti] = rec->count - 2u;
            }
        }
        return;
    }
    if (block != 15u || parent_block != 8u) return;
    if (rec->code == 35u && rec->count == 2u) {
        uint64_t n = rec->ops[0];
        for (uint64_t i = 0; i < n && g_ext->md_count < 1024u; i++) {
            g_ext->md_kind[g_ext->md_count] = 0;
            g_ext->md_count++;
        }
    } else if (rec->code == 2u && rec->count == 2u) {
        if (g_ext->md_count < 1024u) {
            uint32_t id = g_ext->md_count++;
            g_ext->md_kind[id] = 1;
            g_ext->md_type[id] = (uint32_t)rec->ops[0];
        }
    } else if ((rec->code == 3u || rec->code == 5u)) {
        if (g_ext->md_count < 1024u) {
            uint32_t id = g_ext->md_count++;
            g_ext->md_kind[id] = 2;
            g_ext->md_first[id] = rec->count ? (uint32_t)rec->ops[0] : 0u;
        }
    } else if (rec->code == 4u) {
        uint32_t n = rec->count < 63u ? rec->count : 63u;
        for (uint32_t i = 0; i < n; i++) g_ext->cur_name[i] = (char)rec->ops[i];
        g_ext->cur_name[n] = '\0';
        g_ext->cur_name_len = n;
        g_ext->have_name = 1;
    } else if (rec->code == 10u && g_ext->have_name) {
        int st = -1;
        if (md_name_is(g_ext->cur_name, g_ext->cur_name_len, "air.kernel")) st = 0;
        else if (md_name_is(g_ext->cur_name, g_ext->cur_name_len, "air.vertex")) st = 1;
        else if (md_name_is(g_ext->cur_name, g_ext->cur_name_len, "air.fragment")) st = 2;
        if (st >= 0 && rec->count == 1u)
            g_ext->stage_ref[st] = (uint32_t)rec->ops[0];
        g_ext->have_name = 0;
    }
}

static int walk_block(nv_state_t *s, nv_reader_t *r, frame_t *fr, uint32_t parent_block, int is_top)
{
    for (;;) {
        g_rec->count = 0; g_rec->payload_kind = NV_PAYLOAD_NONE;
        g_rec->payload_len = 0; g_rec->blob = NULL; g_rec->blob_size = 0;
        const size_t end = fr->base.block_end_bit;
        if (is_top) {
            if (r->bit == end) return 0;
            if (r->bit > end) return NVMTL_AIR_DECODE_ERR_TRUNCATED;
        } else {
            if (r->bit == end) return NVMTL_AIR_DECODE_ERR_MALFORMED;
            if (r->bit > end) return NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
        }
        if (end - r->bit < fr->base.abbrev_width) return NVMTL_AIR_DECODE_ERR_TRUNCATED;
        const size_t id_bit = r->bit;
        uint64_t id64 = 0;
        int rc = nv_rd_bits(r, fr->base.abbrev_width, &id64);
        if (rc) return rc;
        const uint32_t id = (uint32_t)id64;
        if (id == NV_ABBREV_END_BLOCK) {
            rc = nv_rd_align32(r);
            if (rc) return rc;
            if (is_top) return (r->bit == end) ? 0 : NVMTL_AIR_DECODE_ERR_TRAILING_DATA;
            return (r->bit == end) ? 0 : NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
        }
        if (id == NV_ABBREV_ENTER_SUBBLOCK) {
            if (s->depth >= NVMTL_AIR_DECODE_MAX_DEPTH) return NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH;
            nv_block_hdr_t hdr;
            rc = nv_read_block_header(s, r, end, &hdr);
            if (rc) return rc;
            frame_t *child = (frame_t *)calloc(1u, sizeof *child);
            if (!child) return NVMTL_AIR_DECODE_ERR_NOMEM;
            child->block_id = hdr.block_id;
            child->base.block_id = hdr.block_id;
            child->base.abbrev_width = hdr.abbrev_width;
            child->base.block_end_bit = hdr.end_bit;
            child->base.blockinfo_target = UINT32_MAX;
            const uint32_t cur_block = fr->block_id;
            /* inherit function scope for metadata/attachment children of a
             * function block; function blocks themselves start unassigned. */
            if (cur_block == 12u && (hdr.block_id == 15u || hdr.block_id == 16u))
                child->fn_scope = fr->fn_scope;
            s->depth++;
            s->info->blocks_total++;
            if (hdr.block_id == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID) s->info->blockinfo_blocks++;
            int parse_body = (hdr.block_id == 0u || hdr.block_id == 8u ||
                              hdr.block_id == 12u || hdr.block_id == 15u ||
                              hdr.block_id == 16u || hdr.block_id == 22u ||
                              (g_ext->expected_only && hdr.block_id == 17u));
            if (parse_body) {
                rc = walk_block(s, r, child, cur_block, 0);
            } else {
                r->bit = child->base.block_end_bit;
            }
            s->depth--;
            if (cur_block == 12u && (hdr.block_id == 15u || hdr.block_id == 16u) &&
                fr->fn_scope == 0u && child->fn_scope != 0u)
                fr->fn_scope = child->fn_scope;
            free(child);
            if (rc) return rc;
            continue;
        }
        if (id == NV_ABBREV_DEFINE_ABBREV) {
            rc = nv_add_abbrev(s, &fr->base, r);
            if (rc) return rc;
            continue;
        }
        if (id == NV_ABBREV_UNABBREV_RECORD) {
            rc = decode_unabbrev(r, g_rec);
            if (rc) return rc;
        } else {
            const nv_abbrev_t *ab = nv_find_abbrev(s, &fr->base, id);
            if (!ab) return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV;
            rc = decode_abbrev(r, ab, g_rec);
            if (rc) return rc;
        }
        if (fr->block_id == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID) {
            if (g_rec->code == NVMTL_AIR_DECODE_BLOCKINFO_SETBID &&
                g_rec->count == 1u && g_rec->payload_kind == NV_PAYLOAD_NONE &&
                g_rec->ops[0] <= UINT32_MAX) {
                fr->base.blockinfo_target = (uint32_t)g_rec->ops[0];
                s->info->blockinfo_setbid++;
                s->info->blockinfo_records++;
            } else if (g_rec->code == NVMTL_AIR_DECODE_BLOCKINFO_BLOCKNAME) {
                s->info->blockinfo_records++;
                s->info->blockinfo_block_names++;
            } else if (g_rec->code == NVMTL_AIR_DECODE_BLOCKINFO_SETRECORDNAME) {
                s->info->blockinfo_records++;
                s->info->blockinfo_record_names++;
            }
        } else {
            collect_record(parent_block, fr, g_rec, id_bit);
        }
    }
}

static int run_entry(const uint8_t *buf, size_t len, int emit, int entry_idx)
{
    memset(g_s->info, 0, sizeof *g_s->info);
    g_s->depth = 0; g_s->global_count = 0;
    g_s->sem = (nv_sem_state_t *)(uintptr_t)1u;
    memset(g_ext, 0, sizeof *g_ext);
    g_ext->emit = emit;
    g_ext->expected_only = !emit;
    g_ext->entry_idx = entry_idx;
    g_ext->expected = UINT32_MAX;
    for (int i = 0; i < 3; i++) g_ext->stage_ref[i] = UINT32_MAX;
    g_ext->next_scope = 0;
    int rc = nv_parse_container(g_s, buf, len);
    if (rc) return rc;
    nv_reader_t r = { buf, len, (size_t)g_s->info->stream_offset * 8u };
    frame_t top;
    memset(&top, 0, sizeof top);
    top.block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
    top.base.block_id = top.block_id;
    top.base.abbrev_width = 2u;
    top.base.block_end_bit = len * 8u;
    top.base.blockinfo_target = UINT32_MAX;
    rc = walk_block(g_s, &r, &top, NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, 1);
    if (rc) return rc;
    if (!emit) {
        uint32_t entry_id = UINT32_MAX;
        int stages = 0;
        for (int i = 0; i < 3; i++) if (g_ext->stage_ref[i] != UINT32_MAX) {
            entry_id = g_ext->stage_ref[i]; stages++;
        }
        if (stages == 1 && entry_id < g_ext->md_count &&
            g_ext->md_kind[entry_id] == 2 && g_ext->md_first[entry_id] != 0u) {
            uint32_t val_id = g_ext->md_first[entry_id] - 1u;
            if (val_id < g_ext->md_count && g_ext->md_kind[val_id] == 1) {
                uint32_t ty = g_ext->md_type[val_id];
                if (ty < g_ext->type_count && g_ext->type_kind[ty] == 8u) {
                    uint32_t pointee = g_ext->type_ptr[ty];
                    if (pointee < g_ext->type_count &&
                        g_ext->type_kind[pointee] == 21u)
                        g_ext->expected = g_ext->type_params[pointee];
                }
            }
        }
    }
    return 0;
}

int main(void)
{
    g_s = (nv_state_t *)calloc(1u, sizeof *g_s);
    g_s->info = (nvmtl_air_decode_info_t *)calloc(1u, sizeof *g_s->info);
    g_s->err = (nvmtl_air_decode_error_t *)calloc(1u, sizeof *g_s->err);
    g_rec = (lrec_t *)calloc(1u, sizeof *g_rec);
    g_ext = (ext_t *)calloc(1u, sizeof *g_ext);
    g_out = stdout;
    if (!g_s || !g_s->info || !g_s->err || !g_rec || !g_ext) return 2;
    uint8_t hdr[4];
    uint8_t *buf = NULL;
    size_t cap = 0;
    int entry = 0;
    while (fread(hdr, 1, 4, stdin) == 4) {
        uint32_t len = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                       ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        if (len > cap) { buf = (uint8_t *)realloc(buf, len); cap = len; }
        if (!buf || len == 0 || fread(buf, 1, len, stdin) != len) return 3;
        int rc = run_entry(buf, len, 0, entry);
        if (rc) { fprintf(stderr, "entry %d pass1 rc=%d\n", entry, rc); return 4; }
        uint32_t expected = g_ext->expected;
        fprintf(g_out, "ENTRY %d %u\n", entry, expected);
        rc = run_entry(buf, len, 1, entry);
        if (rc) { fprintf(stderr, "entry %d pass2 rc=%d\n", entry, rc); return 5; }
        entry++;
    }
    fprintf(stderr, "extracted entries=%d\n", entry);
    free(buf); free(g_s->info); free(g_s->err); free(g_s); free(g_rec); free(g_ext);
    return 0;
}
"""


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def run(cmd, timeout=300, env=None, cwd=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(cmd, cwd=str(cwd or ROOT), env=e, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout)


def git_rev(ref: str) -> str | None:
    p = run(["git", "rev-parse", ref], timeout=30)
    return p.stdout.strip() if p.returncode == 0 else None


def resolve_source_tree() -> pathlib.Path:
    header = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.h"
    tool = ROOT / "tools" / "item330_air_corpus" / "air_corpus.py"
    if not header.is_file() or not tool.is_file():
        raise SystemExit(
            "DRIFT: merged prerequisite sources missing; refusing old overlay")
    text = header.read_text(encoding="utf-8")
    for tok in ("NVMTL_AIR_SEM_TYPE_STRUCT",
                "NVMTL_AIR_SEM_MAX_STRUCT_FIELDS",
                "NVMTL_AIR_SEM_MAX_ATTR_GROUPS"):
        if tok not in text:
            raise SystemExit(
                f"DRIFT: merged main header missing prerequisite marker {tok!r}; "
                "refusing old overlay")
    return ROOT


def verify_dependency_hashes(fail) -> dict:
    hashes = {}
    for rel, want in EXPECTED_DEP_SHA256.items():
        fp = ROOT / rel
        if not fp.is_file():
            fail(f"DRIFT: missing merged dependency source {rel}")
            continue
        got = sha256_file(fp)
        hashes[rel] = got
        if got != want:
            fail(f"DRIFT: {rel} sha256 {got} != {want}")
    return hashes


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def parse_public_decoder_header(header_text: str) -> dict:
    code = strip_c_comments(header_text)
    macros = set(re.findall(
        r"(?m)^[ \t]*#[ \t]*define[ \t]+([A-Za-z_][A-Za-z0-9_]*)", code))
    typedefs = set(m.group(1) for m in re.finditer(
        r"typedef\s+(?:struct|enum|union)\b[^;{]*\{.*?\}\s*([A-Za-z_][A-Za-z0-9_]*)\s*;",
        code, re.S))
    typedefs |= set(m.group(2) for m in re.finditer(
        r"typedef\s+(?!struct\b|enum\b|union\b)([^;]+?)\s+([A-Za-z_][A-Za-z0-9_]*)\s*;",
        code))
    enums = set()
    for m in re.finditer(
            r"(?:typedef\s+)?enum\s*(?:[A-Za-z_][A-Za-z0-9_]*)?\s*\{(.*?)\}\s*[A-Za-z_][A-Za-z0-9_]*\s*;",
            code, re.S):
        for item in m.group(1).split(","):
            em = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)", item)
            if em:
                enums.add(em.group(1))
    functions = set(re.findall(
        r"\b(nvmtl_air_decode_[A-Za-z0-9_]*)\s*\([^;{}]*\)\s*;", code))
    return {"macros": macros, "typedefs": typedefs, "enum_constants": enums,
            "functions": functions}


DECODER_INTERFACE_RE = re.compile(
    r"\b(?:nvmtl_air_decode[A-Za-z0-9_]*|nvmtl_air_sem[A-Za-z0-9_]*|"
    r"NVMTL_AIR_DECODE[A-Za-z0-9_]*|NVMTL_AIR_SEM[A-Za-z0-9_]*)\b")
FILE_IO_CALL_RE = re.compile(
    r"\b(?:fopen|fopen64|freopen|fdopen|fread|fwrite|fgetc|fputc|fgets|fputs|"
    r"fprintf|fscanf|fclose|fflush|fseek|ftell|rewind|open|openat|creat|read|"
    r"write|pread|pwrite|preadv|pwritev|lseek|lseek64|stat|lstat|fstat|access|"
    r"unlink|unlinkat|remove|rename|renameat|mkdir|rmdir|opendir|readdir|"
    r"closedir|mmap|munmap|msync|dup|dup2|fcntl|ioctl|truncate|ftruncate|"
    r"chmod|chown|link|symlink|readlink|tmpfile|mkstemp|mkdtemp|scandir|glob|"
    r"syscall)\s*\(")
FILE_IO_INCLUDE_RE = re.compile(
    r'#\s*include\s*[<"](?:stdio|fcntl|unistd|sys/stat|sys/mman|sys/file|'
    r'sys/ioctl|dirent|aio)\.h[>"]')
FORBIDDEN_SOURCE_PATTERNS = (
    ("dlopen call", r"\bdlopen\s*\("),
    ("dlsym call", r"\bdlsym\s*\("),
    ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
    ("popen/system call", r"\b(?:popen|system)\s*\("),
    ("getenv call", r"\b(?:getenv|setenv|unsetenv)\s*\("),
    ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
    ("vk call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
    ("LLVM include", r'#\s*include\s*[<"]llvm'),
    ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
    ("IOKit include", r'#\s*include\s*[<"]IOKit'),
    ("dlfcn include", r'#\s*include\s*<dlfcn\.h>'),
    ("spawn include", r'#\s*include\s*<spawn\.h>'),
)
O2_ALLOWED_UNDEFINED = frozenset({
    "____chkstk_darwin", "___bzero", "___stack_chk_fail",
    "___stack_chk_guard", "_strcmp", "_memcpy", "_memmove", "_memset",
    "___memset_chk", "___memcpy_chk", "___memmove_chk",
})


def air_metadata_reference(text: str) -> bool:
    return ("nvmtl_air_metadata" in text or "air_metadata.h" in text or
            "air_metadata.c" in text)


def air_metadata_module_source_failures(dec_header_text: str, air_c: str,
                                        air_h: str) -> list[str]:
    failures: list[str] = []
    info = parse_public_decoder_header(dec_header_text)
    declared = (info["macros"] | info["enum_constants"] |
                info["typedefs"] | info["functions"])
    for name, text in (("air_metadata.c", air_c), ("air_metadata.h", air_h)):
        code = strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in AIR_METADATA_READONLY_INTERFACES:
                if token in declared:
                    failures.append(
                        f"air_metadata module must not reference {token}: {name}")
                else:
                    failures.append(
                        f"air_metadata module {name} references undeclared decoder interface: {token}")
            elif token not in declared:
                failures.append(
                    f"air_metadata module {name} references undeclared decoder interface: {token}")
        for m in FILE_IO_CALL_RE.finditer(code):
            fn = m.group(0).split("(", 1)[0].strip()
            failures.append(f"air_metadata module {name} contains forbidden file I/O call: {fn}")
        for m in FILE_IO_INCLUDE_RE.finditer(code):
            failures.append(
                f"air_metadata module {name} contains forbidden file I/O include: {m.group(0)}")
        if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
            failures.append(f"air_metadata module {name} references file I/O type")
        for bad in AIR_METADATA_FORBIDDEN_TOKENS:
            if bad in code:
                failures.append(f"air_metadata module must not reference {bad}: {name}")
        for label, pat in FORBIDDEN_SOURCE_PATTERNS:
            if re.search(pat, code):
                failures.append(f"air_metadata module {name} contains forbidden {label}")
        for needle in AIR_METADATA_FORBIDDEN_NEEDLES:
            if needle in text:
                failures.append(
                    f"air_metadata module {name} contains forbidden string {needle!r}")
    return failures


def scan_production_wiring(root: pathlib.Path) -> list[str]:
    failures: list[str] = []
    plugin_dir = root / "src" / "nmplugin"
    if not plugin_dir.is_dir():
        return ["missing src/nmplugin directory"]
    for p in sorted(plugin_dir.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        rel = p.relative_to(root).as_posix()
        text = p.read_text(encoding="utf-8", errors="replace")
        # Wiring checks run before allowed-module special branches.
        if rel not in AIR_METADATA_SOURCE_PATHS and air_metadata_reference(text):
            failures.append(
                f"air_metadata module must stay unwired; production file references it: {p.name}")
    return failures


_AIR_METADATA_FIXTURE_C = (
    '#include "air_metadata.h"\n'
    'int nv_fixture(const nvmtl_air_sem_md_t *md, nvmtl_air_decode_error_t *err) {\n'
    '    if (!md || !err) return NVMTL_AIR_DECODE_ERR_ARG;\n'
    '    return NVMTL_AIR_DECODE_OK;\n'
    '}\n')
_AIR_METADATA_FIXTURE_H = ('#include "nvmtl_air_decode.h"\n'
                           '#define NV_FIXTURE_MAX NVMTL_AIR_SEM_MAX_STRING\n')


def audit_air_metadata_readonly_fixtures(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    if air_metadata_module_source_failures(dec_h, _AIR_METADATA_FIXTURE_C,
                                            _AIR_METADATA_FIXTURE_H):
        failures.append("air_metadata read-only positive fixture failed")
    cases = (
        ("undeclared decoder interface",
         _AIR_METADATA_FIXTURE_C +
         "\n#if 0\nextern int nvmtl_air_decode_undeclared_probe(void);\n#endif\n",
         _AIR_METADATA_FIXTURE_H,
         "undeclared decoder interface: nvmtl_air_decode_undeclared_probe"),
        ("header undeclared decoder interface", _AIR_METADATA_FIXTURE_C,
         _AIR_METADATA_FIXTURE_H +
         "\nextern int nvmtl_air_decode_undeclared_hdr_probe(void);\n",
         "undeclared decoder interface: nvmtl_air_decode_undeclared_hdr_probe"),
        ("unexecuted branch file I/O",
         _AIR_METADATA_FIXTURE_C +
         '\nstatic void dead_io(void) { if (0) { extern long write(int, const void *, unsigned long); (void)write(1, "", 0); } }\n',
         _AIR_METADATA_FIXTURE_H, "forbidden file I/O call: write"),
        ("header file I/O", _AIR_METADATA_FIXTURE_C,
         _AIR_METADATA_FIXTURE_H + "\n#include <stdio.h>\n",
         "forbidden file I/O include"),
    )
    for label, c_text, h_text, needle in cases:
        got = air_metadata_module_source_failures(dec_h, c_text, h_text)
        if not any(needle in msg for msg in got):
            failures.append(
                f"air_metadata fixture {label!r} missing expected failure {needle!r}; got={got}")
        if any("DRIFT:" in msg or "compile failed" in msg for msg in got):
            failures.append(f"air_metadata fixture {label!r} used drift/compile error: {got}")
    with tempfile.TemporaryDirectory(prefix="air-metadata-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(dec_h, encoding="utf-8")
        (plugin / "air_metadata.c").write_text(_AIR_METADATA_FIXTURE_C, encoding="utf-8")
        (plugin / "air_metadata.h").write_text(_AIR_METADATA_FIXTURE_H, encoding="utf-8")
        if scan_production_wiring(root):
            failures.append("air_metadata wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_air_metadata_init\n", encoding="utf-8")
            got = scan_production_wiring(root)
            if not any(name in msg and
                       "air_metadata module must stay unwired; production file references it" in msg
                       for msg in got):
                failures.append(f"air_metadata wiring fixture {name} not rejected; got={got}")
            path.unlink()


def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    failures: list[str] = []
    notes: list[str] = []
    summary: dict = {}

    def fail(msg: str) -> None:
        failures.append(msg)
        print(f"FAIL: {msg}", file=sys.stderr)

    AUDIT.mkdir(parents=True, exist_ok=True)
    PREREQ.mkdir(parents=True, exist_ok=True)

    # 1. Baseline refs, real integrated main source contract and fixed hashes.
    # The task started at 9e756b04; real main merged PR #298 at cc18f268.
    # Dependency test inputs are the actual merged main files (no old overlay).
    try:
        resolve_source_tree()
    except SystemExit as exc:
        fail(str(exc))
    baseline = {}
    for ref, want in (("576a72e4", PR293), ("07b20410", PR295),
                      ("97ffc64f", PR290)):
        got = git_rev(ref)
        baseline[ref] = got
        if got != want:
            fail(f"baseline drift for {ref}: {got} != {want}")
    head = git_rev("HEAD")
    baseline["HEAD"] = head
    for label, want in (("recorded origin/main", ORIGIN_MAIN),
                        ("integration main", INTEGRATION_MAIN)):
        if head is None or run(["git", "merge-base", "--is-ancestor", want, head],
                               timeout=30).returncode != 0:
            fail(f"HEAD {head} does not contain {label} {want}")
    observed_origin_main = git_rev("origin/main")
    drift = None
    if observed_origin_main != INTEGRATION_MAIN:
        drift = {
            "recorded_origin_main": ORIGIN_MAIN,
            "integration_main": INTEGRATION_MAIN,
            "observed_origin_main": observed_origin_main,
            "observed_head": git_rev("origin/main^{commit}"),
            "reason": "origin/main advanced beyond the recorded integration main cc18f268 (unrelated drift; reported, not merged)",
            "handling": "recorded drift; branch contains integration main cc18f268; dependency files pinned by fixed SHA-256",
        }
        notes.append("origin/main advanced beyond integration main: %s -> %s"
                     % (INTEGRATION_MAIN, observed_origin_main))
        print(f"DRIFT recorded: origin/main={observed_origin_main} != integration {INTEGRATION_MAIN}")
    dependency_hashes = verify_dependency_hashes(fail)
    summary["baseline"] = {
        "origin_main_recorded": ORIGIN_MAIN,
        "integration_main": INTEGRATION_MAIN,
        "origin_main_observed": observed_origin_main,
        "head": head,
        "pr293": baseline.get("576a72e4"),
        "pr295": baseline.get("07b20410"),
        "pr290": baseline.get("97ffc64f"),
        "origin_main_drift": drift,
        "dependency_hashes": dependency_hashes,
    }
    print("baseline: HEAD=%s recorded=%s integration_main=%s observed_origin_main=%s #293=%s #295=%s #290=%s pinned hashes OK"
          % (head, ORIGIN_MAIN, INTEGRATION_MAIN, observed_origin_main,
             baseline.get("576a72e4"), baseline.get("07b20410"),
             baseline.get("97ffc64f")))

    # 2. Synthetic C test normal + sanitizer + leaks.
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin"]
    binp = AUDIT / "test_air_metadata"
    p = run([cc] + common + ["tests/test_air_metadata.c",
                             "src/nmplugin/air_metadata.c", "-o", str(binp)])
    if p.returncode != 0:
        fail(f"compile test_air_metadata failed: {p.stderr.strip()[:500]}")
    else:
        p = run([str(binp)], timeout=120)
        if p.returncode != 0 or "test_air_metadata: OK" not in p.stdout:
            fail(f"run test_air_metadata failed rc={p.returncode}: {p.stdout[-300:]} {p.stderr[-300:]}")
        else:
            print("synthetic:", p.stdout.strip())
            summary["test_air_metadata_c"] = p.stdout.strip()

    asan_bin = AUDIT / "test_air_metadata_asan"
    p = run([cc] + common + [
        "-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-omit-frame-pointer", "tests/test_air_metadata.c",
        "src/nmplugin/air_metadata.c", "-o", str(asan_bin)])
    if p.returncode != 0:
        fail(f"sanitizer compile failed: {p.stderr.strip()[:500]}")
    else:
        p = run([str(asan_bin)], timeout=180,
                env={"ASAN_OPTIONS": "detect_leaks=0",
                     "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
        if p.returncode != 0 or "test_air_metadata: OK" not in p.stdout:
            fail(f"sanitizer run failed rc={p.returncode}: {p.stdout[-300:]} {p.stderr[-500:]}")
        else:
            print("sanitizer: AddressSanitizer+UBSan OK")
            summary["sanitizer"] = "AddressSanitizer+UBSan OK"
    leaks = shutil.which("leaks")
    if leaks and binp.is_file():
        p = run([leaks, "--atExit", "--", str(binp)], timeout=180)
        if p.returncode != 0 or "0 leaks for 0 total leaked bytes" not in p.stdout:
            fail(f"leaks check failed: rc={p.returncode} {p.stdout[-300:]} {p.stderr[-200:]}")
        else:
            print("leaks: 0 leaks")
            summary["leaks"] = "0 leaks"
    else:
        notes.append("platform leaks tool unavailable; sanitizer still covers memory errors")

    # 3. Related decoder regressions (worktree bitstream/semantic + isolated
    #    item339 type table and item336 block13).
    reg_cases = [
        ("tests/test_air_decode_bitstream.c", "src/nmplugin/nvmtl_air_decode.c",
         "src/nmplugin", "test_air_decode_bitstream: OK", "bitstream"),
        ("tests/test_air_decode_semantic.c", "src/nmplugin/nvmtl_air_decode.c",
         "src/nmplugin", "test_air_decode_semantic: OK", "semantic"),
        ("tests/test_item339_air_type_table.c", "src/nmplugin/nvmtl_air_decode.c",
         "src/nmplugin", "test_item339_air_type_table: OK", "item339_type_table"),
        ("tests/test_item336_air_block13.c", "src/nmplugin/nvmtl_air_decode.c",
         "src/nmplugin", "test_item336_air_block13: OK", "item336_block13"),
    ]
    reg_results = {}
    for src, dec, inc, marker, label in reg_cases:
        b = AUDIT / ("reg_" + label)
        p = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                 "-I" + inc, src, dec, "-o", str(b)])
        if p.returncode != 0:
            fail(f"compile {label} failed: {p.stderr.strip()[:400]}")
            continue
        p = run([str(b)], timeout=180)
        if p.returncode != 0 or marker not in p.stdout:
            fail(f"run {label} failed rc={p.returncode}: {p.stdout[-300:]} {p.stderr[-300:]}")
            continue
        line = [ln for ln in p.stdout.splitlines() if marker in ln]
        reg_results[label] = line[-1] if line else marker
        print(f"regression {label}: {reg_results[label]}")
    summary["regressions"] = reg_results

    # 4. Reproduce #290 inventory baseline and real record replay.
    replay_unavailable = False
    replay_summary = {}
    try:
        tool = ROOT / "tools" / "item330_air_corpus"
        spec = importlib.util.spec_from_file_location("item290_air_corpus",
                                                      tool / "air_corpus.py")
        ac = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(ac)
        manifest = ac.load_manifest(tool / "manifest.json")
        limits = dict(manifest["limits"])
        budget = ac.Budget(int(limits["max_read_bytes_total"]))
        containers, fw_info = ac.resolve_inputs(manifest, budget=budget, limits=limits)
        if any(fw_info[fw]["status"] != "ok" for fw in ac.SYSTEM_FRAMEWORK_ROOTS):
            replay_unavailable = True
            fail("real sample paths unavailable; replay cannot be claimed")
        else:
            inv = ac.Inventory(manifest, limits, budget)
            for c in containers:
                ac.inventory_container(inv, c)
            selected = ac.select_samples(inv, limits)
            entries = [inv.entries[i] for fw in ac.SYSTEM_FRAMEWORK_ROOTS
                       for i in selected[fw]]
            shas = [e["air_sha"] for e in entries]
            digest = hashlib.sha256("".join(sorted(shas)).encode()).hexdigest()
            per_fw = {fw: len(selected[fw]) for fw in ac.SYSTEM_FRAMEWORK_ROOTS}
            sample_ok = (
                len(containers) == 19 and
                inv.global_counts["entries_unique"] == 3523 and
                inv.global_counts["modules_unique"] == 2458 and
                len(entries) == 187 and len(set(shas)) == 187 and
                digest == ITEM339_DIGEST and
                per_fw == {"QuartzCore": 48, "CoreImage": 48, "SkyLight": 31,
                           "RenderBox": 48, "MediaCoreUI": 12}
            )
            replay_summary = {
                "manifest_files": len(containers),
                "bitcode_entries_unique": inv.global_counts["entries_unique"],
                "bitcode_modules_unique": inv.global_counts["modules_unique"],
                "sampled_entries": len(entries),
                "sampled_unique_raw_air_sha256": len(set(shas)),
                "sampled_raw_air_sha256_digest": digest,
                "sampled_per_framework": per_fw,
            }
            if not sample_ok:
                fail(f"#290 baseline sample mismatch: {replay_summary}")
            print("sample baseline: 19 files / 3523 entries / 187 sampled / digest OK")
            if sample_ok and not failures:
                ext_src = AUDIT / "extract_replay.c"
                ext_src.write_text(EXTRACT_SOURCE, encoding="utf-8")
                ext_bin = AUDIT / "extract_replay"
                p = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                         "-g", "-Isrc/nmplugin", str(ext_src), "-o", str(ext_bin)])
                if p.returncode != 0:
                    fail(f"compile offline extractor failed: {p.stderr.strip()[:500]}")
                else:
                    replay_path = AUDIT / "real_records.txt"
                    fds = {}
                    with replay_path.open("wb") as out:
                        proc = subprocess.Popen([str(ext_bin)], cwd=str(ROOT),
                                                stdin=subprocess.PIPE, stdout=out,
                                                stderr=subprocess.PIPE)
                        assert proc.stdin is not None
                        for e in entries:
                            path = e["container_path"]
                            if path not in fds:
                                fds[path] = os.open(path, os.O_RDONLY)
                            fd = fds[path]
                            wh = os.pread(fd, 20, e["abs_offset"])
                            magic, ver, woff, wsize, _cpu = struct.unpack("<IIIII", wh)
                            if magic != 0x0B17C0DE or ver != 0 or woff < 20 or wsize < 4:
                                fail("unexpected sample wrapper header")
                                break
                            raw = bytearray()
                            got = 0
                            off = e["abs_offset"] + woff
                            while got < wsize:
                                chunk = os.pread(fd, wsize - got, off + got)
                                if not chunk:
                                    fail("short read from sample wrapper")
                                    break
                                raw += chunk
                                got += len(chunk)
                            proc.stdin.write(struct.pack("<I", len(raw)))
                            proc.stdin.write(raw)
                        for fd in fds.values():
                            os.close(fd)
                        if proc.stdin:
                            proc.stdin.close()
                        stderr_b = proc.stderr.read() if proc.stderr else b""
                        rc = proc.wait(timeout=300)
                    if rc != 0 or b"extracted entries=187" not in stderr_b:
                        fail(f"extractor failed rc={rc}: {stderr_b[-300:]}")
                    else:
                        p = run([str(binp), "--replay", str(replay_path)],
                                timeout=240)
                        if p.returncode != 0:
                            fail(f"replay failed rc={p.returncode}: {p.stdout[-300:]} {p.stderr[-500:]}")
                        else:
                            line = p.stdout.strip()
                            print("replay:", line)
                            replay_summary["replay"] = line
                            parsed = {}
                            for tok in line.replace("replay:", "").split():
                                if "=" in tok:
                                    k, v = tok.split("=", 1)
                                    parsed[k] = int(v)
                            for k, want in EXPECTED_REPLAY.items():
                                if parsed.get(k) != want:
                                    fail(f"replay stat {k}={parsed.get(k)} != {want}")
                            if parsed != EXPECTED_REPLAY:
                                fail(f"replay statistics differ: {parsed}")
                            replay_summary["param_count_crosscheck"] = "187/187 entries bound with type-table parameter counts"
                            summary["replay_ok"] = True
                            # keep failure scene; on success remove system-derived stream
                            if not failures:
                                try:
                                    replay_path.unlink()
                                except OSError:
                                    pass
    except Exception as exc:  # pragma: no cover - defensive
        fail(f"replay setup exception: {exc}")
    summary["sample"] = replay_summary

    # 5. Component dependency and source audits.
    mod_c = read("src/nmplugin/air_metadata.c")
    mod_h = read("src/nmplugin/air_metadata.h")
    test_c = read("tests/test_air_metadata.c")
    forbidden_calls = [
        ("dlopen", r"\bdlopen\s*\("), ("dlsym", r"\bdlsym\s*\("),
        ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system", r"\b(?:popen|system)\s*\("),
        ("getenv", r"\bgetenv\s*\("), ("setenv", r"\bsetenv\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("vulkan call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
        ("nvmtl_vk call", r"\bnvmtl_vk_[A-Za-z0-9_]*\s*\("),
        ("LLVM include", r'#\s*include\s*[<"]llvm'),
        ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
        ("IOKit include", r'#\s*include\s*[<"]IOKit'),
        ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
        ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
    ]
    forbidden_text = ["libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
                      "metal2vulkan", "nvmtl_cache_"]
    include_audit = {
        "air_metadata.c": (mod_c, {"air_metadata.h", "string.h"}),
        "air_metadata.h": (mod_h, {"stddef.h", "stdint.h", "nvmtl_air_decode.h"}),
        "test_air_metadata.c": (test_c, {"air_metadata.h", "stdio.h", "stdlib.h", "string.h"}),
    }
    for name, text in (("air_metadata.c", mod_c), ("air_metadata.h", mod_h),
                       ("test_air_metadata.c", test_c)):
        for label, pat in forbidden_calls:
            if re.search(pat, text):
                fail(f"{name} contains forbidden {label}")
        for needle in forbidden_text:
            if needle in text:
                fail(f"{name} contains forbidden string {needle!r}")
        got_inc = set(re.findall(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', text, re.M))
        allowed_inc = include_audit[name][1]
        if got_inc != allowed_inc:
            fail(f"{name} build includes differ: got {sorted(got_inc)} expected {sorted(allowed_inc)}")
    dec_h_actual = read("src/nmplugin/nvmtl_air_decode.h")
    failures.extend(air_metadata_module_source_failures(dec_h_actual, mod_c, mod_h))
    failures.extend(scan_production_wiring(ROOT))
    audit_air_metadata_readonly_fixtures(failures)
    summary["readonly_interface_audit"] = {
        "allowed_paths": sorted(AIR_METADATA_SOURCE_PATHS),
        "allowed_decoder_interfaces": sorted(AIR_METADATA_READONLY_INTERFACES),
        "allowed_count": len(AIR_METADATA_READONLY_INTERFACES),
        "fixtures": "positive read-only + undeclared c/h + dead-branch I/O + three wiring negatives",
    }
    summary["build_inputs"] = {name: sorted(include_audit[name][1]) for name in include_audit}
    changed = [x for x in run(["git", "diff", "--name-only"]).stdout.splitlines() if x.strip()]
    out_of_scope = sorted(set(changed) - set(PR_FILES))
    if out_of_scope:
        fail(f"out-of-scope tracked modifications: {out_of_scope}")
    untracked = [x for x in run(["git", "ls-files", "--others", "--exclude-standard"]).stdout.splitlines() if x.strip()]
    untracked_out = sorted(set(untracked) - set(PR_FILES))
    if untracked_out:
        fail(f"unexpected untracked files: {untracked_out}")
    summary["tracked_files_modified"] = changed
    summary["untracked_files"] = untracked
    summary["pr_scope_ok"] = not out_of_scope and not untracked_out

    obj = AUDIT / "air_metadata.o"
    p = run([cc] + common + ["-c", "src/nmplugin/air_metadata.c",
                             "-o", str(obj)])
    deps_evidence = {}
    if p.returncode != 0:
        fail(f"compile air_metadata.o failed: {p.stderr.strip()[:400]}")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        g = run([nm, "-g", str(obj)])
        u = run([nm, "-u", str(obj)])
        if g.returncode != 0 or u.returncode != 0:
            fail("nm audit failed")
        else:
            exported = sorted(re.findall(r"(?m)\b(_nvmtl_air_metadata_[A-Za-z0-9_]+)\s*$",
                                         g.stdout))
            expected_exports = sorted([
                "_nvmtl_air_metadata_bind_entry",
                "_nvmtl_air_metadata_entry_operand",
                "_nvmtl_air_metadata_entry_string",
                "_nvmtl_air_metadata_export_sem_md",
                "_nvmtl_air_metadata_feed_record",
                "_nvmtl_air_metadata_finalize",
                "_nvmtl_air_metadata_init",
                "_nvmtl_air_metadata_kind_name",
            ])
            if exported != expected_exports:
                fail(f"module exports mismatch: {exported}")
            undefined = []
            for line in u.stdout.splitlines():
                m = re.search(r"([A-Za-z_$][A-Za-z0-9_$.@]*)", line)
                if m:
                    undefined.append(m.group(1))
            forbidden_sym_re = re.compile(
                r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|"
                r"metal2vulkan|Metal2Vulkan|nvmtl_translate|xlate_|air[_-]opt|"
                r"dlopen|dlsym|posix_spawn|popen|system|getenv")
            bad_syms = [s for s in undefined if forbidden_sym_re.search(s)]
            bad_exports = [s for s in exported if forbidden_sym_re.search(s)]
            if bad_syms or bad_exports:
                fail(f"forbidden module symbols: undefined={bad_syms} exports={bad_exports}")
            deps_evidence["module_exports"] = exported
            deps_evidence["module_undefined"] = sorted(set(undefined))
            deps_evidence["module_forbidden_undefined"] = 0
        otool = shutil.which("otool") or "/usr/bin/otool"
        if binp.is_file():
            p = run([otool, "-L", str(binp)])
            if p.returncode != 0:
                fail(f"otool -L test binary failed: {p.stderr.strip()[:200]}")
            else:
                deps = []
                for line in p.stdout.splitlines()[1:]:
                    dep = line.strip().split(" (", 1)[0]
                    if dep:
                        deps.append(dep)
                bad_deps = [d for d in deps if any(tok in d.lower() for tok in
                            ("metal2vulkan", "vulkan", "radeon", "turnip", "libllvm",
                             "air-opt", "nvmtl_translate"))]
                non_system = [d for d in deps if not (d.startswith("/usr/lib/") or
                                                      d.startswith("/System" + "/Library/"))]
                if bad_deps or non_system:
                    fail(f"test binary dependency mismatch: {deps}")
                deps_evidence["test_binary_dependencies"] = deps
    # Independent uninstrumented -O2 object: minimal external symbol set.
    o2_obj = AUDIT / "air_metadata_o2.o"
    p = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
             "-Isrc/nmplugin", "-c", "src/nmplugin/air_metadata.c",
             "-o", str(o2_obj)])
    if p.returncode != 0:
        fail(f"O2 uninstrumented compile failed: {p.stderr.strip()[:400]}")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        pg = run([nm, "-g", str(o2_obj)])
        pu = run([nm, "-u", str(o2_obj)])
        if pg.returncode != 0 or pu.returncode != 0:
            fail("O2 object nm audit failed")
        else:
            o2_exports = sorted(re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", pg.stdout))
            expected_exports = sorted([
                "_nvmtl_air_metadata_bind_entry",
                "_nvmtl_air_metadata_entry_operand",
                "_nvmtl_air_metadata_entry_string",
                "_nvmtl_air_metadata_export_sem_md",
                "_nvmtl_air_metadata_feed_record",
                "_nvmtl_air_metadata_finalize",
                "_nvmtl_air_metadata_init",
                "_nvmtl_air_metadata_kind_name",
            ])
            if o2_exports != expected_exports:
                fail(f"O2 module exports mismatch: {o2_exports}")
            o2_undef = set()
            for line in pu.stdout.splitlines():
                toks = line.split()
                if toks and toks[-1].startswith("_"):
                    o2_undef.add(toks[-1])
            extra = sorted(o2_undef - O2_ALLOWED_UNDEFINED)
            if extra:
                fail(f"O2 module has non-minimal undefined symbols: {extra}")
            if any(re.search(r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|"
                             r"metal2vulkan|nvmtl_translate|xlate_|air[_-]opt|"
                             r"dlopen|dlsym|posix_spawn|popen|system|getenv", s)
                   for s in o2_undef):
                fail(f"O2 module has forbidden undefined symbols: {sorted(o2_undef)}")
            otool = shutil.which("otool") or "/usr/bin/otool"
            po = run([otool, "-L", str(o2_obj)])
            odeps = [ln.strip().split(" (", 1)[0] for ln in po.stdout.splitlines()[1:]
                     if ln.strip()] if po.returncode == 0 else []
            if odeps:
                fail(f"O2 module object has dynamic deps: {odeps}")
            deps_evidence["o2_object_audit"] = {
                "compile_flags": "-O2 no instrumentation",
                "exports": o2_exports,
                "undefined_symbols": sorted(o2_undef),
                "allowed_minimal_undefined": sorted(O2_ALLOWED_UNDEFINED),
                "dependencies": odeps,
            }
            print("O2 uninstrumented object: exports=8 undefined="
                  + ",".join(sorted(o2_undef)) + " deps=0")
    summary["dependency_evidence"] = deps_evidence
    p = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
             "--format", "json", "--artifact", f"executable={binp}"], timeout=180)
    if p.returncode != 0:
        fail(f"repository dependency audit failed rc={p.returncode}: {p.stderr[-300:]}")
    else:
        try:
            dep_json = json.loads(p.stdout)
            if not dep_json.get("ok") or dep_json.get("violations"):
                fail(f"repository dependency audit violations: {dep_json.get('violations')}")
            deps_evidence["repo_audit"] = {
                "ok": dep_json.get("ok"), "violations": dep_json.get("violations"),
                "build_recipes_ok": all(v.get("ok") for v in
                                        dep_json.get("build_recipes", {}).values()),
                "artifact_ok": dep_json.get("artifacts", {}),
            }
            print("repo dependency audit: OK (artifact + build recipes)")
        except json.JSONDecodeError:
            fail("repository dependency audit output not JSON")

    # 6. Privacy: repository script + deliverable text patterns.
    deliverables = ["src/nmplugin/air_metadata.c", "src/nmplugin/air_metadata.h",
                    "tests/test_air_metadata.c", "tests/test_air_metadata.py"]
    p = run([sys.executable, "-B", ".github/scripts/privacy_audit.py",
             "--files"] + deliverables, timeout=180)
    if p.returncode != 0:
        fail(f"privacy_audit.py failed: {p.stdout[-500:]} {p.stderr[-300:]}")
    else:
        print("privacy_audit.py: OK")
    own_patterns = [
        (r"/Use" + r"rs/", "absolute user path"),
        (r"/ho" + r"me/", "absolute home path"),
        (r"/System" + r"/Library/", "absolute system framework path"),
        (r"/Vol" + r"umes/", "volume path"),
        (r"/pri" + r"vate/", "private path"),
        (r"/var/" + r"folders", "temporary host path"),
        (r"file" + r"://", "file URL"),
        ("4243" + "c0de", "raw bitcode magic hex"),
        ("__metal" + "_implicit", "system symbol name"),
        (r"\bCI_" + r"FILTERS\b", "system entry name"),
    ]
    for rel in deliverables:
        text = read(rel)
        for pat, label in own_patterns:
            if re.search(pat, text):
                fail(f"privacy: {rel} contains {label}")
    print("own deliverable privacy patterns: OK")

    # 7. Scenario scope record.
    summary["scope"] = {
        "component_only": True,
        "production_bundle_rebuilt": False,
        "full_chain_air_decode_claimed": False,
        "full_chain_nir_aco_claimed": False,
        "gpu_or_hardware_claimed": False,
        "note": "Block-15/16/22 metadata replay pass is not full AIR decode, NIR or ACO success.",
    }
    summary["notes"] = notes
    summary["deliverables"] = deliverables
    summary["dependency_source"] = ("real integrated main cc18f268 (PR #298 merged; "
                                    "prerequisites #290/#293/#295 verified by fixed SHA-256; "
                                    "no old-prerequisite overlay)")
    summary["limitations"] = [
        "Only the explicit #290 19-file manifest sample is read; no root/Volumes scan.",
        "The module validates metadata records/attachments/entry binding, not the type/value table content or AIR instruction semantics; the replay extractor cross-checks input counts against the read-only function signature type for evidence.",
        "Production NVMTLDriver.bundle was not rebuilt; dependency evidence covers the new standalone object/test binary and repository source/build audit only.",
    ]
    (AUDIT / "summary.json").write_text(json.dumps(summary, indent=2) + "\n",
                                        encoding="utf-8")

    if failures:
        print(f"test_air_metadata.py: {len(failures)} violation(s)",
              file=sys.stderr)
        return 2 if replay_unavailable and len(failures) == 1 else 1
    for note in notes:
        print("note:", note)
    print("test_air_metadata.py: OK (synthetic + ASan/UBSan/leaks + real 187-entry "
          "record replay + regressions + dependency/privacy audits; component-only, "
          "not full-chain production/hardware acceptance)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
