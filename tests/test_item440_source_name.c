/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_air_decode_semantic.c - Item 303 2C CPU-only semantic subset tests.
 *
 * Every fixture is hand-authored binary LLVM bitcode constructed with an
 * independent test-local bit writer (no LLVM code, no external fixture/import).
 * Expected semantic values are written independently in the assertions.
 */
#include "nvmtl_air_decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    const long long _a = (long long)(a); \
    const long long _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

typedef struct { uint8_t buf[16384]; size_t bit; } bw_t;
typedef struct { size_t len_pos; size_t body_start; unsigned width; } blk_t;

static void bw_init(bw_t *w) { memset(w, 0, sizeof *w); }
static void bw_put(bw_t *w, uint64_t v, unsigned n)
{
    if (w->bit + n > sizeof(w->buf) * 8u) { g_failures++; return; }
    for (unsigned i = 0; i < n; i++) {
        const size_t b = w->bit++;
        if ((v >> i) & 1u) w->buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
}
static void bw_vbr(bw_t *w, uint64_t v, unsigned width)
{
    const unsigned data_bits = width - 1u;
    const uint64_t mask = ((uint64_t)1u << data_bits) - 1u;
    for (;;) {
        uint64_t chunk = v & mask;
        v >>= data_bits;
        if (v) chunk |= ((uint64_t)1u << data_bits);
        bw_put(w, chunk, width);
        if (!v) break;
    }
}
static void bw_align32(bw_t *w) { while (w->bit & 31u) bw_put(w, 0, 1u); }
static void bw_poke32(bw_t *w, size_t bit_pos, uint32_t v)
{
    if ((bit_pos & 31u) || bit_pos / 8u + 4u > sizeof(w->buf)) { g_failures++; return; }
    const size_t off = bit_pos / 8u;
    for (unsigned i = 0; i < 4u; i++) w->buf[off + i] = (uint8_t)(v >> (8u * i));
}
static void bw_raw_magic(bw_t *w) { bw_put(w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u); }
static blk_t bw_begin_block(bw_t *w, unsigned parent_width, uint32_t block_id,
                            unsigned new_width)
{
    blk_t b; b.width = new_width;
    bw_put(w, 1u, parent_width);
    bw_vbr(w, block_id, 8u);
    bw_vbr(w, new_width, 4u);
    bw_align32(w);
    b.len_pos = w->bit;
    b.body_start = w->bit + 32u;
    bw_put(w, 0u, 32u);
    return b;
}
static void bw_end_block(bw_t *w, blk_t b)
{
    bw_put(w, 0u, b.width);
    bw_align32(w);
    bw_poke32(w, b.len_pos, (uint32_t)((w->bit - b.body_start) / 32u));
}
static void bw_rec(bw_t *w, unsigned width, uint32_t code,
                   const uint64_t *ops, uint32_t nops)
{
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, nops, 6u);
    for (uint32_t i = 0; i < nops; i++) bw_vbr(w, ops[i], 6u);
}
static void bw_rec_chars(bw_t *w, unsigned width, uint32_t code, const char *s)
{
    const uint32_t n = (uint32_t)strlen(s);
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (unsigned char)s[i], 6u);
}
static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width);
    bw_vbr(w, nops, 5u);
}
static void bw_def_literal(bw_t *w, uint64_t v) { bw_put(w, 1u, 1u); bw_vbr(w, v, 8u); }
static void bw_def_blob(bw_t *w) { bw_put(w, 0u, 1u); bw_put(w, 5u, 3u); }

typedef struct {
    int version_mode;        /* 0=v2, 1=omit, 2=v1, 3=v3 */
    const char *triple;
    const char *datalayout;
    int type_mode;           /* see emit_type_block */
    int module_const_mode;   /* see emit_const_block */
    int metadata_mode;       /* see emit_metadata_block; 11=omit block */
    int function_mode;       /* see emit_function_block */
    int func_rec_mode;       /* see emit_function_record */
    int strtab_mode;         /* 0=normal,1=omit,2=bad offset,3=size0,4=space name */
    int extra_module_code;   /* nonzero -> emit unknown module record */
    int add_second_function;
} fixture_t;

