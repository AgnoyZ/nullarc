/* CPU-only hand-authored P4-2 Track B QuartzCore packed-struct CONST_NULL
 * fragment decode/gateway/strict-compile test suite.
 * Zero Apple binaries; exercises positive and fail-closed negative bitcode. */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_strict_compile.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, fails;

#define CHK(cond, msg) do { \
    checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); \
        fails++; \
    } \
} while (0)

typedef struct { uint8_t buf[65536]; size_t bit; } bw_t;
typedef struct { size_t len_pos; size_t body_start; unsigned width; } blk_t;

static void bw_init(bw_t *w) { memset(w, 0, sizeof *w); }
static void bw_put(bw_t *w, uint64_t v, unsigned n)
{
    if (w->bit + n > sizeof(w->buf) * 8u) { fails++; return; }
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
        if (v) chunk |= (uint64_t)1u << data_bits;
        bw_put(w, chunk, width);
        if (!v) break;
    }
}
static void bw_align32(bw_t *w) { while (w->bit & 31u) bw_put(w, 0, 1u); }
static void bw_poke32(bw_t *w, size_t bit_pos, uint32_t v)
{
    const size_t off = bit_pos / 8u;
    for (unsigned i = 0; i < 4u; i++) w->buf[off + i] = (uint8_t)(v >> (8u * i));
}
static void bw_raw_magic(bw_t *w) { bw_put(w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u); }
static blk_t bw_begin_block(bw_t *w, unsigned parent_width, uint32_t block_id,
                            unsigned new_width)
{
    blk_t b;
    b.width = new_width;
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

enum {
    SHAPE_1F32 = 0,
    SHAPE_2V4F32 = 1,
    SHAPE_1F16 = 2,
    SHAPE_2V4F16 = 3,
    SHAPE_NEG_EMPTY = 4,
    SHAPE_NEG_NAMED = 5,
    SHAPE_NEG_3F32 = 6,
    SHAPE_NEG_I32 = 7
};

static void emit_strtab_block(bw_t *w, const char *name)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    /* Abbrev: literal 1, blob */
    bw_put(w, 2u, 3u);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
    const size_t n = strlen(name);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)name[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

/* Build a minimal AIR v2 fragment module returning a function-local CONST_NULL
 * of the requested struct shape. */
static size_t build_frag_struct_null_bc(bw_t *w, int shape, const char *entry_name)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 4u); /* MODULE_BLOCK */

    /* MODULE_CODE_VERSION = 2 (record 1), MODULE_CODE_TRIPLE (record 2) */
    {
        uint64_t ops[1] = { 2u };
        bw_rec(w, mod.width, 1u, ops, 1u);
        bw_rec_chars(w, mod.width, 2u, "air64_v28-apple-macosx26.7.0");
    }

    /* TYPE_BLOCK_ID_NEW = 17 */
    {
        blk_t tb = bw_begin_block(w, mod.width, 17u, 4u);
        /* Type table:
         * 0: void
         * 1: i32
         * 2: float
         * 3: half
         * 4: <4 x float>
         * 5: <4 x half>
         * 6: struct (depends on shape)
         * 7: fn () -> type 6
         * 8: opaque ptr (addrspace 0)
         */
        uint64_t nentry[1] = { 9u };
        bw_rec(w, tb.width, 1u, nentry, 1u); /* TYPE_CODE_NUMENTRY */
        bw_rec(w, tb.width, 2u, NULL, 0u);   /* 0: VOID */
        { uint64_t op[1] = { 32u }; bw_rec(w, tb.width, 7u, op, 1u); }   /* 1: INTEGER i32 */
        bw_rec(w, tb.width, 3u, NULL, 0u);   /* 2: FLOAT */
        bw_rec(w, tb.width, 10u, NULL, 0u);  /* 3: HALF */
        { uint64_t op[2] = { 4u, 2u }; bw_rec(w, tb.width, 12u, op, 2u); } /* 4: <4 x float> */
        { uint64_t op[2] = { 4u, 3u }; bw_rec(w, tb.width, 12u, op, 2u); } /* 5: <4 x half> */

        /* 6: STRUCT_ANON (18) or STRUCT_NAME (19) + STRUCT_NAMED (20) */
        if (shape == SHAPE_1F32) {
            uint64_t op[2] = { 1u, 2u }; /* isPacked=1, float */
            bw_rec(w, tb.width, 18u, op, 2u);
        } else if (shape == SHAPE_2V4F32) {
            uint64_t op[3] = { 1u, 4u, 4u }; /* isPacked=1, <4 x float>, <4 x float> */
            bw_rec(w, tb.width, 18u, op, 3u);
        } else if (shape == SHAPE_1F16) {
            uint64_t op[2] = { 1u, 3u }; /* isPacked=1, half */
            bw_rec(w, tb.width, 18u, op, 2u);
        } else if (shape == SHAPE_2V4F16) {
            uint64_t op[3] = { 1u, 5u, 5u }; /* isPacked=1, <4 x half>, <4 x half> */
            bw_rec(w, tb.width, 18u, op, 3u);
        } else if (shape == SHAPE_NEG_EMPTY) {
            uint64_t op[1] = { 1u }; /* isPacked=1, 0 fields */
            bw_rec(w, tb.width, 18u, op, 1u);
        } else if (shape == SHAPE_NEG_NAMED) {
            bw_rec_chars(w, tb.width, 19u, "frag_out");
            uint64_t op[2] = { 1u, 2u };
            bw_rec(w, tb.width, 20u, op, 2u);
        } else if (shape == SHAPE_NEG_3F32) {
            uint64_t op[4] = { 1u, 2u, 2u, 2u };
            bw_rec(w, tb.width, 18u, op, 4u);
        } else { /* SHAPE_NEG_I32 */
            uint64_t op[2] = { 1u, 1u };
            bw_rec(w, tb.width, 18u, op, 2u);
        }

        /* 7: TYPE_CODE_FUNCTION (21): [vararg=0, ret=6] */
        { uint64_t op[2] = { 0u, 6u }; bw_rec(w, tb.width, 21u, op, 2u); }
        /* 8: TYPE_CODE_OPAQUE_POINTER (25): [addrspace=0] */
        { uint64_t op[1] = { 0u }; bw_rec(w, tb.width, 25u, op, 1u); }
        bw_end_block(w, tb);
    }

    /* MODULE_CODE_FUNCTION (8): 19 ops with strtab offset/len */
    {
        uint64_t fn[19];
        memset(fn, 0, sizeof fn);
        fn[0] = 0u;
        fn[1] = (uint64_t)strlen(entry_name);
        fn[2] = 7u; /* fn_ty */
        bw_rec(w, mod.width, 8u, fn, 19u);
    }

    /* Module CONSTANTS_BLOCK_ID = 11: i32 0 (vid=1) and i32 1 (vid=2) for RT indices */
    {
        blk_t cb = bw_begin_block(w, mod.width, 11u, 4u);
        { uint64_t op[1] = { 1u }; bw_rec(w, cb.width, 1u, op, 1u); } /* SETTYPE i32 */
        { uint64_t op[1] = { 0u }; bw_rec(w, cb.width, 4u, op, 1u); } /* i32 0 -> vid 1 */
        { uint64_t op[1] = { 2u }; bw_rec(w, cb.width, 4u, op, 1u); } /* i32 1 (signed 1<<1=2) -> vid 2 */
        bw_end_block(w, cb);
    }

    /* METADATA_BLOCK_ID = 15: air.fragment + air.render_target metadata */
    {
        blk_t md = bw_begin_block(w, mod.width, 15u, 4u);
        const char *tname = (shape == SHAPE_2V4F32) ? "float4" :
                            (shape == SHAPE_2V4F16) ? "half4" :
                            (shape == SHAPE_1F16) ? "half" : "float";
        /* MD 0: "air.render_target" */
        bw_rec_chars(w, md.width, 1u, "air.render_target");
        /* MD 1: i32 0 (vid=1) */
        { uint64_t op[2] = { 1u, 1u }; bw_rec(w, md.width, 2u, op, 2u); }
        /* MD 2: "air.arg_type_name" */
        bw_rec_chars(w, md.width, 1u, "air.arg_type_name");
        /* MD 3: type name */
        bw_rec_chars(w, md.width, 1u, tname);
        /* MD 4: RT 0 node [0, 1, 2, 3] -> 1-based [1, 2, 3, 4] */
        { uint64_t op[4] = { 1u, 2u, 3u, 4u }; bw_rec(w, md.width, 3u, op, 4u); }
        /* MD 5: i32 1 (vid=2) */
        { uint64_t op[2] = { 1u, 2u }; bw_rec(w, md.width, 2u, op, 2u); }
        /* MD 6: RT 1 node [0, 5, 2, 3] -> 1-based [1, 6, 3, 4] */
        { uint64_t op[4] = { 1u, 6u, 3u, 4u }; bw_rec(w, md.width, 3u, op, 4u); }
        /* MD 7: output list ([MD 4] or [MD 4, MD 6]) */
        if (shape == SHAPE_2V4F32 || shape == SHAPE_2V4F16) {
            uint64_t op[2] = { 5u, 7u };
            bw_rec(w, md.width, 3u, op, 2u);
        } else {
            uint64_t op[1] = { 5u };
            bw_rec(w, md.width, 3u, op, 1u);
        }
        /* MD 8: empty input list [] */
        bw_rec(w, md.width, 3u, NULL, 0u);
        /* MD 9: METADATA_VALUE(2) pointing to function 0 (type=8 ptr, val=0) */
        { uint64_t op[2] = { 8u, 0u }; bw_rec(w, md.width, 2u, op, 2u); }
        /* MD 10: air.fragment entry node [MD 9, MD 7, MD 8] -> 1-based [10, 8, 9] */
        { uint64_t op[3] = { 10u, 8u, 9u }; bw_rec(w, md.width, 3u, op, 3u); }
        /* NAMED_NODE: METADATA_NAME(4) "air.fragment", METADATA_NAMED_NODE(10) [10] (0-based!) */
        bw_rec_chars(w, md.width, 4u, "air.fragment");
        { uint64_t op[1] = { 10u }; bw_rec(w, md.width, 10u, op, 1u); }
        bw_end_block(w, md);
    }

    /* FUNCTION_BLOCK_ID = 12 */
    {
        blk_t fb = bw_begin_block(w, mod.width, 12u, 4u);
        /* DECLAREBLOCKS (1) = [1] */
        { uint64_t op[1] = { 1u }; bw_rec(w, fb.width, 1u, op, 1u); }

        /* CONSTANTS_BLOCK_ID = 11 (function-local CONST_NULL of type 6, vid=3) */
        {
            blk_t cb = bw_begin_block(w, fb.width, 11u, 4u);
            { uint64_t op[1] = { 6u }; bw_rec(w, cb.width, 1u, op, 1u); } /* CST_CODE_SETTYPE */
            bw_rec(w, cb.width, 2u, NULL, 0u);                            /* CST_CODE_NULL */
            bw_end_block(w, cb);
        }

        /* FUNC_CODE_INST_RET (10): relative value id = 1 (next_val=4, local const=3 -> rel=1) */
        { uint64_t op[1] = { 1u }; bw_rec(w, fb.width, 10u, op, 1u); }
        bw_end_block(w, fb);
    }

    bw_end_block(w, mod);
    emit_strtab_block(w, entry_name);
    return w->bit / 8u;
}

