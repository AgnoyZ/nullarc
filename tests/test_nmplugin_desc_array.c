/*
 * Offline regression tests for src/nmplugin/nvmtl_spirv_desc.h.
 *
 * Covers synthetic SPIR-V modules for descriptor arrays (the exact
 * MPSImageBatch layout: sampled OpTypeArray(OpTypeImage, 128) at Binding 96
 * and storage OpTypeArray(OpTypeImage, 128) at Binding 480), scalar
 * bindings, runtime arrays, texel buffers, malformed modules, and the
 * nvmtl_bindtable::chg / copy-mask word arithmetic under ASan/UBSan.
 *
 * With no arguments it also checks the real recognizer .spv files in
 * ~/Library/Caches/nvmtl/spvcache (override with argv[1]). A missing cache
 * is a SKIP unless NVMTL_REQUIRE_REAL_SPV=1.
 *
 * Build: clang -std=c11 -Wall -Wextra -Werror -O1 -g \
 *        -fsanitize=address,undefined -fno-sanitize-recover=all \
 *        -fno-omit-frame-pointer -Isrc/nmplugin \
 *        tests/test_nmplugin_desc_array.c -o build/tests/test_nmplugin_desc_array
 */

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_spirv_desc.h"

static int g_checks, g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_EQ_U32(got, want) do { \
    g_checks++; \
    uint32_t g_ = (uint32_t)(got), w_ = (uint32_t)(want); \
    if (g_ != w_) { g_failures++; fprintf(stderr, "FAIL %s:%d: %s = %u, want %u\n", __FILE__, __LINE__, #got, g_, w_); } \
} while (0)

static int bit64(const uint64_t *m, uint32_t i)
{
    return (int)((m[i >> 6] >> (i & 63)) & 1ull);
}

static int popcount4(const uint64_t m[4])
{
    return __builtin_popcountll(m[0]) + __builtin_popcountll(m[1]) +
           __builtin_popcountll(m[2]) + __builtin_popcountll(m[3]);
}

/* --- SPIR-V assembler ---------------------------------------------------- */

typedef struct {
    uint32_t *w;
    size_t n, cap;
} sbuf;

static void sb_push(sbuf *b, uint32_t v)
{
    if (b->n == b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 128;
        uint32_t *p = (uint32_t *)realloc(b->w, cap * sizeof *p);
        if (!p) {
            fprintf(stderr, "out of memory building a test module\n");
            exit(2);
        }
        b->w = p;
        b->cap = cap;
    }
    b->w[b->n++] = v;
}

static void ins(sbuf *b, uint32_t op, const uint32_t *operands, uint32_t n)
{
    sb_push(b, ((n + 1) << 16) | op);
    for (uint32_t i = 0; i < n; i++) sb_push(b, operands[i]);
}

static void sb_start(sbuf *b, uint32_t bound)
{
    memset(b, 0, sizeof *b);
    sb_push(b, 0x07230203u);
    sb_push(b, 0x00010000u);
    sb_push(b, 0u);
    sb_push(b, bound);
    sb_push(b, 0u);
}

static void em_type_int(sbuf *b, uint32_t id)
{
    const uint32_t o[3] = { id, 32u, 0u };
    ins(b, 21, o, 3);
}

static void em_type_float(sbuf *b, uint32_t id)
{
    const uint32_t o[1] = { id };
    ins(b, 22, o, 1);
}

static void em_type_image(sbuf *b, uint32_t id, uint32_t sampled_type, uint32_t dim, uint32_t sampled)
{
    const uint32_t o[8] = { id, sampled_type, dim, 0u, 0u, 0u, sampled, 0u };
    ins(b, 25, o, 8);
}

static void em_type_sampler(sbuf *b, uint32_t id)
{
    const uint32_t o[1] = { id };
    ins(b, 26, o, 1);
}

static void em_type_struct(sbuf *b, uint32_t id)
{
    const uint32_t o[1] = { id };
    ins(b, 30, o, 1);
}

static void em_type_array(sbuf *b, uint32_t id, uint32_t elem, uint32_t len_id)
{
    const uint32_t o[3] = { id, elem, len_id };
    ins(b, 28, o, 3);
}

static void em_type_runtime_array(sbuf *b, uint32_t id, uint32_t elem)
{
    const uint32_t o[2] = { id, elem };
    ins(b, 29, o, 2);
}

static void em_type_pointer(sbuf *b, uint32_t id, uint32_t storage_class, uint32_t pointee)
{
    const uint32_t o[3] = { id, storage_class, pointee };
    ins(b, 32, o, 3);
}

static void em_constant(sbuf *b, uint32_t type, uint32_t id, uint32_t value)
{
    const uint32_t o[3] = { type, id, value };
    ins(b, 43, o, 3);
}

static void em_variable(sbuf *b, uint32_t type, uint32_t id)
{
    const uint32_t o[3] = { type, id, 0u };   /* UniformConstant */
    ins(b, 59, o, 3);
}

static void em_set(sbuf *b, uint32_t id, uint32_t set)
{
    const uint32_t o[3] = { id, 34u, set };
    ins(b, 71, o, 3);
}

static void em_binding(sbuf *b, uint32_t id, uint32_t binding)
{
    const uint32_t o[3] = { id, 33u, binding };
    ins(b, 71, o, 3);
}

/* A scalar descriptor: OpVariable of a pointer to `pointee`. */
static void em_scalar_var(sbuf *b, uint32_t ptr_id, uint32_t var_id, uint32_t pointee, uint32_t set, uint32_t binding)
{
    em_type_pointer(b, ptr_id, 0u, pointee);
    em_variable(b, ptr_id, var_id);
    em_set(b, var_id, set);
    em_binding(b, var_id, binding);
}

static void sb_free(sbuf *b)
{
    free(b->w);
    memset(b, 0, sizeof *b);
}

/* --- Synthetic module tests --------------------------------------------- */

/* Exact MPSImageBatch convolution layout: storage array 128 at 480 plus
 * sampled array 128 at 96, both set 0. */
static void test_mps_batch_layout(void)
{
    sbuf b;
    sb_start(&b, 64);
    em_type_int(&b, 1);       /* uint */
    em_type_float(&b, 2);
    em_constant(&b, 1, 3, 128u);
    em_type_image(&b, 4, 2, 1u, 2u);   /* storage texture2d */
    em_type_image(&b, 5, 2, 1u, 1u);   /* sampled texture2d */
    em_type_array(&b, 6, 4, 3);
    em_type_array(&b, 7, 5, 3);
    em_type_pointer(&b, 8, 0u, 6);
    em_type_pointer(&b, 9, 0u, 7);
    em_variable(&b, 8, 10);
    em_variable(&b, 9, 11);
    em_set(&b, 10, 0u); em_binding(&b, 10, 480u);
    em_set(&b, 11, 0u); em_binding(&b, 11, 96u);

    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 128u);

    uint64_t m[4];
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    uint64_t want[4] = { 0u, ~0ull << 32, 0xffffffffull, 0u };
    for (int k = 0; k < 4; k++) CHECK(m[k] == want[k]);
    for (uint32_t i = 96; i < 160; i++) CHECK(bit64(m, i) == 1);
    for (uint32_t i = 160; i < 192; i++) CHECK(bit64(m, i) == 0);
    for (uint32_t i = 32; i < 96; i++) CHECK(bit64(m, i) == 0);

    uint64_t tm[4];
    nvmtl_spirv_texel_mask_impl(b.w, b.n * 4, tm);
    for (int k = 0; k < 4; k++) CHECK(tm[k] == 0u);   /* 2D images are not texel buffers */
    sb_free(&b);
}

/* Small arrays: sampled 8 at binding 40 -> bits 40..47 only;
 * storage 4 at binding 482 -> stex_hi == 6. */
static void test_small_arrays(void)
{
    sbuf b;
    sb_start(&b, 32);
    em_type_int(&b, 1);
    em_type_float(&b, 2);
    em_constant(&b, 1, 3, 8u);
    em_constant(&b, 1, 4, 4u);
    em_type_image(&b, 5, 2, 1u, 1u);
    em_type_image(&b, 6, 2, 1u, 2u);
    em_type_array(&b, 7, 5, 3);
    em_type_array(&b, 8, 6, 4);
    em_type_pointer(&b, 9, 0u, 7);
    em_type_pointer(&b, 10, 0u, 8);
    em_variable(&b, 9, 11);
    em_variable(&b, 10, 12);
    em_set(&b, 11, 0u); em_binding(&b, 11, 40u);
    em_set(&b, 12, 0u); em_binding(&b, 12, 482u);

    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 6u);
    uint64_t m[4];
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    uint64_t want[4] = { 0xffull << 40, 0u, 0u, 0u };
    for (int k = 0; k < 4; k++) CHECK(m[k] == want[k]);
    sb_free(&b);
}