static fixture_t base_fixture(void)
{
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.triple = "air64-apple-macosx15.0.0";
    return f;
}

static void emit_type_block(bw_t *w, int mode)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t one[1];
    if (mode == 6) {
        /* Item 339 raised the measured type-table budget; keep this negative
         * test on the real over-budget boundary (NUM_ENTRY > budget). */
        const unsigned over = NVMTL_AIR_SEM_MAX_TYPES + 1u;
        one[0] = over; bw_rec(w, 2u, 1u, one, 1u);
        uint64_t z[1] = { 0u };
        for (unsigned i = 0; i < over; i++) bw_rec(w, 2u, 25u, z, 1u);
    } else {
        one[0] = (mode == 7) ? 4u : 5u;
        bw_rec(w, 2u, 1u, one, 1u);
        if (mode == 3) {
            uint64_t bad[1] = { 0u };
            bw_rec(w, 2u, 99u, bad, 1u);
        } else if (mode == 4) {
            bw_rec(w, 2u, 3u, NULL, 0u);
        } else {
            bw_rec(w, 2u, 2u, NULL, 0u); /* type 0: void */
            uint64_t z[1] = { 0u };
            bw_rec(w, 2u, 25u, z, 1u); /* type 1: ptr */
            uint64_t iw[1] = { (mode == 2) ? 128u : 32u };
            bw_rec(w, 2u, 7u, iw, 1u); /* type 2: i32 (or i128) */
            if (mode != 2 && mode != 4) {
                uint64_t fty[3] = { (mode == 5) ? 1u : 0u, 2u, (mode == 1) ? 9u : 2u };
                bw_rec(w, 2u, 21u, fty, 3u); /* type 3: i32(i32) */
                uint64_t vty[3] = { 0u, 0u, 2u };
                bw_rec(w, 2u, 21u, vty, 3u); /* type 4: void(i32) */
            }
        }
    }
    bw_end_block(w, b);
}

static void emit_const_block(bw_t *w, int mode)
{
    blk_t b = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t ty[1];
    if (mode != 1) {
        ty[0] = (mode == 2) ? 0u : 2u;
        bw_rec(w, 2u, 1u, ty, 1u);
    }
    if (mode == 3) {
        uint64_t z[1] = { 0u };
        bw_rec(w, 2u, 99u, z, 1u);
    } else if (mode == 4) {
        uint64_t z[1] = { 0u };
        bw_rec(w, 2u, 5u, z, 1u);
    } else {
        uint64_t zero[1] = { 0u };
        bw_rec(w, 2u, 4u, zero, 1u);
    }
    bw_end_block(w, b);
}

static void emit_string_md(bw_t *w, const char *s)
{
    bw_rec_chars(w, 2u, 1u, s);
}
static void emit_value_md(bw_t *w, uint64_t ty, uint64_t vid)
{
    uint64_t ops[2] = { ty, vid };
    bw_rec(w, 2u, 2u, ops, 2u);
}
static void emit_node_md(bw_t *w, const uint64_t *ops, uint32_t n)
{
    bw_rec(w, 2u, 3u, ops, n);
}