static void check_positive(int shape, const char *name, const char *expect_sig, int run_compile)
{
    bw_t w;
    size_t len = build_frag_struct_null_bc(&w, shape, name);
    CHK(len > 0u, "positive bitcode non-empty");

    nvmtl_air_decode_info_t info;
    memset(&info, 0, sizeof info);
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    CHK(mod != NULL, "alloc sem module");
    nvmtl_air_decode_error_t derr;
    memset(&derr, 0, sizeof derr);
    int drc = nvmtl_air_decode_semantic_ex(
        w.buf, len,
        NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
        &info, mod, &derr);
    if (drc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "  [%s] decode failed rc=%d blk=%u rec=%u\n",
                name, drc, derr.block_id, derr.record_code);
    }
    CHK(drc == NVMTL_AIR_DECODE_OK, "positive decode OK");

    char text[16384];
    size_t tlen = 0u;
    int trc = nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &derr);
    CHK(trc == NVMTL_AIR_DECODE_OK && tlen > 0u, "positive text OK");
    CHK(strstr(text, expect_sig) != NULL, "positive text has expected signature");
    CHK(strstr(text, "zeroinitializer") != NULL, "positive text has zeroinitializer");

    nvmtl_air_gateway_result_t gres;
    nvmtl_air_gateway_diag_t gdiag;
    memset(&gres, 0, sizeof gres);
    memset(&gdiag, 0, sizeof gdiag);
    int grc = nullarc_air_gateway_bytes_to_text_auto(
        w.buf, len, 0u, NULL, NULL, 0u, &gres, &gdiag);
    if (grc != NVMTL_AIR_GATEWAY_OK) {
        fprintf(stderr, "  [%s] gateway failed rc=%d guard=%u dec=%d\n",
                name, grc, gdiag.guard_reason, gdiag.decode_status);
    }
    CHK(grc == NVMTL_AIR_GATEWAY_OK, "positive gateway OK");
    CHK(gres.stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "positive gateway fragment stage");
    nullarc_air_gateway_free(&gres);

    if (run_compile) {
        nvmtl_air_strict_compile_result_t cres;
        memset(&cres, 0, sizeof cres);
        int crc = nvmtl_air_strict_compile_expected(
            w.buf, len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, name, NULL, 0u, &cres);
        if (crc != 0) {
            fprintf(stderr, "  [%s] strict_compile failed rc=%d native=%d err=%s\n",
                    name, crc, cres.native_status, cres.native_error);
        }
        CHK(crc == 0, "positive strict compile OK");
        CHK(cres.native_status == 0, "positive native status 0");
        CHK(cres.native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS, "positive native graphics kind");
        CHK(cres.graphics.isa_bytes > 0u, "positive GFX11 ISA > 0");
        nvmtl_air_strict_compile_result_free(&cres);
    }
    free(mod);
}