/* Arrays of buffers and samplers span their own bands only. */
static void test_buffer_sampler_arrays(void)
{
    sbuf b;
    sb_start(&b, 32);
    em_type_int(&b, 1);
    em_constant(&b, 1, 2, 4u);
    em_type_struct(&b, 3);
    em_type_array(&b, 4, 3, 2);
    em_type_pointer(&b, 5, 0u, 4);
    em_variable(&b, 5, 6);
    em_set(&b, 6, 0u); em_binding(&b, 6, 10u);
    em_type_sampler(&b, 7);
    em_type_array(&b, 8, 7, 2);
    em_type_pointer(&b, 9, 0u, 8);
    em_variable(&b, 9, 10);
    em_set(&b, 10, 0u); em_binding(&b, 10, 162u);

    uint64_t m[4];
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[0] == (0xfull << 10));
    CHECK(m[1] == 0u);
    CHECK(m[2] == (0xfull << 34));   /* 162 - 128 */
    CHECK(m[3] == 0u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 0u);
    sb_free(&b);
}

static void test_runtime_arrays(void)
{
    /* Set 0 runtime array extends to the end of its band. */
    sbuf b;
    sb_start(&b, 32);
    em_type_float(&b, 1);
    em_type_image(&b, 2, 1, 1u, 1u);
    em_type_runtime_array(&b, 3, 2);
    em_type_pointer(&b, 4, 0u, 3);
    em_variable(&b, 4, 5);
    em_set(&b, 5, 0u); em_binding(&b, 5, 100u);
    uint64_t m[4];
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[0] == 0u);
    CHECK(m[1] == (~0ull << 36));    /* 100..127 */
    CHECK(m[2] == 0xffffffffull);    /* 128..159, clamped before samplers */
    CHECK(m[3] == 0u);
    sb_free(&b);

    /* A runtime buffer array stops at the buffer band edge (32). */
    sb_start(&b, 32);
    em_type_int(&b, 1);
    em_type_struct(&b, 2);
    em_type_runtime_array(&b, 3, 2);
    em_type_pointer(&b, 4, 0u, 3);
    em_variable(&b, 4, 5);
    em_set(&b, 5, 0u); em_binding(&b, 5, 10u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[0] == 0xfffffc00ull);    /* 10..31 */
    CHECK(m[1] == 0u && m[2] == 0u && m[3] == 0u);
    sb_free(&b);

    /* Set 2 (bindless heap) is ignored, including its runtime arrays. */
    sb_start(&b, 32);
    em_type_float(&b, 1);
    em_type_image(&b, 2, 1, 1u, 1u);
    em_type_runtime_array(&b, 3, 2);
    em_type_pointer(&b, 4, 0u, 3);
    em_variable(&b, 4, 5);
    em_set(&b, 5, 2u); em_binding(&b, 5, 20u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    for (int k = 0; k < 4; k++) CHECK(m[k] == 0u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 0u);
    sb_free(&b);
}