static void emit_metadata_block(bw_t *w, int mode)
{
    blk_t b = bw_begin_block(w, 2u, 15u, 2u);
    if (mode == 1) {
        emit_string_md(w, "air.simdgroup_matrix_8x8");
        bw_end_block(w, b);
        return;
    }
    if (mode == 6) {
        uint64_t z[1] = { 0u };
        bw_rec(w, 2u, 99u, z, 1u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 7) {
        uint64_t z[2] = { 1u, 2u };
        bw_rec(w, 2u, 35u, z, 2u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 13) {
        for (unsigned i = 0; i < 33u; i++) emit_string_md(w, "x");
        bw_end_block(w, b);
        return;
    }
    emit_string_md(w, "air.arg_type_name");
    emit_string_md(w, "uint");
    emit_string_md(w, "air.arg_name");
    emit_string_md(w, "x");
    if (mode == 2) {
        emit_value_md(w, 2u, 99u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 3) {
        emit_value_md(w, 1u, 1u);
        bw_end_block(w, b);
        return;
    }
    emit_value_md(w, 2u, 1u); /* md4: i32 module const 0 */
    emit_value_md(w, 1u, 0u); /* md5: ptr @kernel */
    if (mode == 4) {
        uint64_t bad[5] = { 99u, 1u, 2u, 3u, 4u };
        emit_node_md(w, bad, 5u);
    } else {
        uint64_t arg[5] = { 5u, 1u, 2u, 3u, 4u };
        emit_node_md(w, arg, 5u); /* md6 arg desc */
    }
    if (mode == 12) emit_node_md(w, NULL, 0u);
    else {
        uint64_t in[1] = { 7u };
        emit_node_md(w, in, 1u); /* md7 inputs */
    }
    emit_node_md(w, NULL, 0u); /* md8 outputs */
    if (mode == 10) {
        uint64_t entry[2] = { 6u, 9u };
        emit_node_md(w, entry, 2u); /* md9 malformed entry */
    } else {
        uint64_t entry[3] = { 6u, 9u, 8u };
        emit_node_md(w, entry, 3u); /* md9 entry */
    }
    if (mode == 5) {
        bw_end_block(w, b);
        return;
    }
    bw_rec_chars(w, 2u, 4u, (mode == 8) ? "llvm.ident" : "air.kernel");
    uint64_t nr[1] = { (mode == 9) ? 99u : 9u };
    bw_rec(w, 2u, 10u, nr, 1u);
    /* Item 440: isolated candidate delta tests for named metadata NAME
     * record 4 air.source_file_name (measured in six real Apple AIR inputs). */
    if (mode == 14 || mode == 16 || mode == 17 ||
        mode == 20) {
        bw_rec_chars(w, 2u, 4u, "air.source_file_name");
        if (mode == 17) {
            /* missing immediate record 10: pending_named must fail closed */
        } else if (mode == 16) {
            uint64_t badref[1] = { 99u };
            bw_rec(w, 2u, 10u, badref, 1u);
        } else {
            uint64_t okref[1] = { 8u };
            bw_rec(w, 2u, 10u, okref, 1u);
        }
        if (mode == 20) {
            /* duplicate name binding must fail closed */
            bw_rec_chars(w, 2u, 4u, "air.source_file_name");
            uint64_t okref2[1] = { 8u };
            bw_rec(w, 2u, 10u, okref2, 1u);
        }
    } else if (mode == 15) {
        bw_rec_chars(w, 2u, 4u, "air.source_file_name.bad");
        uint64_t okref[1] = { 8u };
        bw_rec(w, 2u, 10u, okref, 1u);
    } else if (mode == 18) {
        uint64_t badops[1] = { 0x01u };
        bw_rec(w, 2u, 4u, badops, 1u);
    } else if (mode == 19) {
        char longname[NVMTL_AIR_SEM_MAX_MD_NAME + 1u];
        memset(longname, 'a', NVMTL_AIR_SEM_MAX_MD_NAME);
        longname[NVMTL_AIR_SEM_MAX_MD_NAME] = 0;
        bw_rec_chars(w, 2u, 4u, longname);
    }
    bw_end_block(w, b);
}

static void emit_function_record(bw_t *w, uint64_t type_id, uint64_t name_off,
                                 uint64_t name_size, int mode)
{
    uint64_t ops[19];
    memset(ops, 0, sizeof ops);
    ops[0] = name_off;
    ops[1] = name_size;
    ops[2] = (mode == 1) ? 99u : type_id;
    if (mode == 2) ops[3] = 1u;       /* calling convention */
    if (mode == 3) ops[4] = 1u;       /* declaration only */
    ops[5] = (mode == 4) ? 2u : ((mode == 6) ? 3u : 0u); /* linkage */
    if (mode == 5) ops[6] = 1u;       /* paramattr nonzero */
    bw_rec(w, 2u, 8u, ops, 19u);
}

static void emit_function_block(bw_t *w, int mode)
{
    blk_t b = bw_begin_block(w, 2u, 12u, 2u);
    uint64_t nb[1] = { (mode == 6) ? 2u : 1u };
    bw_rec(w, 2u, 1u, nb, 1u); /* DECLAREBLOCKS */
    if (mode == 1) {
        bw_rec(w, 2u, 10u, NULL, 0u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 6 || mode == 8) {
        bw_end_block(w, b);
        return;
    }
    if (mode == 9) {
        bw_rec(w, 2u, 10u, NULL, 0u);
        bw_end_block(w, b);
        return;
    }
    if (mode != 3) {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        uint64_t ty[1] = { 2u };
        bw_rec(w, 2u, 1u, ty, 1u);
        uint64_t enc = (mode == 2) ? 11u : 84u; /* -5 or 42 sign-rotated */
        uint64_t iv[1] = { enc };
        bw_rec(w, 2u, 4u, iv, 1u);
        bw_end_block(w, cb);
    }
    if (mode == 7) {
        uint64_t call[2] = { 0u, 0u };
        bw_rec(w, 2u, 34u, call, 2u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 4) {
        uint64_t rel[1] = { 0u };
        bw_rec(w, 2u, 10u, rel, 1u);
    } else if (mode == 5) {
        uint64_t rel[1] = { 99u };
        bw_rec(w, 2u, 10u, rel, 1u);
    } else if (mode == 10) {
        uint64_t rel[2] = { 1u, 2u };
        bw_rec(w, 2u, 10u, rel, 2u);
    } else {
        uint64_t rel[1] = { 1u };
        bw_rec(w, 2u, 10u, rel, 1u);
    }
    bw_end_block(w, b);
}

static void emit_strtab_block(bw_t *w, const char *name)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_def_begin(w, 3u, 2u);
    bw_def_literal(w, 1u);
    bw_def_blob(w);
    const size_t n = strlen(name);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)name[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

static void build_fixture(bw_t *w, const fixture_t *f)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    if (f->version_mode == 0) {
        uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u);
    } else if (f->version_mode == 2) {
        uint64_t v[1] = { 1u }; bw_rec(w, 2u, 1u, v, 1u);
    } else if (f->version_mode == 3) {
        uint64_t v[1] = { 3u }; bw_rec(w, 2u, 1u, v, 1u);
    }
    if (f->triple) bw_rec_chars(w, 2u, 2u, f->triple);
    if (f->datalayout) bw_rec_chars(w, 2u, 3u, f->datalayout);
    if (f->extra_module_code) {
        uint64_t z[1] = { 0u };
        bw_rec(w, 2u, (uint32_t)f->extra_module_code, z, 1u);
    }
    emit_type_block(w, f->type_mode);
    const char *name = (f->strtab_mode == 4) ? "bad name" : "kernel";
    uint64_t name_off = (f->strtab_mode == 2) ? 99u : 0u;
    uint64_t name_size = (f->strtab_mode == 3) ? 0u : (uint64_t)strlen(name);
    const uint64_t fn_type = (f->function_mode == 1) ? 4u : 3u;
    emit_function_record(w, fn_type, name_off, name_size, f->func_rec_mode);
    if (f->add_second_function)
        emit_function_record(w, fn_type, name_off, name_size, 0);
    emit_const_block(w, f->module_const_mode);
    if (f->metadata_mode != 11) emit_metadata_block(w, f->metadata_mode);
    emit_function_block(w, f->function_mode);
    bw_end_block(w, mod);
    if (f->strtab_mode != 1) emit_strtab_block(w, name);
}

static int decode(bw_t *w, nvmtl_air_decode_info_t *info,
                  nvmtl_air_sem_module_t *mod, nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic(w->buf, w->bit / 8u, info, mod, err);
}

static const char *expected_base_text =
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "\n"
    "define i32 @kernel(i32 %0) {\n"
    "entry:\n"
    "  ret i32 42\n"
    "}\n"
    "\n"
    "!air.kernel = !{!3}\n"
    "!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"x\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @kernel, !2, !1}\n";

static void test_positive_min_module(void)
{
    fixture_t f = base_fixture();
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    build_fixture(&w, &f);
    CHECK_EQ(decode(&w, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.container_kind, NVMTL_AIR_DECODE_CONTAINER_RAW);
    CHECK_EQ(mod.has_version, 1);
    CHECK_EQ(mod.version, 2u);
    CHECK_EQ(mod.has_triple, 1);
    CHECK(strcmp(mod.triple, "air64-apple-macosx15.0.0") == 0);
    CHECK_EQ(mod.has_datalayout, 0);
    CHECK_EQ(mod.type_count, 5u);
    CHECK_EQ(mod.types[0].kind, NVMTL_AIR_SEM_TYPE_VOID);
    CHECK_EQ(mod.types[1].kind, NVMTL_AIR_SEM_TYPE_POINTER);
    CHECK_EQ(mod.types[1].addrspace, 0u);
    CHECK_EQ(mod.types[2].kind, NVMTL_AIR_SEM_TYPE_INTEGER);
    CHECK_EQ(mod.types[2].int_bits, 32u);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_FUNCTION);
    CHECK_EQ(mod.types[3].ret_type, 2u);
    CHECK_EQ(mod.types[3].param_count, 1u);
    CHECK_EQ(mod.types[3].param_types[0], 2u);
    CHECK_EQ(mod.types[4].kind, NVMTL_AIR_SEM_TYPE_FUNCTION);
    CHECK_EQ(mod.types[4].ret_type, 0u);
    CHECK_EQ(mod.types[4].param_count, 1u);
    CHECK_EQ(mod.types[4].param_types[0], 2u);

    CHECK_EQ(mod.value_count, 2u);
    CHECK_EQ(mod.values[0].kind, NVMTL_AIR_SEM_VALUE_FUNCTION);
    CHECK_EQ(mod.values[0].type_id, 3u);
    CHECK_EQ(mod.values[0].index, 0u);
    CHECK_EQ(mod.values[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
    CHECK_EQ(mod.values[1].type_id, 2u);
    CHECK_EQ(mod.values[1].index, 0u);

    CHECK_EQ(mod.const_count, 2u);
    CHECK_EQ(mod.constants[0].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod.constants[0].type_id, 2u);
    CHECK_EQ(mod.constants[0].bit_width, 32u);
    CHECK_EQ(mod.constants[0].value_id, 1u);
    CHECK_EQ(mod.constants[0].bits, 0u);
    CHECK_EQ(mod.constants[0].signed_value, 0);
    CHECK_EQ(mod.constants[1].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod.constants[1].type_id, 2u);
    CHECK_EQ(mod.constants[1].bit_width, 32u);
    CHECK_EQ(mod.constants[1].value_id, 3u);
    CHECK_EQ(mod.constants[1].bits, 42u);
    CHECK_EQ(mod.constants[1].signed_value, 42);

    CHECK_EQ(mod.func_count, 1u);
    CHECK(strcmp(mod.functions[0].name, "kernel") == 0);
    CHECK_EQ(mod.functions[0].value_id, 0u);
    CHECK_EQ(mod.functions[0].type_id, 3u);
    CHECK_EQ(mod.functions[0].linkage, NVMTL_AIR_SEM_LINK_EXTERNAL);
    CHECK_EQ(mod.functions[0].ret_type, 2u);
    CHECK_EQ(mod.functions[0].param_count, 1u);
    CHECK_EQ(mod.functions[0].param_types[0], 2u);
    CHECK_EQ(mod.functions[0].block_count, 1u);
    CHECK_EQ(mod.functions[0].has_return, 1);
    CHECK_EQ(mod.functions[0].return_void, 0);
    CHECK_EQ(mod.functions[0].return_type_id, 2u);
    CHECK_EQ(mod.functions[0].return_value_id, 3u);
    CHECK_EQ(mod.functions[0].return_const_index, 1u);
    CHECK_EQ(mod.functions[0].return_bits, 42u);
    CHECK_EQ(mod.functions[0].return_signed, 42);

    CHECK_EQ(mod.md_count, 10u);
    CHECK_EQ(mod.metadata[0].kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK(strcmp(mod.metadata[0].string, "air.arg_type_name") == 0);
    CHECK(strcmp(mod.metadata[1].string, "uint") == 0);
    CHECK(strcmp(mod.metadata[2].string, "air.arg_name") == 0);
    CHECK(strcmp(mod.metadata[3].string, "x") == 0);
    CHECK_EQ(mod.metadata[4].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod.metadata[4].value_type_id, 2u);
    CHECK_EQ(mod.metadata[4].value_id, 1u);
    CHECK_EQ(mod.metadata[5].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod.metadata[5].value_type_id, 1u);
    CHECK_EQ(mod.metadata[5].value_id, 0u);
    CHECK_EQ(mod.metadata[6].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod.metadata[6].operand_count, 5u);
    const int32_t exp_arg[5] = { 4, 0, 1, 2, 3 };
    for (int i = 0; i < 5; i++) CHECK_EQ(mod.metadata[6].operands[i], exp_arg[i]);
    CHECK_EQ(mod.metadata[7].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod.metadata[7].operand_count, 1u);
    CHECK_EQ(mod.metadata[7].operands[0], 6);
    CHECK_EQ(mod.metadata[8].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod.metadata[8].operand_count, 0u);
    CHECK_EQ(mod.metadata[9].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod.metadata[9].operand_count, 3u);
    CHECK_EQ(mod.metadata[9].operands[0], 5);
    CHECK_EQ(mod.metadata[9].operands[1], 8);
    CHECK_EQ(mod.metadata[9].operands[2], 7);
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK(strcmp(mod.air_entry_name, "air.kernel") == 0);
    CHECK_EQ(mod.air_entry_node, 9u);
    CHECK_EQ(mod.air_entry_function, 0u);
    CHECK_EQ(mod.air_outputs_node, 8u);
    CHECK_EQ(mod.air_inputs_node, 7u);

    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(text, expected_base_text) == 0);
    CHECK_EQ(len, strlen(expected_base_text));
    char tiny[8];
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, tiny, sizeof tiny, NULL, &err),
             NVMTL_AIR_DECODE_ERR_OVERSIZE);
    CHECK_EQ(tiny[0], 0);
    CHECK_EQ(nvmtl_air_decode_to_text(NULL, text, sizeof text, NULL, &err),
             NVMTL_AIR_DECODE_ERR_ARG);
}

static void test_positive_variants(void)
{
    fixture_t f;
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;

    /* void return */
    f = base_fixture(); f.function_mode = 1;
    build_fixture(&w, &f);
    CHECK_EQ(decode(&w, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.functions[0].type_id, 4u);
    CHECK_EQ(mod.functions[0].ret_type, 0u);
    CHECK_EQ(mod.functions[0].return_void, 1);
    CHECK_EQ(mod.functions[0].return_value_id, NVMTL_AIR_SEM_NO_INDEX);
    CHECK_EQ(mod.const_count, 1u);
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, NULL),
             NVMTL_AIR_DECODE_OK);
    CHECK(strstr(text, "define void @kernel(i32 %0) {\nentry:\n  ret void\n}\n") != NULL);

    /* negative integer constant */
    f = base_fixture(); f.function_mode = 2;
    build_fixture(&w, &f);
    CHECK_EQ(decode(&w, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.functions[0].return_signed, -5);
    CHECK_EQ(mod.functions[0].return_bits, 0xfffffffbULL);
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, NULL),
             NVMTL_AIR_DECODE_OK);
    CHECK(strstr(text, "  ret i32 -5\n") != NULL);

    /* return parameter */
    f = base_fixture(); f.function_mode = 3;
    build_fixture(&w, &f);
    CHECK_EQ(decode(&w, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.const_count, 1u);
    CHECK_EQ(mod.functions[0].return_value_id, 2u);
    CHECK_EQ(mod.functions[0].return_const_index, NVMTL_AIR_SEM_NO_INDEX);
    CHECK_EQ(mod.functions[0].return_type_id, 2u);
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, NULL),
             NVMTL_AIR_DECODE_OK);
    CHECK(strstr(text, "  ret i32 %0\n") != NULL);

    /* internal linkage and datalayout text */
    f = base_fixture(); f.func_rec_mode = 6;
    f.datalayout = "e-p:64:64:64-i32:32:32";
    build_fixture(&w, &f);
    CHECK_EQ(decode(&w, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.functions[0].linkage, NVMTL_AIR_SEM_LINK_INTERNAL);
    CHECK_EQ(mod.has_datalayout, 1);
    CHECK(strcmp(mod.datalayout, "e-p:64:64:64-i32:32:32") == 0);
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, NULL),
             NVMTL_AIR_DECODE_OK);
    CHECK(strstr(text, "target datalayout = \"e-p:64:64:64-i32:32:32\"\n") != NULL);
    CHECK(strstr(text, "define internal i32 @kernel(i32 %0)") != NULL);
}