static void check_negative(int shape, const char *name, int expect_decode_fail)
{
    bw_t w;
    size_t len = build_frag_struct_null_bc(&w, shape, name);
    CHK(len > 0u, "negative bitcode non-empty");

    nvmtl_air_decode_info_t info;
    memset(&info, 0, sizeof info);
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    CHK(mod != NULL, "alloc sem module neg");
    nvmtl_air_decode_error_t derr;
    memset(&derr, 0, sizeof derr);
    int drc = nvmtl_air_decode_semantic_ex(
        w.buf, len,
        NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
        &info, mod, &derr);
    if (expect_decode_fail) {
        CHK(drc != NVMTL_AIR_DECODE_OK, "negative decode rejected fail-closed");
    }

    nvmtl_air_gateway_result_t gres;
    nvmtl_air_gateway_diag_t gdiag;
    memset(&gres, 0, sizeof gres);
    memset(&gdiag, 0, sizeof gdiag);
    int grc = nullarc_air_gateway_bytes_to_text_auto(
        w.buf, len, 0u, NULL, NULL, 0u, &gres, &gdiag);
    CHK(grc != NVMTL_AIR_GATEWAY_OK, "negative gateway rejected fail-closed");
    nullarc_air_gateway_free(&gres);
    free(mod);
}