/* OpTypeArray(OpTypeImage(Dim=Buffer), 4) at binding 40 and 484 marks all
 * four texel-buffer slots in the sampled and storage masks. */
static void test_texel_buffer_arrays(void)
{
    sbuf b;
    sb_start(&b, 32);
    em_type_int(&b, 1);
    em_type_float(&b, 2);
    em_constant(&b, 1, 3, 4u);
    em_type_image(&b, 4, 2, 5u, 1u);   /* Dim = Buffer */
    em_type_array(&b, 5, 4, 3);
    em_type_pointer(&b, 6, 0u, 5);
    em_variable(&b, 6, 7);
    em_set(&b, 7, 0u); em_binding(&b, 7, 40u);
    em_type_image(&b, 8, 2, 5u, 2u);
    em_type_array(&b, 9, 8, 3);
    em_type_pointer(&b, 10, 0u, 9);
    em_variable(&b, 10, 11);
    em_set(&b, 11, 0u); em_binding(&b, 11, 484u);

    uint64_t tm[4];
    nvmtl_spirv_texel_mask_impl(b.w, b.n * 4, tm);
    CHECK(tm[0] == (0xfull << 8));    /* 40..43 -> sampled 8..11 */
    CHECK(tm[1] == 0u);
    CHECK(tm[2] == (0xfull << 4));    /* 484..487 -> storage 4..7 */
    CHECK(tm[3] == 0u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 8u);

    uint64_t m[4];
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[0] == (0xfull << 40));    /* bmask is indexed by binding: 40..43 */
    sb_free(&b);
}