static void expect_fail(const fixture_t *f, int expect_status, const char *label)
{
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    build_fixture(&w, f);
    const int rc = decode(&w, &info, &mod, &err);
    g_checks++;
    if (rc != expect_status) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s)\n", label,
                rc, nvmtl_air_decode_status_str(rc), expect_status,
                nvmtl_air_decode_status_str(expect_status));
        g_failures++;
    }
}

static void test_negative_cases(void)
{
    fixture_t f;
    f = base_fixture(); f.version_mode = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION, "omit version");
    f = base_fixture(); f.version_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION, "version 1");
    f = base_fixture(); f.version_mode = 3;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION, "version 3");

    f = base_fixture(); f.type_mode = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "bad type param ref");
    f = base_fixture(); f.type_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "i128 type");
    f = base_fixture(); f.type_mode = 3;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, "unknown type record");
    f = base_fixture(); f.type_mode = 4;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "float type");
    f = base_fixture(); f.type_mode = 5;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "vararg function type");
    f = base_fixture(); f.type_mode = 6;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, "type limit");
    f = base_fixture(); f.type_mode = 7;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "type numentry mismatch");

    f = base_fixture(); f.extra_module_code = 99;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, "unknown module record");
    f = base_fixture(); f.add_second_function = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, "second function");
    f = base_fixture(); f.func_rec_mode = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "function bad type ref");
    f = base_fixture(); f.func_rec_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "calling conv");
    f = base_fixture(); f.func_rec_mode = 3;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "declaration only");
    f = base_fixture(); f.func_rec_mode = 4;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "linkage");
    f = base_fixture(); f.func_rec_mode = 5;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "param attr");

    f = base_fixture(); f.module_const_mode = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "constant without settype");
    f = base_fixture(); f.module_const_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "constant void type");
    f = base_fixture(); f.module_const_mode = 3;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, "unknown constant record");
    f = base_fixture(); f.module_const_mode = 4;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "wide integer constant");

    f = base_fixture(); f.function_mode = 4;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "ret rel 0");
    f = base_fixture(); f.function_mode = 5;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "ret rel out of range");
    f = base_fixture(); f.function_mode = 6;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "multiple blocks");
    f = base_fixture(); f.function_mode = 7;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "call instruction");
    f = base_fixture(); f.function_mode = 8;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, "missing ret");
    f = base_fixture(); f.function_mode = 9;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "void ret for i32");
    f = base_fixture(); f.function_mode = 10;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "ret two operands");

    f = base_fixture(); f.metadata_mode = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "matrix unroll marker");
    f = base_fixture(); f.metadata_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "metadata bad value id");
    f = base_fixture(); f.metadata_mode = 3;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "metadata value type mismatch");
    f = base_fixture(); f.metadata_mode = 4;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "metadata node bad ref");
    f = base_fixture(); f.metadata_mode = 5;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "missing named metadata");
    f = base_fixture(); f.metadata_mode = 6;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, "unknown metadata record");
    f = base_fixture(); f.metadata_mode = 7;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "metadata strings record");
    f = base_fixture(); f.metadata_mode = 8;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "unsupported named metadata");
    f = base_fixture(); f.metadata_mode = 9;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "named metadata bad ref");
    f = base_fixture(); f.metadata_mode = 10;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "entry node operand count");
    f = base_fixture(); f.metadata_mode = 11;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "missing metadata block");
    f = base_fixture(); f.metadata_mode = 12;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "empty inputs metadata");
    f = base_fixture(); f.metadata_mode = 13;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, "metadata limit");
    f = base_fixture(); f.metadata_mode = 15;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "unknown source_file_name-like named metadata");
    f = base_fixture(); f.metadata_mode = 16;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "source_file_name named ref out of range");
    f = base_fixture(); f.metadata_mode = 17;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, "source_file_name name without record 10");
    f = base_fixture(); f.metadata_mode = 18;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, "source_file_name name bad char");
    f = base_fixture(); f.metadata_mode = 19;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, "named metadata name too long");
    f = base_fixture(); f.metadata_mode = 20;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, "duplicate source_file_name named metadata");

    f = base_fixture(); f.strtab_mode = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "missing strtab");
    f = base_fixture(); f.strtab_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "strtab name offset");
    f = base_fixture(); f.strtab_mode = 3;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "strtab name size zero");
    f = base_fixture(); f.strtab_mode = 4;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "strtab name invalid char");
}