int main(void)
{
    /* Strict ABI invariants */
    CHK(sizeof(nvmtl_air_sem_module_t) == 1241496u, "sizeof(nvmtl_air_sem_module_t) == 1241496");
    CHK(sizeof(nvmtl_air_sem_function_t) == 7472u, "sizeof(nvmtl_air_sem_function_t) == 7472");
    CHK(sizeof(nvmtl_air_sem_inst_t) == 84u, "sizeof(nvmtl_air_sem_inst_t) == 84");
    CHK(NVMTL_AIR_SEM_MAX_INSTRS == 16u, "NVMTL_AIR_SEM_MAX_INSTRS == 16");
    CHK(NVMTL_AIR_SEM_MAX_BLOCKS == 8u, "NVMTL_AIR_SEM_MAX_BLOCKS == 8");

    const char *dylib = getenv("NULLARC_AIR_NIR_DYLIB");
    const int run_compile = (dylib != NULL && dylib[0] != '\0');

    check_positive(SHAPE_1F32,   "frag_clear_1f",   "define <{ float }> @frag_clear_1f()", run_compile);
    check_positive(SHAPE_2V4F32, "frag_clear_2v4f", "define <{ <4 x float>, <4 x float> }> @frag_clear_2v4f()", run_compile);
    check_positive(SHAPE_1F16,   "frag_clear_1h",   "define <{ half }> @frag_clear_1h()", run_compile);
    check_positive(SHAPE_2V4F16, "frag_clear_2v4h", "define <{ <4 x half>, <4 x half> }> @frag_clear_2v4h()", run_compile);

    check_negative(SHAPE_NEG_EMPTY, "frag_neg_empty", 1);
    check_negative(SHAPE_NEG_NAMED, "frag_neg_named", 0);
    check_negative(SHAPE_NEG_3F32,  "frag_neg_3f",    0);
    check_negative(SHAPE_NEG_I32,   "frag_neg_i32",   0);

    if (fails != 0) {
        fprintf(stderr, "test_p4_2_qc_const_decode: FAILED (%d/%d)\n", fails, checks);
        return 1;
    }
    printf("test_p4_2_qc_const_decode: OK (%d checks, compile=%s)\n",
           checks, run_compile ? "enabled" : "decode+gateway-only");
    return 0;
}