static void test_scalar_bindings(void)
{
    /* Scalar storage textures: hi is base + 1 (480 -> 1, 481 -> 2, 482 -> 3). */
    const uint32_t bases[3] = { 480u, 481u, 482u };
    for (uint32_t k = 0; k < 3; k++) {
        sbuf b;
        sb_start(&b, 32);
        em_type_float(&b, 1);
        em_type_image(&b, 2, 1, 1u, 2u);
        em_scalar_var(&b, 3, 4, 2, 0u, bases[k]);
        CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), k + 1);
        sb_free(&b);
    }

    /* det_128a layout: one storage texture, buffers 27..30, sampler 160,
     * address table 640, and a set-2 heap binding that must stay ignored. */
    sbuf b;
    sb_start(&b, 64);
    em_type_int(&b, 1);
    em_type_float(&b, 2);
    em_type_image(&b, 3, 2, 1u, 2u);
    em_type_struct(&b, 4);
    em_type_sampler(&b, 5);
    em_type_image(&b, 6, 2, 1u, 1u);
    em_type_pointer(&b, 7, 0u, 3); em_variable(&b, 7, 8); em_set(&b, 8, 0u); em_binding(&b, 8, 480u);
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t ptr = 10 + i * 2, var = 11 + i * 2;
        em_type_pointer(&b, ptr, 0u, 4); em_variable(&b, ptr, var);
        em_set(&b, var, 0u); em_binding(&b, var, 27u + i);
    }
    em_type_pointer(&b, 20, 0u, 5); em_variable(&b, 20, 21); em_set(&b, 21, 0u); em_binding(&b, 21, 160u);
    em_type_pointer(&b, 22, 0u, 4); em_variable(&b, 22, 23); em_set(&b, 23, 0u); em_binding(&b, 23, 640u);
    em_type_pointer(&b, 24, 0u, 6); em_variable(&b, 24, 25); em_set(&b, 25, 2u); em_binding(&b, 25, 0u);

    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 1u);
    uint64_t m[4];
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[0] == (0xfull << 27));
    CHECK(m[1] == 0u);
    CHECK(m[2] == (1ull << 32));    /* sampler 160 */
    CHECK(m[3] == 1ull);            /* address table 192 */
    CHECK_EQ_U32((uint32_t)popcount4(m), 6u);
    sb_free(&b);

    /* skip_fetch excludes set 3 as well, and nothing else changes. */
    sb_start(&b, 32);
    em_type_float(&b, 1);
    em_type_image(&b, 2, 1, 1u, 1u);
    em_scalar_var(&b, 3, 4, 2, 3u, 96u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(bit64(m, 96) == 1);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 1) == 1);
    for (int k = 0; k < 4; k++) CHECK(m[k] == 0u);
    sb_free(&b);
}

/* A Binding decoration with no OpVariable behind it falls back to one slot;
 * an OpSpecConstant length uses its default value. */