static void test_source_file_name_named_metadata(void)
{
    fixture_t f = base_fixture();
    f.metadata_mode = 14;
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    build_fixture(&w, &f);
    const size_t n = w.bit / 8u;
    CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, n, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                          &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    int found = 0;
    for (uint32_t i = 0; i < mod.md_named_count; i++) {
        if (strcmp(mod.md_named[i].name, "air.source_file_name") == 0) {
            found++;
            CHECK_EQ(mod.md_named[i].ref_count, 1u);
            CHECK_EQ(mod.md_named_refs[mod.md_named[i].ref_offset], 8u);
        }
    }
    CHECK_EQ(found, 1);
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK(strcmp(mod.air_entry_name, "air.kernel") == 0);
    /* partial truncation of the fixture must still fail closed */
    for (size_t cut = 1u; cut < n; cut += (n / 17u ? n / 17u : 1u)) {
        nvmtl_air_decode_info_t ti;
        nvmtl_air_sem_module_t tm;
        nvmtl_air_decode_error_t te;
        memset(&ti, 0, sizeof ti);
        memset(&tm, 0, sizeof tm);
        memset(&te, 0, sizeof te);
        int trc = nvmtl_air_decode_semantic_ex(w.buf, cut,
                                               NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                               &ti, &tm, &te);
        CHECK(trc != NVMTL_AIR_DECODE_OK);
    }
}