static void test_decoration_only_and_spec_constant(void)
{
    sbuf b;
    sb_start(&b, 32);
    em_binding(&b, 999u, 482u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 3u);
    uint64_t m[4];
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[0] == 0u && m[1] == 0u && m[2] == 0u && m[3] == 0u);   /* storage band is not in bmask */
    sb_free(&b);

    sb_start(&b, 32);
    em_binding(&b, 999u, 100u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(bit64(m, 100) == 1);
    CHECK_EQ_U32((uint32_t)popcount4(m), 1u);
    sb_free(&b);

    sb_start(&b, 32);
    em_type_int(&b, 1);
    em_type_float(&b, 2);
    {
        const uint32_t o[3] = { 1u, 3u, 8u };
        ins(&b, 50, o, 3);   /* OpSpecConstant %3 = 8 (default) */
    }
    em_type_image(&b, 4, 2, 1u, 1u);
    em_type_array(&b, 5, 4, 3u);
    em_type_pointer(&b, 6, 0u, 5);
    em_variable(&b, 6, 7);
    em_set(&b, 7, 0u); em_binding(&b, 7, 40u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[0] == (0xffull << 40));
    sb_free(&b);
}

static void test_malformed(void)
{
    uint64_t m[4], tm[4];
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(NULL, 0), 0u);
    CHECK(nvmtl_spirv_bmask_x_impl(NULL, 0, m, 0) == 0);
    for (int k = 0; k < 4; k++) CHECK(m[k] == 0u);
    nvmtl_spirv_texel_mask_impl(NULL, 0, tm);
    for (int k = 0; k < 4; k++) CHECK(tm[k] == 0u);

    /* wrong magic / zero bound / bound >= 1<<24 */
    sbuf b;
    sb_start(&b, 16);
    b.w[0] = 0x07230204u;
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 0u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 0);
    sb_free(&b);

    sb_start(&b, 0);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 0);
    sb_free(&b);

    sb_start(&b, 0x01000000u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 0u);
    sb_free(&b);

    /* header only */
    sb_start(&b, 16);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 0u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    sb_free(&b);

    /* truncated instruction: a word count larger than the module */
    sb_start(&b, 16);
    sb_push(&b, (50u << 16) | 71u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 0u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 0);
    nvmtl_spirv_texel_mask_impl(b.w, b.n * 4, tm);
    for (int k = 0; k < 4; k++) CHECK(tm[k] == 0u);
    sb_free(&b);

    /* zero word count */
    sb_start(&b, 16);
    sb_push(&b, (0u << 16) | 71u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 0);
    sb_free(&b);

    /* zero-length array behaves like an unknown length: whole band */
    sb_start(&b, 32);
    em_type_int(&b, 1);
    em_type_float(&b, 2);
    em_constant(&b, 1, 3, 0u);
    em_type_image(&b, 4, 2, 1u, 2u);
    em_type_array(&b, 5, 4, 3);
    em_type_pointer(&b, 6, 0u, 5);
    em_variable(&b, 6, 7);
    em_set(&b, 7, 0u); em_binding(&b, 7, 480u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 128u);
    sb_free(&b);

    /* array length id that has no OpConstant: whole band */
    sb_start(&b, 32);
    em_type_int(&b, 1);
    em_type_float(&b, 2);
    em_type_image(&b, 4, 2, 1u, 1u);
    em_type_array(&b, 5, 4, 9999u);
    em_type_pointer(&b, 6, 0u, 5);
    em_variable(&b, 6, 7);
    em_set(&b, 7, 0u); em_binding(&b, 7, 96u);
    CHECK(nvmtl_spirv_bmask_x_impl(b.w, b.n * 4, m, 0) == 1);
    CHECK(m[1] == (~0ull << 32) && m[2] == 0xffffffffull);
    sb_free(&b);

    /* huge bound with a tiny module: the parser sizes itself by the module,
     * so no giant allocation and no crash */
    sb_start(&b, 0x00ffffffu);
    em_type_float(&b, 1);
    em_type_image(&b, 2, 1, 1u, 2u);
    em_scalar_var(&b, 3, 4, 2, 0u, 480u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4), 1u);
    sb_free(&b);

    /* non-multiple-of-four byte length */
    sb_start(&b, 16);
    em_type_float(&b, 1);
    em_type_image(&b, 2, 1, 1u, 2u);
    em_scalar_var(&b, 3, 4, 2, 0u, 482u);
    CHECK_EQ_U32(nvmtl_spirv_stex_hi_impl(b.w, b.n * 4 - 2), 0u); /* decoration truncated */
    sb_free(&b);
}

/* --- nvmtl_bindtable::chg / copy mask regression ----------------------- */

static void test_bindtable_words(void)
{
    CHECK_EQ_U32(NVMTL_SD_NBIND, 321u);
    CHECK_EQ_U32(NVMTL_SD_STEX_BASE, 193u);
    CHECK_EQ_U32(NVMTL_SD_BIND_WORDS, 6u);

    uint64_t chg[2][NVMTL_SD_BIND_WORDS];
    memset(chg, 0, sizeof chg);

    /* Every binding 0..320 has an in-bounds word. */
    for (uint32_t b = 0; b < NVMTL_SD_NBIND; b++) {
        CHECK((b >> 6) < NVMTL_SD_BIND_WORDS);
        nvmtl_sd_bind_chg_set(chg[0], b);
        CHECK(bit64(chg[0], b) == 1);
    }
    CHECK(!nvmtl_sd_bind_only_buffers(chg[0]));

    /* Only buffer slots 0..31 may reuse a live set in place. */
    memset(chg, 0, sizeof chg);
    for (uint32_t b = 0; b < NVMTL_SD_NBUF; b++) nvmtl_sd_bind_chg_set(chg[0], b);
    CHECK(nvmtl_sd_bind_only_buffers(chg[0]));
    for (uint32_t b = NVMTL_SD_NBUF; b < NVMTL_SD_NBIND; b++) {
        memset(chg, 0, sizeof chg);
        nvmtl_sd_bind_chg_set(chg[0], b);
        CHECK(!nvmtl_sd_bind_only_buffers(chg[0]));
    }

    /* Storage slots 63..127 (bindings 256..320) are word 4/5, not an OOB
     * write into chg[1] or texgen. */
    for (uint32_t j = 63; j < NVMTL_SD_NSTEX; j++) {
        const uint32_t b = NVMTL_SD_STEX_BASE + j;
        memset(chg, 0xA5, sizeof chg);
        memset(chg, 0, sizeof chg);
        nvmtl_sd_bind_chg_set(chg[0], b);
        CHECK((b >> 6) == 4u || (b >> 6) == 5u);
        CHECK(bit64(chg[0], b) == 1);
        CHECK(!nvmtl_sd_bind_only_buffers(chg[0]));
        CHECK(chg[1][0] == 0u);   /* the neighbour set stays untouched */
    }

    /* Copy mask covers lastw + all j < last_hi storage slots and subtracts
     * every changed binding. Storage slots 193..255 share words 0..3 with
     * lastw, so compare bit-by-bit in the pre-storage range. */
    const uint64_t lastw[4] = { 0xdeadbeefcafebabeull, 0x0123456789abcdefull, 0x5555555555555555ull, 0xaaaaaaaaaaaaaaaaull };
    uint64_t cm[NVMTL_SD_BIND_WORDS];
    const uint64_t zero[NVMTL_SD_BIND_WORDS] = { 0, 0, 0, 0, 0, 0 };
    nvmtl_sd_bind_copym(cm, lastw, 128u, zero);
    for (uint32_t i = 0; i <= NVMTL_SD_ADDRESS_BINDING; i++) CHECK(bit64(cm, i) == bit64(lastw, i));
    for (uint32_t j = 0; j < NVMTL_SD_NSTEX; j++) CHECK(bit64(cm, NVMTL_SD_STEX_BASE + j) == 1);

    nvmtl_sd_bind_copym(cm, lastw, 64u, zero);
    for (uint32_t i = 0; i <= NVMTL_SD_ADDRESS_BINDING; i++) CHECK(bit64(cm, i) == bit64(lastw, i));
    for (uint32_t j = 0; j < NVMTL_SD_NSTEX; j++)
        CHECK(bit64(cm, NVMTL_SD_STEX_BASE + j) == (j < 64u ? 1 : 0));

    memset(chg, 0, sizeof chg);
    for (uint32_t j = 63; j < NVMTL_SD_NSTEX; j++) nvmtl_sd_bind_chg_set(chg[0], NVMTL_SD_STEX_BASE + j);
    nvmtl_sd_bind_chg_set(chg[0], 100u);   /* a pre-storage change too */
    nvmtl_sd_bind_copym(cm, lastw, 128u, chg[0]);
    CHECK(bit64(cm, 100) == 0);
    for (uint32_t i = 0; i <= NVMTL_SD_ADDRESS_BINDING; i++)
        if (i != 100) CHECK(bit64(cm, i) == bit64(lastw, i));
    for (uint32_t j = 0; j < 63; j++) CHECK(bit64(cm, NVMTL_SD_STEX_BASE + j) == 1);
    for (uint32_t j = 63; j < NVMTL_SD_NSTEX; j++) CHECK(bit64(cm, NVMTL_SD_STEX_BASE + j) == 0);

    /* NVMTL_COPY_HAS-equivalent indexing is valid for every i < 321. */
    for (uint32_t i = 0; i < NVMTL_SD_NBIND; i++) {
        volatile int has = (int)((cm[i >> 6] >> (i & 63)) & 1ull);
        (void)has;
    }
}