static void test_api_edges(void)
{
    bw_t w;
    fixture_t f = base_fixture();
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    build_fixture(&w, &f);
    const size_t n = w.bit / 8u;
    CHECK_EQ(nvmtl_air_decode_semantic(w.buf, n, NULL, &mod, &err),
             NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(nvmtl_air_decode_semantic(w.buf, n, &info, NULL, &err),
             NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(nvmtl_air_decode_semantic(NULL, n, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(nvmtl_air_decode_semantic(w.buf, 3u, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_TRUNCATED);
    CHECK_EQ(nvmtl_air_decode_semantic(w.buf, (size_t)NVMTL_AIR_DECODE_MAX_INPUT_BYTES + 1u,
                                        &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_OVERSIZE);
    CHECK(nvmtl_air_decode_status_str(NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC) != NULL);
    CHECK(nvmtl_air_decode_status_str(NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK) != NULL);
}

int main(void)
{
    test_positive_min_module();
    test_positive_variants();
    test_negative_cases();
    test_source_file_name_named_metadata();
    test_api_edges();
    if (g_failures) {
        fprintf(stderr, "test_air_decode_semantic: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_air_decode_semantic: OK (%d checks; strictly CPU-only, hand-authored binary fixtures)\n",
           g_checks);
    return 0;
}