/* --- Real cached recognizer SPIR-V ------------------------------------- */

static char *find_spv(const char *dir, const char *prefix)
{
    DIR *d = opendir(dir);
    if (!d) return NULL;
    char *found = NULL;
    const size_t plen = strlen(prefix);
    struct dirent *de;
    while ((de = readdir(d)) != NULL && !found) {
        if (strncmp(de->d_name, prefix, plen) != 0) continue;
        size_t len = strlen(de->d_name);
        if (len < 4 || strcmp(de->d_name + len - 4, ".spv") != 0) continue;
        size_t need = strlen(dir) + len + 2;
        found = (char *)malloc(need);
        if (!found) break;
        snprintf(found, need, "%s/%s", dir, de->d_name);
    }
    closedir(d);
    return found;
}

static uint32_t *read_words(const char *path, size_t *nbytes)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 20) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint32_t *w = (uint32_t *)malloc((size_t)sz);
    if (!w) { fclose(f); return NULL; }
    size_t got = fread(w, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(w); return NULL; }
    *nbytes = got;
    return w;
}

static int check_real_one(const char *dir, const char *prefix, uint32_t want_hi, const uint64_t want[4],
                          int is_batch, int required)
{
    char *path = find_spv(dir, prefix);
    if (!path) {
        fprintf(stderr, "SKIP real SPV %s* (not cached)\n", prefix);
        return required ? 0 : 1;
    }
    size_t n = 0;
    uint32_t *w = read_words(path, &n);
    if (!w) {
        fprintf(stderr, "FAIL cannot read %s\n", path);
        free(path);
        return 0;
    }
    const uint32_t hi = nvmtl_spirv_stex_hi_impl(w, n);
    uint64_t m[4], tm[4];
    const int ok = nvmtl_spirv_bmask_x_impl(w, n, m, 1);
    nvmtl_spirv_texel_mask_impl(w, n, tm);
    printf("real %s: stex_hi=%u bmask=%016llx %016llx %016llx %016llx popcount=%d ok=%d\n",
           prefix, hi, (unsigned long long)m[0], (unsigned long long)m[1],
           (unsigned long long)m[2], (unsigned long long)m[3], popcount4(m), ok);
    int good = 1;
    if (hi != want_hi) { fprintf(stderr, "FAIL %s: stex_hi %u != %u\n", prefix, hi, want_hi); good = 0; }
    if (!ok) { fprintf(stderr, "FAIL %s: bmask ok=0\n", prefix); good = 0; }
    for (int k = 0; k < 4; k++)
        if (m[k] != want[k]) {
            fprintf(stderr, "FAIL %s: bmask word %d = 0x%016llx, want 0x%016llx\n",
                    prefix, k, (unsigned long long)m[k], (unsigned long long)want[k]);
            good = 0;
        }
    if (is_batch) {
        for (uint32_t i = 96; i < 160; i++) if (!bit64(m, i)) { fprintf(stderr, "FAIL %s: bit %u clear\n", prefix, i); good = 0; break; }
        if (!bit64(m, 160)) { fprintf(stderr, "FAIL %s: sampler 160 clear\n", prefix); good = 0; }
        for (uint32_t i = 27; i <= 30; i++) if (!bit64(m, i)) { fprintf(stderr, "FAIL %s: bit %u clear\n", prefix, i); good = 0; break; }
        for (uint32_t i = 161; i < 192; i++) if (bit64(m, i)) { fprintf(stderr, "FAIL %s: bit %u set (bleed into samplers)\n", prefix, i); good = 0; break; }
        if (popcount4(m) != 69) { fprintf(stderr, "FAIL %s: popcount %d != 69\n", prefix, popcount4(m)); good = 0; }
    }
    for (int k = 0; k < 4; k++)
        if (tm[k] != 0u) { fprintf(stderr, "FAIL %s: texel mask word %d nonzero\n", prefix, k); good = 0; break; }
    free(w);
    free(path);
    return good;
}

static void test_real_cached_spv(const char *dir)
{
    const int required = getenv("NVMTL_REQUIRE_REAL_SPV") && getenv("NVMTL_REQUIRE_REAL_SPV")[0] == '1';
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "SKIP real cached SPIR-V: %s does not exist\n", dir);
        if (required) { g_failures++; fprintf(stderr, "FAIL NVMTL_REQUIRE_REAL_SPV=1 but the cache is absent\n"); }
        return;
    }
    closedir(d);

    static const char *const batch[] = {
        "4a269a1fce00c846", "237179831feee876", "5d3694b71ba05cfa",
        "96be553551d68e97", "67780916c455ac7e",
    };
    const uint64_t batch_mask[4] = { 0x78000000ull, 0xffffffff00000000ull, 0x00000001ffffffffull, 0ull };
    for (size_t i = 0; i < sizeof batch / sizeof batch[0]; i++) {
        g_checks++;
        if (!check_real_one(dir, batch[i], 128u, batch_mask, 1, required)) g_failures++;
    }
    static const struct { const char *prefix; uint32_t hi; uint64_t mask[4]; } scalars[] = {
        { "74cd12efc89e49aa", 1u, { 0x78000000ull, 0ull, 0x0000000100000000ull, 1ull } }, /* det_128a */
        { "228c372705846436", 3u, { 0x3ull, 0ull, 0x0000000300000000ull, 1ull } },        /* VTMTS 482 */
        { "95de28ebebcf6fa0", 2u, { 0x1ull, 0ull, 0x0000000100000000ull, 1ull } },        /* pool1x2 481 */
    };
    for (size_t i = 0; i < sizeof scalars / sizeof scalars[0]; i++) {
        g_checks++;
        if (!check_real_one(dir, scalars[i].prefix, scalars[i].hi, scalars[i].mask, 0, required)) g_failures++;
    }
}

int main(int argc, char **argv)
{
    test_mps_batch_layout();
    test_small_arrays();
    test_buffer_sampler_arrays();
    test_runtime_arrays();
    test_texel_buffer_arrays();
    test_scalar_bindings();
    test_decoration_only_and_spec_constant();
    test_malformed();
    test_bindtable_words();

    const char *home = getenv("HOME");
    char dir[1024];
    if (argc > 1) {
        snprintf(dir, sizeof dir, "%s", argv[1]);
    } else if (home) {
        snprintf(dir, sizeof dir, "%s/Library/Caches/nvmtl/spvcache", home);
    } else {
        dir[0] = 0;
    }
    if (dir[0]) test_real_cached_spv(dir);

    printf("%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
