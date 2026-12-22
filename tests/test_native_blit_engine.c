/*
 * Offline ASan + UBSan unit tests for Item 187 (P8-2):
 * Standalone Native Metal Blit, Texture Copy & Mipmap Engine.
 *
 * CPU only. Zero GPU submissions, zero IOKit/Metal/Vulkan calls, zero live
 * system edits. Synthetic MIT fixtures only.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_blit.h"

/* These suites cover the offline 16-dword compute-blit descriptor planner and the CP-DMA
 * engine; the live bus rejects the unverified planner (no blit shader ISA exists), so the
 * legacy planner assertions opt in explicitly here. The dedicated W12-NM1 safety suite
 * tests the default hardware-safe mode with the flag left at 0. */
static inline nvmtl_native_blit_status nblit_test_init(nvmtl_native_blit_ctx *ctx,
                                                       uint32_t *ib, size_t cap)
{
    nvmtl_native_blit_status st = nvmtl_nblit_init(ctx, ib, cap);
    if (st == NVMTL_NBLIT_OK) ctx->allow_unverified_compute_plan = 1;
    return st;
}
#define nvmtl_nblit_init nblit_test_init

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_U32(a, b) do { \
    g_checks++; \
    const uint32_t a_ = (uint32_t)(a), b_ = (uint32_t)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == 0x%08X (%u), expected 0x%08X (%u)\n", \
                __FILE__, __LINE__, #a, a_, a_, b_, b_); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
    g_checks++; \
    const uint64_t a_ = (uint64_t)(a), b_ = (uint64_t)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == %llu (0x%llx), expected %llu (0x%llx)\n", \
                __FILE__, __LINE__, #a, \
                (unsigned long long)a_, (unsigned long long)a_, \
                (unsigned long long)b_, (unsigned long long)b_); \
        g_failures++; \
    } \
} while (0)

#define CHECK_STATUS(expr, want) do { \
    nvmtl_native_blit_status st_ = (expr); \
    g_checks++; \
    if (st_ != (want)) { \
        fprintf(stderr, "FAIL %s:%d: %s -> %s (%d), expected %s (%d)\n", \
                __FILE__, __LINE__, #expr, nvmtl_nblit_status_name(st_), (int)st_, \
                nvmtl_nblit_status_name(want), (int)(want)); \
        g_failures++; \
    } \
} while (0)

#define BUF_VA_A    0x0000000040000000ull
#define BUF_VA_B    0x0000000080000000ull
#define TEX_VA_LIN  0x0000010000000000ull
#define TEX_VA_LIN2 0x0000020000000000ull
#define TEX_VA_TILED 0x0000030000000000ull
#define TEX_VA_TILED2 0x0000040000000000ull
#define TEX_VA_IO   0x0000050000000000ull
#define TEX_VA_IO2  0x0000060000000000ull

/* Compute dispatch dword layout offsets within a 48-dword compute-blit op:
 *   [0..9]   pre barrier pair (10)
 *   [10..14] SET_SH_REG NUM_THREAD (5)
 *   [15..32] SET_SH_REG USER_DATA_0..15 (18: header, reg, 16 descriptor dwords)
 *   [33..37] DISPATCH_DIRECT (5)
 *   [38..47] post barrier pair (10)
 */
#define COMPUTE_DESC_OFF   17u
#define COMPUTE_DISPATCH_OFF 33u

typedef struct {
    nvmtl_native_blit_texture tex;
    nvmtl_native_blit_tex_layout lay0;
    uint8_t *data;
    size_t data_size;
} synth_tex;

static nvmtl_native_blit_buffer make_buf(uint64_t va, uint64_t size)
{
    nvmtl_native_blit_buffer b;
    b.gpu_va = va;
    b.size_bytes = size;
    return b;
}

static nvmtl_native_blit_texture base_tex(uint64_t va, uint32_t w, uint32_t h,
                                          uint32_t mips, nvmtl_native_blit_format fmt)
{
    nvmtl_native_blit_texture t;
    memset(&t, 0, sizeof t);
    t.gpu_va = va;
    t.size_bytes = 64ull * 1024ull * 1024ull;
    t.width = w;
    t.height = h;
    t.depth = 1u;
    t.array_length = 1u;
    t.mip_levels = mips;
    t.sample_count = 1u;
    t.sw_mode = NVMTL_NBLIT_SW_MODE_LINEAR;
    t.flags = 0u;
    t.plane = 0u;
    t.surface_id = 0u;
    t.bytes_per_row = 0u;
    t.bytes_per_image = 0u;
    t.format = fmt;
    t.type = NVMTL_NBLIT_TEX_TYPE_2D;
    return t;
}

static void synth_tex_init(synth_tex *st, nvmtl_native_blit_texture tex)
{
    memset(st, 0, sizeof *st);
    if (tex.size_bytes == 0u) tex.size_bytes = 64ull * 1024ull * 1024ull;
    nvmtl_native_blit_tex_layout lay;
    memset(&lay, 0, sizeof lay);
    nvmtl_native_blit_status s = nvmtl_nblit_texture_layout_get(&tex, 0u, 0u, &lay);
    if (s != NVMTL_NBLIT_OK) {
        fprintf(stderr, "synth_tex_init: layout failed: %s (%d)\n",
                nvmtl_nblit_status_name(s), (int)s);
        g_failures++;
        st->tex = tex;
        st->data = (uint8_t *)calloc(1, 64u);
        st->data_size = 64u;
        return;
    }
    tex.size_bytes = lay.total_size;
    st->lay0 = lay;
    st->tex = tex;
    st->data_size = (size_t)lay.total_size;
    st->data = (uint8_t *)calloc(1, st->data_size ? st->data_size : 1u);
    if (!st->data) {
        fprintf(stderr, "synth_tex_init: OOM\n");
        exit(2);
    }
}

static void synth_tex_free(synth_tex *st)
{
    free(st->data);
    st->data = NULL;
    st->data_size = 0u;
}

static nvmtl_native_blit_tex_layout synth_layout(const synth_tex *st,
                                                 uint32_t slice, uint32_t level)
{
    nvmtl_native_blit_tex_layout lay;
    memset(&lay, 0, sizeof lay);
    nvmtl_native_blit_status s = nvmtl_nblit_texture_layout_get(&st->tex, slice, level, &lay);
    g_checks++;
    if (s != NVMTL_NBLIT_OK) {
        fprintf(stderr, "FAIL %s: synth_layout(%u,%u) -> %s\n",
                __func__, slice, level, nvmtl_nblit_status_name(s));
        g_failures++;
    }
    return lay;
}

static void fill_pattern(uint8_t *buf, size_t n, uint32_t seed)
{
    uint32_t x = seed ? seed : 0x12345678u;
    for (size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(x >> 24);
    }
}

static nvmtl_native_blit_desc decode_dispatch_desc(const uint32_t *ib, size_t dispatch_off)
{
    nvmtl_native_blit_desc d;
    memset(&d, 0, sizeof d);
    nvmtl_native_blit_status st = nvmtl_nblit_decode_desc(ib + dispatch_off + 7u, &d);
    CHECK(st == NVMTL_NBLIT_OK);
    return d;
}

static nvmtl_native_blit_ib_verify_info verify_ok(const uint32_t *ib, size_t dwords)
{
    nvmtl_native_blit_ib_verify_info info;
    memset(&info, 0, sizeof info);
    size_t bad = 123456u;
    nvmtl_native_blit_status st = nvmtl_nblit_verify_ib(ib, dwords, &info, &bad);
    g_checks++;
    if (st != NVMTL_NBLIT_OK) {
        fprintf(stderr, "FAIL %s: verify_ib(%zu) -> %s at %zu\n",
                __func__, dwords, nvmtl_nblit_status_name(st), bad);
        g_failures++;
    }
    return info;
}

static void expect_invalid_ib(const uint32_t *ib, size_t dwords)
{
    nvmtl_native_blit_ib_verify_info info;
    memset(&info, 0, sizeof info);
    size_t bad = 0xDEADBEEFu;
    nvmtl_native_blit_status st = nvmtl_nblit_verify_ib(ib, dwords, &info, &bad);
    g_checks++;
    if (st != NVMTL_NBLIT_ERR_INVALID_IB) {
        fprintf(stderr, "FAIL %s:%d: verify_ib returned %s, expected invalid_ib\n",
                __FILE__, __LINE__, nvmtl_nblit_status_name(st));
        g_failures++;
    }
    CHECK(bad <= dwords);
}

static void expect_invalid_with_word(const uint32_t *ib, size_t dwords,
                                     size_t idx, uint32_t val)
{
    uint32_t *tmp = (uint32_t *)malloc(dwords * sizeof(uint32_t));
    if (!tmp) exit(2);
    memcpy(tmp, ib, dwords * sizeof(uint32_t));
    tmp[idx] = val;
    expect_invalid_ib(tmp, dwords);
    free(tmp);
}

/* ---- 1. Constants, Format Metadata, and Compatibility Classes ------------- */

static void test_constants_and_formats(void)
{
    CHECK_EQ_U32(NVMTL_NBLIT_PKT3_DMA_DATA_HEADER, 0xC0055000u);
    CHECK_EQ_U32(NVMTL_NBLIT_DMA_W1_MEC_COPY_L2, 0x60300000u);
    CHECK_EQ_U32(NVMTL_NBLIT_DMA_W1_MEC_FILL_L2, 0x40300000u);
    CHECK_EQ_U32(NVMTL_NBLIT_DMA_W1_MEC_VALID_MASK, 0x66306000u);
    CHECK_EQ_U32(NVMTL_NBLIT_DMA_W6_ALLOWED_MASK, 0x43FFFFFFu);
    CHECK_EQ_U32(NVMTL_NBLIT_DMA_W6_FORBIDDEN_MASK, 0xBC000000u);
    CHECK_EQ_U32(NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES, 32736u);
    CHECK(NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES <= NVMTL_NBLIT_DMA_TRANSFER_LIMIT_BYTES);
    CHECK(NVMTL_NBLIT_DMA_TRANSFER_LIMIT_BYTES == (1u << 21) - 4u);
    CHECK_EQ_U32(NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH, 0xC0004600u);
    CHECK_EQ_U32(NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH, 0x00000407u);
    CHECK_EQ_U32(NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER, 0xC0065800u);
    CHECK_EQ_U32(NVMTL_NBLIT_GCR_L0_L1_INV, 0x00000380u);
    CHECK_EQ_U32(NVMTL_NBLIT_GCR_FULL_COMPUTE, 0x0000C381u);
    CHECK_EQ_U32(NVMTL_NBLIT_GCR_FULL_WITH_GLM, 0x0000C3B1u);
    CHECK_EQ_U32(NVMTL_NBLIT_PKT3_SET_SH_REG_NUM_THREAD_HEADER, 0xC0037602u);
    CHECK_EQ_U32(NVMTL_NBLIT_PKT3_SET_SH_REG_USER_DATA_HEADER, 0xC0107602u);
    CHECK_EQ_U32(NVMTL_NBLIT_PKT3_DISPATCH_DIRECT_HEADER, 0xC0031502u);
    CHECK_EQ_U32(NVMTL_NBLIT_DISPATCH_INITIATOR_COMPUTE, 0x00008045u);
    CHECK_EQ_U32(NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS, 28u);
    CHECK_EQ_U32(NVMTL_NBLIT_BARRIER_PAIR_DWORDS, 10u);
    CHECK_EQ_U32(NVMTL_NBLIT_TAIL_NOP_WORD, 0xFFFF1000u);

    CHECK_EQ_U32(NVMTL_NBLIT_DESC_MAGIC, 0xA7u);
    CHECK_EQ_U32(NVMTL_NBLIT_DESC_VERSION, 1u);
    CHECK_EQ_U32(NVMTL_NBLIT_DESC_DWORDS, 16u);

    /* Format metadata table pins exact GFX11 IMG_DATA_FORMAT and class codes. */
    struct { nvmtl_native_blit_format f; uint32_t bpb; uint32_t gfx; uint32_t cls;
             uint32_t comp; uint32_t srgb; uint32_t depth; uint32_t integer;
             uint32_t mip_ok; uint32_t bgra; } const exp[] = {
        { NVMTL_NBLIT_FMT_R8_UNORM, 1u, NVMTL_NBLIT_GFX11_FMT_8_UNORM, NVMTL_NBLIT_COPY_CLASS_R8,
          0u, 0u, 0u, 0u, 1u, 0u },
        { NVMTL_NBLIT_FMT_RG8_UNORM, 2u, NVMTL_NBLIT_GFX11_FMT_8_8_UNORM, NVMTL_NBLIT_COPY_CLASS_RG8,
          0u, 0u, 0u, 0u, 1u, 0u },
        { NVMTL_NBLIT_FMT_RGBA8_UNORM, 4u, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_UNORM, NVMTL_NBLIT_COPY_CLASS_RGBA8,
          0u, 0u, 0u, 0u, 1u, 0u },
        { NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB, 4u, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_SRGB, NVMTL_NBLIT_COPY_CLASS_RGBA8,
          0u, 1u, 0u, 0u, 1u, 0u },
        { NVMTL_NBLIT_FMT_BGRA8_UNORM, 4u, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_UNORM, NVMTL_NBLIT_COPY_CLASS_RGBA8,
          0u, 0u, 0u, 0u, 1u, 1u },
        { NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB, 4u, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_SRGB, NVMTL_NBLIT_COPY_CLASS_RGBA8,
          0u, 1u, 0u, 0u, 1u, 1u },
        { NVMTL_NBLIT_FMT_RGBA16_FLOAT, 8u, NVMTL_NBLIT_GFX11_FMT_16_16_16_16_FLOAT, NVMTL_NBLIT_COPY_CLASS_RGBA16F,
          0u, 0u, 0u, 0u, 1u, 0u },
        { NVMTL_NBLIT_FMT_RGBA32_FLOAT, 16u, NVMTL_NBLIT_GFX11_FMT_32_32_32_32_FLOAT, NVMTL_NBLIT_COPY_CLASS_RGBA32F,
          0u, 0u, 0u, 0u, 1u, 0u },
        { NVMTL_NBLIT_FMT_R32_UINT, 4u, NVMTL_NBLIT_GFX11_FMT_32_UINT, NVMTL_NBLIT_COPY_CLASS_R32_UINT,
          0u, 0u, 0u, 1u, 0u, 0u },
        { NVMTL_NBLIT_FMT_R32_FLOAT, 4u, NVMTL_NBLIT_GFX11_FMT_32_FLOAT, NVMTL_NBLIT_COPY_CLASS_R32_FLOAT,
          0u, 0u, 0u, 0u, 1u, 0u },
        { NVMTL_NBLIT_FMT_D32_FLOAT, 4u, NVMTL_NBLIT_GFX11_FMT_32_FLOAT, NVMTL_NBLIT_COPY_CLASS_D32_FLOAT,
          0u, 0u, 1u, 0u, 0u, 0u },
        { NVMTL_NBLIT_FMT_BC1_RGBA_UNORM, 8u, NVMTL_NBLIT_GFX11_FMT_BC1_UNORM, NVMTL_NBLIT_COPY_CLASS_BC1,
          1u, 0u, 0u, 0u, 0u, 0u },
        { NVMTL_NBLIT_FMT_BC3_RGBA_UNORM, 16u, NVMTL_NBLIT_GFX11_FMT_BC3_UNORM, NVMTL_NBLIT_COPY_CLASS_BC3,
          1u, 0u, 0u, 0u, 0u, 0u },
        { NVMTL_NBLIT_FMT_BC7_RGBA_UNORM, 16u, NVMTL_NBLIT_GFX11_FMT_BC7_UNORM, NVMTL_NBLIT_COPY_CLASS_BC7,
          1u, 0u, 0u, 0u, 0u, 0u },
    };
    CHECK(sizeof exp / sizeof exp[0] == (size_t)(NVMTL_NBLIT_FMT_COUNT - 1));
    for (size_t i = 0; i < sizeof exp / sizeof exp[0]; i++) {
        const nvmtl_native_blit_format_info *fi = nvmtl_nblit_format_info(exp[i].f);
        CHECK(fi != NULL);
        if (!fi) continue;
        CHECK_EQ_U32(fi->bytes_per_block, exp[i].bpb);
        CHECK_EQ_U32(fi->gfx11_img_format, exp[i].gfx);
        CHECK_EQ_U32(fi->copy_class, exp[i].cls);
        CHECK_EQ_U32(fi->is_compressed, exp[i].comp);
        CHECK_EQ_U32(fi->is_srgb, exp[i].srgb);
        CHECK_EQ_U32(fi->is_depth_stencil, exp[i].depth);
        CHECK_EQ_U32(fi->is_integer, exp[i].integer);
        CHECK_EQ_U32(fi->mipmap_eligible, exp[i].mip_ok);
        CHECK_EQ_U32(fi->is_bgra, exp[i].bgra);
        CHECK(fi->name != NULL);
    }
    CHECK(nvmtl_nblit_format_info(NVMTL_NBLIT_FMT_INVALID) == NULL);
    CHECK(nvmtl_nblit_format_info(NVMTL_NBLIT_FMT_COUNT) == NULL);

    /* RGBA8 view class: all 4 formats mutually compatible. */
    const nvmtl_native_blit_format rgba8[4] = {
        NVMTL_NBLIT_FMT_RGBA8_UNORM, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB,
        NVMTL_NBLIT_FMT_BGRA8_UNORM, NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB,
    };
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            CHECK(nvmtl_nblit_formats_copy_compatible(rgba8[i], rgba8[j]) == 1);

    /* Same-format compatibility for every valid format. */
    for (uint32_t f = 1u; f < (uint32_t)NVMTL_NBLIT_FMT_COUNT; f++)
        CHECK(nvmtl_nblit_formats_copy_compatible((nvmtl_native_blit_format)f,
                                                  (nvmtl_native_blit_format)f) == 1);

    /* Cross-class and compressed-class mismatches. */
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_RGBA8_UNORM,
                                              NVMTL_NBLIT_FMT_RGBA16_FLOAT) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_RGBA8_UNORM,
                                              NVMTL_NBLIT_FMT_R32_FLOAT) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_R32_UINT,
                                              NVMTL_NBLIT_FMT_R32_FLOAT) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_D32_FLOAT,
                                              NVMTL_NBLIT_FMT_R32_FLOAT) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_R8_UNORM,
                                              NVMTL_NBLIT_FMT_RG8_UNORM) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_BC1_RGBA_UNORM,
                                              NVMTL_NBLIT_FMT_BC3_RGBA_UNORM) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_BC3_RGBA_UNORM,
                                              NVMTL_NBLIT_FMT_BC7_RGBA_UNORM) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_INVALID,
                                              NVMTL_NBLIT_FMT_INVALID) == 0);
    CHECK(nvmtl_nblit_formats_copy_compatible(NVMTL_NBLIT_FMT_COUNT,
                                              NVMTL_NBLIT_FMT_COUNT) == 0);

    /* Status names exist for every status code. */
    for (int s = 0; s <= (int)NVMTL_NBLIT_ERR_UNSUPPORTED_OP; s++)
        CHECK(nvmtl_nblit_status_name((nvmtl_native_blit_status)s) != NULL);
    CHECK(strcmp(nvmtl_nblit_status_name(NVMTL_NBLIT_OK), "ok") == 0);
}

/* ---- 2. Context Init/Reset/Telemetry and Tail NOP Pair -------------------- */

static void test_context_and_tail_nops(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t ib[8];
    memset(ib, 0xCC, sizeof ib);

    CHECK_STATUS(nvmtl_nblit_init(NULL, ib, 8u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, NULL, 8u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 8u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK_EQ_U32(ctx.overflow, 0u);
    CHECK_EQ_U64(nvmtl_nblit_remaining_dwords(&ctx), 8u);
    CHECK(nvmtl_nblit_remaining_dwords(NULL) == 0u);

    nvmtl_native_blit_telemetry tel;
    memset(&tel, 0xAA, sizeof tel);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    const nvmtl_native_blit_telemetry zero_tel = {0};
    CHECK(memcmp(&tel, &zero_tel, sizeof tel) == 0);
    CHECK(nvmtl_nblit_get_telemetry(NULL, &tel) == 0);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, NULL) == 0);

    CHECK_STATUS(nvmtl_nblit_emit_tail_nops(&ctx), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 2u);
    CHECK_EQ_U32(ib[0], 0xFFFF1000u);
    CHECK_EQ_U32(ib[1], 0xFFFF1000u);
    nvmtl_native_blit_ib_verify_info info = verify_ok(ib, 2u);
    CHECK_EQ_U32(info.total_packets, 2u);
    CHECK_EQ_U32(info.nop_packets, 2u);
    CHECK_EQ_U32(info.tail_nop_pairs, 1u);
    CHECK_EQ_U32(info.saw_tail_nop_pair, 1u);
    CHECK_EQ_U32(info.dma_packets, 0u);
    CHECK_EQ_U32(info.barriers_total, 0u);

    /* Capacity exhausted: atomic fail-closed + sticky latch. */
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 2u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_emit_tail_nops(&ctx), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_emit_tail_nops(&ctx), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 2u);
    CHECK_EQ_U32(ctx.overflow, 1u);
    CHECK_EQ_U64(nvmtl_nblit_remaining_dwords(&ctx), 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_invalid_args, 1u);
    /* IB bytes untouched. */
    CHECK_EQ_U32(ib[0], 0xFFFF1000u);
    CHECK_EQ_U32(ib[1], 0xFFFF1000u);

    /* Sticky overflow rejects even valid reset-less ops. */
    nvmtl_native_blit_buffer buf = make_buf(BUF_VA_A, 64u);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, 4u, 0x11u),
                 NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 2u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_invalid_args, 2u);

    nvmtl_nblit_reset(&ctx);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK_EQ_U32(ctx.overflow, 0u);
    CHECK_EQ_U64(nvmtl_nblit_remaining_dwords(&ctx), 2u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK(memcmp(&tel, &zero_tel, sizeof tel) == 0);
    nvmtl_nblit_reset(NULL);

    /* Init with NULL IB + 0 capacity is valid but any emit overflows atomically. */
    CHECK_STATUS(nvmtl_nblit_init(&ctx, NULL, 0u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, 4u, 0x22u),
                 NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK_EQ_U32(ctx.overflow, 1u);

    /* Pure tail pair verification edges. */
    const uint32_t one_tail[1] = { 0xFFFF1000u };
    const uint32_t bad_tail[2] = { 0xFFFF1000u, 0xFFFF1001u };
    const uint32_t three_tail[3] = { 0xFFFF1000u, 0xFFFF1000u, 0xFFFF1000u };
    const uint32_t norm_nop[1] = { 0xC0001000u };
    expect_invalid_ib(one_tail, 1u);
    expect_invalid_ib(bad_tail, 2u);
    expect_invalid_ib(three_tail, 3u);
    expect_invalid_ib(norm_nop, 1u);

    /* Invalid verify arguments. */
    nvmtl_native_blit_ib_verify_info vi;
    size_t bad = 77u;
    CHECK_STATUS(nvmtl_nblit_verify_ib(NULL, 2u, &vi, &bad), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_verify_ib(ib, 0u, &vi, &bad), NVMTL_NBLIT_ERR_ARG);
}

/* ---- 3. fillBuffer -------------------------------------------------------- */

static void test_fill_buffer(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t *ib = (uint32_t *)calloc(2048u, sizeof(uint32_t));
    if (!ib) exit(2);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 2048u), NVMTL_NBLIT_OK);

    const uint64_t buf_size = 4ull * 1024ull * 1024ull;
    nvmtl_native_blit_buffer buf = make_buf(BUF_VA_A, buf_size);

    /* 4-byte aligned single chunk. */
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, 4u, 0xA5u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 17u); /* 1 DMA (7) + barrier pair (10) */
    CHECK_EQ_U32(ib[0], 0xC0055000u);
    CHECK_EQ_U32(ib[1], 0x40300000u);
    CHECK_EQ_U32(ib[2], 0xA5A5A5A5u);
    CHECK_EQ_U32(ib[3], 0x00000000u);
    CHECK_EQ_U32(ib[4], (uint32_t)(BUF_VA_A & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[5], (uint32_t)(BUF_VA_A >> 32));
    CHECK_EQ_U32(ib[6], 4u);
    CHECK_EQ_U32(ib[7], 0xC0004600u);
    CHECK_EQ_U32(ib[8], 0x00000407u);
    CHECK_EQ_U32(ib[9], 0xC0065800u);
    CHECK_EQ_U32(ib[11], 0xFFFFFFFFu);
    CHECK_EQ_U32(ib[12], 0xFFu);
    CHECK_EQ_U32(ib[15], 0x0Au);
    CHECK_EQ_U32(ib[16], 0xC381u);
    nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.dma_packets, 1u);
    CHECK_EQ_U32(info.fill_dma_packets, 1u);
    CHECK_EQ_U32(info.copy_dma_packets, 0u);
    CHECK_EQ_U32(info.barrier_pairs, 1u);
    CHECK_EQ_U32(info.standalone_acquire_mem, 0u);
    CHECK_EQ_U32(info.barriers_total, 1u);
    CHECK_EQ_U32(info.c381_acquire_mem_packets, 1u);
    CHECK_EQ_U64(info.dma_bytes_total, 4u);
    CHECK_EQ_U64(info.fill_dma_bytes_total, 4u);

    nvmtl_native_blit_telemetry tel;
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.fill_ops, 1u);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 1u);
    CHECK_EQ_U64(tel.barriers_emitted, 1u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 4u);

    /* Exact max chunk (32736 bytes) emits one DMA. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 64u, 32736u, 0x00u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 17u);
    CHECK_EQ_U32(ib[2], 0x00000000u);
    CHECK_EQ_U32(ib[6], 32736u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.fill_dma_packets, 1u);
    CHECK_EQ_U64(info.fill_dma_bytes_total, 32736u);

    /* 32740 bytes => 2 chunks: 32736 + 4. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 256u, 32740u, 0xFFu), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 2u * 7u + 10u);
    CHECK_EQ_U32(ib[2], 0xFFFFFFFFu);
    CHECK_EQ_U32(ib[0], 0xC0055000u);
    CHECK_EQ_U32(ib[6], 32736u);
    CHECK_EQ_U32(ib[7], 0xC0055000u);
    CHECK_EQ_U32(ib[8], 0x40300000u);
    CHECK_EQ_U32(ib[11], (uint32_t)((BUF_VA_A + 256u + 32736u) & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[13], 4u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.fill_dma_packets, 2u);
    CHECK_EQ_U64(info.fill_dma_bytes_total, 32740u);
    CHECK_EQ_U32(info.barrier_pairs, 1u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 2u);
    CHECK_EQ_U64(tel.barriers_emitted, 1u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 32740u);

    /* > 2 MiB (transfer limit + 128 bytes): 65 chunks, all <= 32736, contiguous. */
    nvmtl_nblit_reset(&ctx);
    const uint64_t big_len = (uint64_t)NVMTL_NBLIT_DMA_TRANSFER_LIMIT_BYTES + 128u; /* 2097276 % 4 == 0 */
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, big_len, 0x3Cu), NVMTL_NBLIT_OK);
    const uint64_t exp_chunks = 65u;
    CHECK_EQ_U64(ctx.ib_dwords, exp_chunks * 7u + 10u);
    nvmtl_native_blit_ib_verify_info big_info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(big_info.fill_dma_packets, 65u);
    CHECK_EQ_U32(big_info.barrier_pairs, 1u);
    CHECK_EQ_U64(big_info.fill_dma_bytes_total, big_len);
    CHECK_EQ_U64(big_info.dma_bytes_total, big_len);
    uint64_t sum = 0u;
    uint64_t cur_va = BUF_VA_A;
    for (uint64_t c = 0u; c < exp_chunks; c++) {
        const uint32_t *p = ib + c * 7u;
        CHECK_EQ_U32(p[0], 0xC0055000u);
        CHECK_EQ_U32(p[1], 0x40300000u);
        CHECK_EQ_U32(p[2], 0x3C3C3C3Cu);
        CHECK_EQ_U32(p[3], 0u);
        const uint64_t dst = ((uint64_t)p[5] << 32) | (uint64_t)p[4];
        CHECK_EQ_U64(dst, cur_va);
        const uint32_t bc = p[6] & 0x03FFFFFFu;
        CHECK(bc > 0u && bc <= NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES);
        CHECK((bc & 3u) == 0u);
        CHECK_EQ_U32(p[6] & ~NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK, 0u);
        sum += (uint64_t)bc;
        cur_va += (uint64_t)bc;
    }
    CHECK_EQ_U64(sum, big_len);
    CHECK_EQ_U64(cur_va, BUF_VA_A + big_len);
    CHECK_EQ_U32(ib[exp_chunks * 7u], 0xC0004600u);

    /* Unaligned span => compute-fill dispatch (10 + 28 + 10 = 48 dwords). */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 1u, 4u, 0x5Au), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_fill_dispatches, 1u);
    CHECK_EQ_U32(info.dispatch_direct_packets, 1u);
    CHECK_EQ_U32(info.set_sh_reg_packets, 2u);
    CHECK_EQ_U32(info.dma_packets, 0u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK_EQ_U32(info.barriers_total, 2u);
    CHECK_EQ_U32(info.compute_fill_dispatches + info.compute_blit_dispatches, 1u);
    CHECK_EQ_U32(ib[0], 0xC0004600u);
    CHECK_EQ_U32(ib[10], 0xC0037602u);
    CHECK_EQ_U32(ib[15], 0xC0107602u);
    CHECK_EQ_U32(ib[16], 0x240u);
    nvmtl_native_blit_desc d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_FILL);
    CHECK_EQ_U64(d.fill_length, 4u);
    CHECK_EQ_U32(d.fill_value, 0x5Au);
    CHECK_EQ_U64(d.dst_va, BUF_VA_A + 1u);
    CHECK_EQ_U32(d.unaligned_fill, 1u);
    CHECK_EQ_U32(d.src_format, 0u);
    CHECK_EQ_U32(d.dst_format, 0u);
    CHECK_EQ_U32(ib[33], 0xC0031502u);
    CHECK_EQ_U32(ib[34], 1u);
    CHECK_EQ_U32(ib[35], 1u);
    CHECK_EQ_U32(ib[36], 1u);
    CHECK_EQ_U32(ib[37], 0x8045u);
    CHECK_EQ_U32(ib[38], 0xC0004600u);
    CHECK_EQ_U32(ib[47], 0xC381u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.fill_ops, 1u);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 0u);
    CHECK_EQ_U64(tel.barriers_emitted, 2u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 4u);

    /* Unaligned length (66 bytes) => grid_x = ceil(66/64) = 2. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, 66u, 0x77u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_fill_dispatches, 1u);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_FILL);
    CHECK_EQ_U64(d.fill_length, 66u);
    CHECK_EQ_U32(d.unaligned_fill, 1u);
    CHECK_EQ_U32(ib[34], 2u);
    CHECK_EQ_U32(ib[35], 1u);

    /* Invalid arguments (each fail-closed, IB untouched, telemetry bucket++). */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, NULL, 0u, 4u, 1u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, 0u, 1u), NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, buf_size, 1u, 1u), NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, buf_size - 3u, 4u, 1u), NVMTL_NBLIT_ERR_OOB);
    nvmtl_native_blit_buffer bad_buf = make_buf(0u, 64u);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &bad_buf, 0u, 4u, 1u), NVMTL_NBLIT_ERR_ARG);
    bad_buf = make_buf(BUF_VA_A, 0u);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &bad_buf, 0u, 4u, 1u), NVMTL_NBLIT_ERR_ARG);
    bad_buf = make_buf(UINT64_MAX - 15u, 64u);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &bad_buf, 0u, 4u, 1u), NVMTL_NBLIT_ERR_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.fill_ops, 0u);
    CHECK_EQ_U64(tel.rejected_invalid_args, 7u);

    /* Reference evaluator parity and error codes. */
    uint8_t ref_buf[256];
    memset(ref_buf, 0xEE, sizeof ref_buf);
    CHECK_STATUS(nvmtl_nblit_ref_fill_buffer(ref_buf, sizeof ref_buf, 3u, 17u, 0x5Au),
                 NVMTL_NBLIT_OK);
    for (size_t i = 0; i < sizeof ref_buf; i++) {
        const uint8_t want = (i >= 3u && i < 20u) ? 0x5Au : 0xEEu;
        CHECK(ref_buf[i] == want);
    }
    CHECK_STATUS(nvmtl_nblit_ref_fill_buffer(NULL, 16u, 0u, 4u, 1u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_ref_fill_buffer(ref_buf, sizeof ref_buf, 0u, 0u, 1u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_ref_fill_buffer(ref_buf, sizeof ref_buf, 250u, 7u, 1u),
                 NVMTL_NBLIT_ERR_OOB);

    free(ib);
}

/* ---- 4. copyFromBuffer:toBuffer: ----------------------------------------- */

static void test_copy_buffer(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t *ib = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    if (!ib) exit(2);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 4096u), NVMTL_NBLIT_OK);

    const uint64_t size_bytes = 4ull * 1024ull * 1024ull;
    nvmtl_native_blit_buffer src_buf = make_buf(BUF_VA_A, size_bytes);
    nvmtl_native_blit_buffer dst_buf = make_buf(BUF_VA_B, size_bytes);

    const uint64_t sizes[] = { 1u, 3u, 7u, 4u, 16u, 4096u, 32736u, 32737u,
                               1024u * 1024u, (2u * 1024u * 1024u) + 17u };
    uint64_t total_expected_bytes = 0u;
    uint64_t total_expected_chunks = 0u;
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        nvmtl_nblit_reset(&ctx);
        const uint64_t sz = sizes[i];
        CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &src_buf, 128u, &dst_buf, 256u, sz),
                     NVMTL_NBLIT_OK);
        const uint64_t chunks = (sz / 32736u) + ((sz % 32736u) != 0u ? 1u : 0u);
        CHECK_EQ_U64(ctx.ib_dwords, chunks * 7u + 10u);
        nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx.ib_dwords);
        CHECK_EQ_U32(info.dma_packets, chunks);
        CHECK_EQ_U32(info.copy_dma_packets, chunks);
        CHECK_EQ_U32(info.fill_dma_packets, 0u);
        CHECK_EQ_U64(info.copy_dma_bytes_total, sz);
        CHECK_EQ_U64(info.dma_bytes_total, sz);
        CHECK_EQ_U32(info.barrier_pairs, 1u);
        CHECK_EQ_U32(info.standalone_acquire_mem, 0u);
        CHECK_EQ_U32(info.barriers_total, 1u);

        uint64_t sum = 0u;
        uint64_t cur_src = BUF_VA_A + 128u;
        uint64_t cur_dst = BUF_VA_B + 256u;
        for (uint64_t c = 0u; c < chunks; c++) {
            const uint32_t *p = ib + c * 7u;
            CHECK_EQ_U32(p[0], 0xC0055000u);
            CHECK_EQ_U32(p[1], 0x60300000u);
            const uint64_t sva = ((uint64_t)p[3] << 32) | (uint64_t)p[2];
            const uint64_t dva = ((uint64_t)p[5] << 32) | (uint64_t)p[4];
            CHECK_EQ_U64(sva, cur_src);
            CHECK_EQ_U64(dva, cur_dst);
            const uint32_t bc = p[6] & 0x03FFFFFFu;
            CHECK(bc > 0u && bc <= NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES);
            CHECK_EQ_U32(p[6] & NVMTL_NBLIT_DMA_W6_RAW_WAIT_BIT, 0u);
            sum += (uint64_t)bc;
            cur_src += (uint64_t)bc;
            cur_dst += (uint64_t)bc;
        }
        CHECK_EQ_U64(sum, sz);
        CHECK_EQ_U32(ib[chunks * 7u], 0xC0004600u);
        nvmtl_native_blit_telemetry tel;
        CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
        CHECK_EQ_U64(tel.buf_to_buf_ops, 1u);
        CHECK_EQ_U64(tel.dma_chunks_emitted, chunks);
        CHECK_EQ_U64(tel.barriers_emitted, 1u);
        CHECK_EQ_U64(tel.bytes_transferred_total, sz);
        total_expected_bytes += sz;
        total_expected_chunks += chunks;
    }
    CHECK(total_expected_bytes > 0u && total_expected_chunks > 0u);

    /* Same-buffer disjoint copy: RAW_WAIT on first chunk only. */
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_buffer same = make_buf(BUF_VA_A, 200000u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &same, 0u, &same, 100000u, 40000u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 2u * 7u + 10u);
    CHECK((ib[6] & NVMTL_NBLIT_DMA_W6_RAW_WAIT_BIT) != 0u);
    CHECK((ib[13] & NVMTL_NBLIT_DMA_W6_RAW_WAIT_BIT) == 0u);
    CHECK_EQ_U32(ib[6] & 0x03FFFFFFu, 32736u);
    CHECK_EQ_U32(ib[13] & 0x03FFFFFFu, 40000u - 32736u);
    nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.copy_dma_packets, 2u);
    CHECK_EQ_U64(info.copy_dma_bytes_total, 40000u);

    /* Adjacent (touching, non-overlapping) same-buffer copy allowed. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &same, 0u, &same, 64u, 64u), NVMTL_NBLIT_OK);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.copy_dma_packets, 1u);
    CHECK_EQ_U64(info.copy_dma_bytes_total, 64u);

    /* Overlap hazards fail closed with ERR_OVERLAP and overlap telemetry. */
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_telemetry tel;
    const uint64_t ov_src_off[4] = { 100u, 100u, 100u, 0u };
    const uint64_t ov_dst_off[4] = { 100u, 116u, 84u, 15u };
    const uint64_t ov_size[4] = { 64u, 64u, 64u, 16u };
    for (int i = 0; i < 4; i++) {
        CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &same, ov_src_off[i],
                                             &same, ov_dst_off[i], ov_size[i]),
                     NVMTL_NBLIT_ERR_OVERLAP);
        CHECK_EQ_U64(ctx.ib_dwords, 0u);
    }
    /* Same VA through two descriptors aliases too. */
    nvmtl_native_blit_buffer alias = make_buf(BUF_VA_A, 4096u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &same, 0u, &alias, 0u, 64u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_overlap_hazards, 5u);
    CHECK_EQ_U64(tel.buf_to_buf_ops, 0u);
    CHECK_EQ_U64(tel.rejected_invalid_args, 0u);

    /* Invalid arguments. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, NULL, 0u, &dst_buf, 0u, 4u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &src_buf, 0u, NULL, 0u, 4u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &src_buf, 0u, &dst_buf, 0u, 0u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &src_buf, size_bytes, &dst_buf, 0u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &src_buf, 0u, &dst_buf, size_bytes - 1u, 2u),
                 NVMTL_NBLIT_ERR_OOB);
    nvmtl_native_blit_buffer zero_va = make_buf(0u, 64u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &zero_va, 0u, &dst_buf, 0u, 4u), NVMTL_NBLIT_ERR_ARG);
    nvmtl_native_blit_buffer wrap = make_buf(UINT64_MAX - 7u, 64u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &wrap, 0u, &dst_buf, 0u, 4u),
                 NVMTL_NBLIT_ERR_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_invalid_args, 7u);

    /* Reference buffer copy parity. */
    uint8_t src[128], dst[128];
    fill_pattern(src, sizeof src, 0xCAFEBABEu);
    memset(dst, 0xAA, sizeof dst);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer(dst, sizeof dst, 17u, src, sizeof src, 5u, 90u),
                 NVMTL_NBLIT_OK);
    for (size_t i = 0; i < sizeof dst; i++) {
        const uint8_t want = (i >= 17u && i < 107u) ? src[5u + (i - 17u)] : 0xAAu;
        CHECK(dst[i] == want);
    }
    /* Same-array disjoint copy allowed; overlap rejected without mutation. */
    uint8_t arr[128];
    fill_pattern(arr, sizeof arr, 0x13579BDFu);
    uint8_t snapshot[128];
    memcpy(snapshot, arr, sizeof arr);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer(arr, sizeof arr, 64u, arr, sizeof arr, 0u, 64u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(arr + 64u, snapshot, 64u) == 0);
    memcpy(arr, snapshot, sizeof arr);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer(arr, sizeof arr, 32u, arr, sizeof arr, 0u, 64u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK(memcmp(arr, snapshot, sizeof arr) == 0);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer(NULL, 16u, 0u, src, sizeof src, 0u, 4u),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer(dst, sizeof dst, 0u, src, sizeof src, 0u, 0u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer(dst, sizeof dst, 120u, src, sizeof src, 0u, 16u),
                 NVMTL_NBLIT_ERR_OOB);

    free(ib);
}


/* ---- 5. copyFromBuffer:toTexture: / copyFromTexture:toBuffer: ------------- */

static void test_copy_buffer_texture_fast_and_compute(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t *ib = (uint32_t *)calloc(1024u, sizeof(uint32_t));
    if (!ib) exit(2);

    nvmtl_native_blit_telemetry tel;

    /* ---- 64x64 RGBA8 linear tight pitch: direct DMA fast path both ways. */
    synth_tex st;
    synth_tex_init(&st, base_tex(TEX_VA_LIN, 64u, 64u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    CHECK_EQ_U32(st.lay0.row_pitch, 256u);
    CHECK_EQ_U64(st.lay0.chain_size, 16384u);
    CHECK_EQ_U64(st.lay0.slice_stride, 16384u);
    CHECK_EQ_U64(st.data_size, 16384u);

    uint8_t *buf_data = (uint8_t *)calloc(65536u, 1u);
    if (!buf_data) exit(2);
    fill_pattern(buf_data, 16384u, 0xABCDEF01u);

    nvmtl_native_blit_buffer bdesc = make_buf(BUF_VA_A, 16384u);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 1024u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &bdesc, 0u, 256u, 16384u,
                                                    &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                    64u, 64u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 27u); /* pre pair 10 + DMA 7 + post pair 10 */
    CHECK_EQ_U32(ib[0], 0xC0004600u);
    CHECK_EQ_U32(ib[9], 0xC381u);
    CHECK_EQ_U32(ib[10], 0xC0055000u);
    CHECK_EQ_U32(ib[11], 0x60300000u);
    CHECK_EQ_U32(ib[12], (uint32_t)(BUF_VA_A & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[14], (uint32_t)(TEX_VA_LIN & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[16], 16384u);
    CHECK_EQ_U32(ib[17], 0xC0004600u);
    CHECK_EQ_U32(ib[26], 0xC381u);
    nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.dma_packets, 1u);
    CHECK_EQ_U32(info.copy_dma_packets, 1u);
    CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 0u);
    CHECK_EQ_U32(info.compute_blit_dispatches, 0u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK_EQ_U32(info.standalone_acquire_mem, 0u);
    CHECK_EQ_U32(info.barriers_total, 2u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.buf_to_tex_ops, 1u);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 1u);
    CHECK_EQ_U64(tel.barriers_emitted, 2u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 16384u);

    /* T2B fast path mirrors the direct DMA read. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                    64u, 64u, 1u,
                                                    &bdesc, 0u, 256u, 16384u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 27u);
    CHECK_EQ_U32(ib[10], 0xC0055000u);
    CHECK_EQ_U32(ib[11], 0x60300000u);
    CHECK_EQ_U32(ib[12], (uint32_t)(TEX_VA_LIN & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[14], (uint32_t)(BUF_VA_A & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[16], 16384u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.dma_packets, 1u);
    CHECK_EQ_U32(info.copy_dma_packets, 1u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.tex_to_buf_ops, 1u);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 1u);
    CHECK_EQ_U64(tel.barriers_emitted, 2u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 16384u);

    /* Fast path full-width row-range copy at dst_y != 0 for B2T. */
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_buffer b4 = make_buf(BUF_VA_A, 1024u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &b4, 0u, 256u, 0u,
                                                    &st.tex, 0u, 0u, 0u, 10u, 0u,
                                                    64u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 27u);
    CHECK_EQ_U32(ib[14], (uint32_t)((TEX_VA_LIN + 10u * 256u) & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[15], (uint32_t)((TEX_VA_LIN + 10u * 256u) >> 32));
    CHECK_EQ_U32(ib[16], 1024u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.copy_dma_packets, 1u);
    CHECK_EQ_U64(info.copy_dma_bytes_total, 1024u);

    /* Fast B2T/T2B large enough to span two DMA chunks (16384 rows? use 32736+). */
    synth_tex bigt;
    synth_tex_init(&bigt, base_tex(TEX_VA_LIN, 256u, 128u, 1u, NVMTL_NBLIT_FMT_R8_UNORM));
    CHECK_EQ_U32(bigt.lay0.row_pitch, 256u);
    CHECK_EQ_U64(bigt.lay0.chain_size, 32768u);
    uint8_t *bigbuf = (uint8_t *)calloc(32768u, 1u);
    if (!bigbuf) exit(2);
    nvmtl_native_blit_buffer bigb = make_buf(BUF_VA_B, 32768u);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &bigb, 0u, 256u, 0u,
                                                    &bigt.tex, 0u, 0u, 0u, 0u, 0u,
                                                    256u, 128u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 2u * 7u + 20u);
    CHECK_EQ_U32(ib[16], 32736u);
    CHECK_EQ_U32(ib[23], 32u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.copy_dma_packets, 2u);
    CHECK_EQ_U64(info.copy_dma_bytes_total, 32768u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    synth_tex_free(&bigt);
    free(bigbuf);

    /* Reference parity on the 64x64 tight texture. */
    memset(st.data, 0, st.data_size);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(buf_data, 16384u, 0u, 256u, 16384u,
                                                        &st.tex, st.data, st.data_size,
                                                        0u, 0u, 0u, 0u, 0u,
                                                        64u, 64u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(st.data, buf_data, 16384u) == 0);
    memset(buf_data, 0, 16384u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&st.tex, st.data, st.data_size,
                                                        0u, 0u, 0u, 0u, 0u,
                                                        64u, 64u, 1u,
                                                        buf_data, 16384u, 0u, 256u, 16384u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(buf_data, st.data, 16384u) == 0);
    synth_tex_free(&st);

    /* ---- 17x3 RGBA8 auto pitch 256 vs tight buffer pitch 68 => compute path. */
    synth_tex_init(&st, base_tex(TEX_VA_LIN, 17u, 3u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    CHECK_EQ_U32(st.lay0.row_pitch, 256u);
    CHECK_EQ_U32(st.lay0.row_bytes, 68u);
    CHECK_EQ_U64(st.lay0.chain_size, 768u);
    fill_pattern(buf_data, 204u, 0x01020304u);
    nvmtl_native_blit_buffer b17 = make_buf(BUF_VA_A, 204u);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &b17, 0u, 68u, 0u,
                                                    &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    CHECK_EQ_U32(ib[0], 0xC0004600u);
    CHECK_EQ_U32(ib[9], 0xC381u);
    CHECK_EQ_U32(ib[10], 0xC0037602u);
    CHECK_EQ_U32(ib[11], 0x207u);
    CHECK_EQ_U32(ib[12], 8u);
    CHECK_EQ_U32(ib[13], 8u);
    CHECK_EQ_U32(ib[14], 1u);
    CHECK_EQ_U32(ib[15], 0xC0107602u);
    CHECK_EQ_U32(ib[16], 0x240u);
    CHECK_EQ_U32(ib[33], 0xC0031502u);
    CHECK_EQ_U32(ib[34], 3u); /* ceil(17/8) */
    CHECK_EQ_U32(ib[35], 1u); /* ceil(3/8) */
    CHECK_EQ_U32(ib[36], 1u);
    CHECK_EQ_U32(ib[37], 0x8045u);
    CHECK_EQ_U32(ib[38], 0xC0004600u);
    CHECK_EQ_U32(ib[47], 0xC381u);
    nvmtl_native_blit_desc d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_BUF_TO_TEX);
    CHECK_EQ_U32(d.src_format, 0u);
    CHECK_EQ_U32(d.dst_format, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_EQ_U32(d.width, 17u);
    CHECK_EQ_U32(d.height, 3u);
    CHECK_EQ_U32(d.depth, 1u);
    CHECK_EQ_U32(d.mip_levels, 1u);
    CHECK_EQ_U32(d.sample_count, 1u);
    CHECK_EQ_U32(d.src_x, 0u);
    CHECK_EQ_U32(d.src_y, 0u);
    CHECK_EQ_U32(d.dst_x, 0u);
    CHECK_EQ_U32(d.dst_y, 0u);
    CHECK_EQ_U32(d.src_level, 0u);
    CHECK_EQ_U32(d.dst_level, 0u);
    CHECK_EQ_U32(d.src_slice, 0u);
    CHECK_EQ_U32(d.dst_slice, 0u);
    CHECK_EQ_U32(d.src_bytes_per_row, 68u);
    CHECK_EQ_U32(d.src_bytes_per_image, 0u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 768u);
    CHECK_EQ_U64(d.src_va, BUF_VA_A);
    CHECK_EQ_U64(d.dst_va, TEX_VA_LIN);
    CHECK_EQ_U32(d.src_sw_mode, 0u);
    CHECK_EQ_U32(d.dst_sw_mode, 0u);
    CHECK_EQ_U32(d.srgb_linear, 0u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.total_packets, 7u);
    CHECK_EQ_U32(info.set_sh_reg_packets, 2u);
    CHECK_EQ_U32(info.dispatch_direct_packets, 1u);
    CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 1u);
    CHECK_EQ_U32(info.compute_blit_dispatches, 1u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK_EQ_U32(info.barriers_total, 2u);
    CHECK_EQ_U32(info.c381_acquire_mem_packets, 2u);
    CHECK_EQ_U32(info.dma_packets, 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.buf_to_tex_ops, 1u);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 0u);
    CHECK_EQ_U64(tel.barriers_emitted, 2u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 204u);

    /* T2B compute path mirror. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u,
                                                    &b17, 0u, 68u, 0u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_TEX_TO_BUF);
    CHECK_EQ_U32(d.src_format, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_EQ_U32(d.dst_format, 0u);
    CHECK_EQ_U32(d.width, 17u);
    CHECK_EQ_U32(d.height, 3u);
    CHECK_EQ_U32(d.src_bytes_per_row, 256u);
    CHECK_EQ_U32(d.src_bytes_per_image, 768u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 68u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 0u);
    CHECK_EQ_U64(d.src_va, TEX_VA_LIN);
    CHECK_EQ_U64(d.dst_va, BUF_VA_A);
    CHECK_EQ_U32(ib[34], 3u);
    CHECK_EQ_U32(ib[35], 1u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_tex_to_buf_dispatches, 1u);
    CHECK_EQ_U32(info.compute_blit_dispatches, 1u);
    CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 0u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.tex_to_buf_ops, 1u);
    CHECK_EQ_U64(tel.barriers_emitted, 2u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 204u);

    /* Reference B2T on padded texture layout then T2B back. */
    uint8_t pattern204[204];
    fill_pattern(pattern204, sizeof pattern204, 0x55667788u);
    memset(st.data, 0, st.data_size);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(pattern204, sizeof pattern204,
                                                        0u, 68u, 0u,
                                                        &st.tex, st.data, st.data_size,
                                                        0u, 0u, 0u, 0u, 0u,
                                                        17u, 3u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t row = 0u; row < 3u; row++) {
        CHECK(memcmp(st.data + (size_t)row * 256u, pattern204 + (size_t)row * 68u, 68u) == 0);
        /* Padded tail bytes untouched. */
        for (uint32_t k = 68u; k < 256u; k++)
            CHECK(st.data[(size_t)row * 256u + k] == 0u);
    }
    uint8_t readback204[204];
    memset(readback204, 0xCC, sizeof readback204);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&st.tex, st.data, st.data_size,
                                                        0u, 0u, 0u, 0u, 0u,
                                                        17u, 3u, 1u,
                                                        readback204, sizeof readback204,
                                                        0u, 68u, 0u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(readback204, pattern204, sizeof pattern204) == 0);
    synth_tex_free(&st);

    /* ---- Sub-rect compute path with padded output rows. */
    synth_tex_init(&st, base_tex(TEX_VA_LIN2, 16u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    uint8_t sub_src[2u * 20u];
    fill_pattern(sub_src, sizeof sub_src, 0x99AABBCCu);
    nvmtl_native_blit_buffer sub_buf = make_buf(BUF_VA_A, sizeof sub_src);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &sub_buf, 0u, 20u, 0u,
                                                    &st.tex, 0u, 0u, 3u, 1u, 0u,
                                                    5u, 2u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_BUF_TO_TEX);
    CHECK_EQ_U32(d.dst_x, 3u);
    CHECK_EQ_U32(d.dst_y, 1u);
    CHECK_EQ_U32(d.width, 5u);
    CHECK_EQ_U32(d.height, 2u);
    CHECK_EQ_U32(d.src_bytes_per_row, 20u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
    CHECK_EQ_U32(ib[34], 1u); /* ceil(5/8) */
    CHECK_EQ_U32(ib[35], 1u); /* ceil(2/8) */
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 1u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(sub_src, sizeof sub_src, 0u, 20u, 0u,
                                                        &st.tex, st.data, st.data_size,
                                                        0u, 0u, 3u, 1u, 0u,
                                                        5u, 2u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t by = 0u; by < 8u; by++) {
        for (uint32_t bx = 0u; bx < 16u; bx++) {
            const int inside = (bx >= 3u && bx < 8u && by >= 1u && by < 3u);
            const size_t off = (size_t)by * 256u + (size_t)bx * 4u;
            uint8_t want[4] = { 0u, 0u, 0u, 0u };
            if (inside) {
                const uint32_t sx = bx - 3u;
                const uint32_t sy = by - 1u;
                memcpy(want, sub_src + (size_t)sy * 20u + (size_t)sx * 4u, 4u);
            }
            CHECK(memcmp(st.data + off, want, 4u) == 0);
        }
    }
    /* T2B subrect into padded buffer rows (bpr 24, bpi 0, offset 4). */
    uint8_t sub_dst[4u + 2u * 24u + 4u];
    memset(sub_dst, 0xEE, sizeof sub_dst);
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_buffer sub_db = make_buf(BUF_VA_A, sizeof sub_dst);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &st.tex, 0u, 0u, 3u, 1u, 0u,
                                                    5u, 2u, 1u,
                                                    &sub_db, 4u, 24u, 0u),
                 NVMTL_NBLIT_OK);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_TEX_TO_BUF);
    CHECK_EQ_U32(d.src_x, 3u);
    CHECK_EQ_U32(d.src_y, 1u);
    CHECK_EQ_U32(d.src_bytes_per_row, 256u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 24u);
    CHECK_EQ_U64(d.dst_va, BUF_VA_A + 4u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_tex_to_buf_dispatches, 1u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&st.tex, st.data, st.data_size,
                                                        0u, 0u, 3u, 1u, 0u,
                                                        5u, 2u, 1u,
                                                        sub_dst, sizeof sub_dst, 4u, 24u, 0u),
                 NVMTL_NBLIT_OK);
    for (size_t i = 0; i < 4u; i++) CHECK(sub_dst[i] == 0xEEu);
    for (size_t i = 4u + 2u * 24u; i < sizeof sub_dst; i++) CHECK(sub_dst[i] == 0xEEu);
    for (uint32_t r = 0u; r < 2u; r++) {
        CHECK(memcmp(sub_dst + 4u + (size_t)r * 24u,
                     st.data + (size_t)(1u + r) * 256u + 3u * 4u, 20u) == 0);
        for (uint32_t k = 20u; k < 24u; k++)
            CHECK(sub_dst[4u + (size_t)r * 24u + k] == 0xEEu);
    }
    synth_tex_free(&st);

    /* ---- Format coverage across every uncompressed format (compute path). */
    const nvmtl_native_blit_format fmts[] = {
        NVMTL_NBLIT_FMT_R8_UNORM, NVMTL_NBLIT_FMT_RG8_UNORM,
        NVMTL_NBLIT_FMT_RGBA8_UNORM, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB,
        NVMTL_NBLIT_FMT_BGRA8_UNORM, NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB,
        NVMTL_NBLIT_FMT_RGBA16_FLOAT, NVMTL_NBLIT_FMT_RGBA32_FLOAT,
        NVMTL_NBLIT_FMT_R32_UINT, NVMTL_NBLIT_FMT_R32_FLOAT,
        NVMTL_NBLIT_FMT_D32_FLOAT,
    };
    for (size_t fi = 0; fi < sizeof fmts / sizeof fmts[0]; fi++) {
        const nvmtl_native_blit_format fmt = fmts[fi];
        const nvmtl_native_blit_format_info *finfo = nvmtl_nblit_format_info(fmt);
        CHECK(finfo != NULL);
        if (!finfo) continue;
        synth_tex_init(&st, base_tex(TEX_VA_LIN, 8u, 4u, 1u, fmt));
        const uint32_t bpb = finfo->bytes_per_block;
        const uint32_t row_bytes = 8u * bpb;
        const uint64_t buf_size = (uint64_t)row_bytes * 4u;
        CHECK_EQ_U32(st.lay0.row_bytes, row_bytes);
        CHECK_EQ_U32(st.lay0.row_pitch, 256u);
        nvmtl_native_blit_buffer fb = make_buf(BUF_VA_A, buf_size);
        nvmtl_nblit_reset(&ctx);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, row_bytes, 0u,
                                                        &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                        8u, 4u, 1u),
                     NVMTL_NBLIT_OK);
        CHECK_EQ_U64(ctx.ib_dwords, 48u);
        d = decode_dispatch_desc(ib, 10u);
        CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_BUF_TO_TEX);
        CHECK_EQ_U32(d.dst_format, (uint32_t)fmt);
        CHECK_EQ_U32(d.src_bytes_per_row, row_bytes);
        CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
        CHECK_EQ_U32(d.dst_bytes_per_image, (uint32_t)st.lay0.slice_stride);
        info = verify_ok(ib, ctx.ib_dwords);
        CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 1u);
        CHECK_EQ_U32(info.compute_blit_dispatches, 1u);

        nvmtl_nblit_reset(&ctx);
        CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                        8u, 4u, 1u,
                                                        &fb, 0u, row_bytes, 0u),
                     NVMTL_NBLIT_OK);
        CHECK_EQ_U64(ctx.ib_dwords, 48u);
        d = decode_dispatch_desc(ib, 10u);
        CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_TEX_TO_BUF);
        CHECK_EQ_U32(d.src_format, (uint32_t)fmt);
        CHECK_EQ_U32(d.src_bytes_per_row, 256u);
        CHECK_EQ_U32(d.dst_bytes_per_row, row_bytes);
        info = verify_ok(ib, ctx.ib_dwords);
        CHECK_EQ_U32(info.compute_tex_to_buf_dispatches, 1u);
        CHECK_EQ_U32(info.compute_blit_dispatches, 1u);

        /* Reference byte-exact roundtrip through the padded logical layout. */
        uint8_t *raw = (uint8_t *)calloc((size_t)buf_size, 1u);
        uint8_t *out = (uint8_t *)calloc((size_t)buf_size, 1u);
        if (!raw || !out) exit(2);
        fill_pattern(raw, (size_t)buf_size, 0x10203040u + (uint32_t)fi);
        memset(st.data, 0, st.data_size);
        CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(raw, (size_t)buf_size, 0u,
                                                            row_bytes, 0u,
                                                            &st.tex, st.data, st.data_size,
                                                            0u, 0u, 0u, 0u, 0u,
                                                            8u, 4u, 1u),
                     NVMTL_NBLIT_OK);
        CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&st.tex, st.data, st.data_size,
                                                            0u, 0u, 0u, 0u, 0u,
                                                            8u, 4u, 1u,
                                                            out, (size_t)buf_size, 0u,
                                                            row_bytes, 0u),
                     NVMTL_NBLIT_OK);
        CHECK(memcmp(out, raw, (size_t)buf_size) == 0);
        free(raw);
        free(out);
        synth_tex_free(&st);
    }

    free(buf_data);
    free(ib);
}

static void test_copy_texture_bc_tiled_array_iosurface(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t *ib = (uint32_t *)calloc(1024u, sizeof(uint32_t));
    if (!ib) exit(2);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 1024u), NVMTL_NBLIT_OK);
    nvmtl_native_blit_telemetry tel;

    /* ---- Block-compressed BC1 / BC3 / BC7 validation + compute descriptors. */
    const nvmtl_native_blit_format bcfmts[3] = {
        NVMTL_NBLIT_FMT_BC1_RGBA_UNORM, NVMTL_NBLIT_FMT_BC3_RGBA_UNORM,
        NVMTL_NBLIT_FMT_BC7_RGBA_UNORM,
    };
    for (int i = 0; i < 3; i++) {
        const nvmtl_native_blit_format fmt = bcfmts[i];
        const nvmtl_native_blit_format_info *finfo = nvmtl_nblit_format_info(fmt);
        CHECK(finfo && finfo->is_compressed);
        if (!finfo) continue;
        synth_tex st;
        synth_tex_init(&st, base_tex(TEX_VA_LIN, 8u, 8u, 1u, fmt));
        const uint32_t bpb = finfo->bytes_per_block;
        const uint32_t row_bytes = 2u * bpb; /* 2 blocks wide */
        const uint64_t buf_size = (uint64_t)row_bytes * 2u;
        nvmtl_native_blit_buffer fb = make_buf(BUF_VA_A, buf_size);
        uint8_t raw[64];
        uint8_t out[64];
        fill_pattern(raw, sizeof raw, 0x31415926u + (uint32_t)i);
        CHECK(buf_size <= sizeof raw);

        nvmtl_nblit_reset(&ctx);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, row_bytes, 0u,
                                                        &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                        8u, 8u, 1u),
                     NVMTL_NBLIT_OK);
        CHECK_EQ_U64(ctx.ib_dwords, 48u);
        nvmtl_native_blit_desc d = decode_dispatch_desc(ib, 10u);
        CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_BUF_TO_TEX);
        CHECK_EQ_U32(d.dst_format, (uint32_t)fmt);
        CHECK_EQ_U32(d.width, 8u);
        CHECK_EQ_U32(d.height, 8u);
        CHECK_EQ_U32(d.src_bytes_per_row, row_bytes);
        CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
        CHECK_EQ_U32(ib[34], 1u); /* 2 blocks / 8 */
        CHECK_EQ_U32(ib[35], 1u);
        nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx.ib_dwords);
        CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 1u);
        CHECK_EQ_U32(info.barrier_pairs, 2u);

        /* 4x4 sub-rect at block (1,1). */
        nvmtl_native_blit_buffer sb = make_buf(BUF_VA_A, bpb);
        nvmtl_nblit_reset(&ctx);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &sb, 0u, bpb, 0u,
                                                        &st.tex, 0u, 0u, 4u, 4u, 0u,
                                                        4u, 4u, 1u),
                     NVMTL_NBLIT_OK);
        d = decode_dispatch_desc(ib, 10u);
        CHECK_EQ_U32(d.dst_x, 4u);
        CHECK_EQ_U32(d.dst_y, 4u);
        CHECK_EQ_U32(d.width, 4u);
        CHECK_EQ_U32(d.height, 4u);
        CHECK_EQ_U32(ib[34], 1u);
        CHECK_EQ_U32(ib[35], 1u);
        CHECK_EQ_U32(verify_ok(ib, ctx.ib_dwords).compute_buf_to_tex_dispatches, 1u);

        /* Reference roundtrip + sub-rect block placement. */
        memset(st.data, 0, st.data_size);
        CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(raw, buf_size, 0u, row_bytes, 0u,
                                                            &st.tex, st.data, st.data_size,
                                                            0u, 0u, 0u, 0u, 0u,
                                                            8u, 8u, 1u),
                     NVMTL_NBLIT_OK);
        CHECK(memcmp(st.data, raw, row_bytes) == 0);
        CHECK(memcmp(st.data + 256u, raw + row_bytes, row_bytes) == 0);
        CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&st.tex, st.data, st.data_size,
                                                            0u, 0u, 0u, 0u, 0u,
                                                            8u, 8u, 1u,
                                                            out, sizeof out, 0u, row_bytes, 0u),
                     NVMTL_NBLIT_OK);
        CHECK(memcmp(out, raw, (size_t)buf_size) == 0);
        CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(raw, bpb, 0u, bpb, 0u,
                                                            &st.tex, st.data, st.data_size,
                                                            0u, 0u, 4u, 4u, 0u,
                                                            4u, 4u, 1u),
                     NVMTL_NBLIT_OK);
        CHECK(memcmp(st.data + 256u + bpb, raw, bpb) == 0);

        /* Block alignment failures. */
        nvmtl_nblit_reset(&ctx);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, row_bytes, 0u,
                                                        &st.tex, 0u, 0u, 2u, 0u, 0u,
                                                        4u, 4u, 1u),
                     NVMTL_NBLIT_ERR_ALIGN);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, row_bytes, 0u,
                                                        &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                        6u, 4u, 1u),
                     NVMTL_NBLIT_ERR_ALIGN);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, row_bytes, 0u,
                                                        &st.tex, 0u, 0u, 0u, 2u, 0u,
                                                        4u, 4u, 1u),
                     NVMTL_NBLIT_ERR_ALIGN);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, row_bytes, 0u,
                                                        &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                        4u, 6u, 1u),
                     NVMTL_NBLIT_ERR_ALIGN);
        /* Buffer pitch not multiple of bytes_per_block / too small. */
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, row_bytes + 4u, 0u,
                                                        &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                        8u, 8u, 1u),
                     NVMTL_NBLIT_ERR_PITCH);
        CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &fb, 0u, bpb, 0u,
                                                        &st.tex, 0u, 0u, 0u, 0u, 0u,
                                                        8u, 8u, 1u),
                     NVMTL_NBLIT_ERR_PITCH);
        CHECK_EQ_U64(ctx.ib_dwords, 0u);
        synth_tex_free(&st);
    }

    /* ---- Tiled SW_MODE=24 layout + B2T/T2B compute descriptors. */
    nvmtl_native_blit_texture ttex = base_tex(TEX_VA_TILED, 64u, 64u, 2u,
                                              NVMTL_NBLIT_FMT_RGBA8_UNORM);
    ttex.sw_mode = NVMTL_NBLIT_SW_MODE_64KB_Z_X;
    synth_tex tst;
    synth_tex_init(&tst, ttex);
    CHECK_EQ_U32(tst.lay0.is_tiled, 1u);
    CHECK_EQ_U32(tst.lay0.row_pitch, 256u);
    CHECK_EQ_U64(tst.lay0.level_offset, 0u);
    CHECK_EQ_U64(tst.lay0.level_slot_size, 65536u);
    CHECK_EQ_U64(tst.lay0.chain_size, 131072u);
    CHECK_EQ_U64(tst.lay0.slice_stride, 131072u);
    nvmtl_native_blit_tex_layout tlay1 = synth_layout(&tst, 0u, 1u);
    CHECK_EQ_U64(tlay1.level_offset, 65536u);
    CHECK_EQ_U32(tlay1.width, 32u);
    CHECK_EQ_U32(tlay1.height, 32u);
    CHECK_EQ_U64(tlay1.gpu_va, TEX_VA_TILED + 65536u);

    uint8_t *tbuf = (uint8_t *)calloc(16384u, 1u);
    if (!tbuf) exit(2);
    fill_pattern(tbuf, 16384u, 0xDEADBEEFu);
    nvmtl_native_blit_buffer tb = make_buf(BUF_VA_A, 16384u);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &tb, 0u, 256u, 0u,
                                                    &tst.tex, 0u, 0u, 0u, 0u, 0u,
                                                    64u, 64u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    nvmtl_native_blit_desc d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_BUF_TO_TEX);
    CHECK_EQ_U32(d.dst_sw_mode, NVMTL_NBLIT_SW_MODE_64KB_Z_X);
    CHECK_EQ_U32(d.src_sw_mode, 0u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 131072u);
    CHECK_EQ_U64(d.dst_va, TEX_VA_TILED);
    CHECK_EQ_U32(ib[34], 8u); /* 64/8 */
    CHECK_EQ_U32(ib[35], 8u);
    nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 1u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.buf_to_tex_ops, 1u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 16384u);

    /* Tiled T2B from level 1 sub-rect. */
    nvmtl_native_blit_buffer tb2 = make_buf(BUF_VA_B, 256u);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &tst.tex, 0u, 1u, 4u, 4u, 0u,
                                                    8u, 8u, 1u,
                                                    &tb2, 0u, 32u, 0u),
                 NVMTL_NBLIT_OK);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_TEX_TO_BUF);
    CHECK_EQ_U32(d.src_sw_mode, NVMTL_NBLIT_SW_MODE_64KB_Z_X);
    CHECK_EQ_U32(d.dst_sw_mode, 0u);
    CHECK_EQ_U32(d.src_level, 1u);
    CHECK_EQ_U32(d.src_x, 4u);
    CHECK_EQ_U32(d.src_y, 4u);
    CHECK_EQ_U32(d.src_bytes_per_row, 256u);
    CHECK_EQ_U32(d.src_bytes_per_image, 131072u);
    CHECK_EQ_U64(d.src_va, TEX_VA_TILED + 65536u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 32u);
    CHECK_EQ_U64(d.dst_va, BUF_VA_B);
    CHECK_EQ_U32(ib[34], 1u);
    CHECK_EQ_U32(ib[35], 1u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_tex_to_buf_dispatches, 1u);

    /* Tiled reference logical-slot behavior at level 1. */
    memset(tst.data, 0, tst.data_size);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(tbuf, 16384u, 0u, 256u, 0u,
                                                        &tst.tex, tst.data, tst.data_size,
                                                        0u, 0u, 0u, 0u, 0u,
                                                        64u, 64u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 64u; r++)
        CHECK(memcmp(tst.data + (size_t)r * 256u, tbuf + (size_t)r * 256u, 256u) == 0);
    uint8_t tsub[256];
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(tbuf, sizeof tsub, 0u, 32u, 0u,
                                                        &tst.tex, tst.data, tst.data_size,
                                                        0u, 1u, 4u, 4u, 0u,
                                                        8u, 8u, 1u),
                 NVMTL_NBLIT_OK);
    const uint64_t l1base = 65536u + 4u * 256u + 4u * 4u;
    for (uint32_t r = 0u; r < 8u; r++)
        CHECK(memcmp(tst.data + (size_t)(l1base + (uint64_t)r * 256u),
                     tbuf + (size_t)r * 32u, 32u) == 0);
    memset(tsub, 0, sizeof tsub);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&tst.tex, tst.data, tst.data_size,
                                                        0u, 1u, 4u, 4u, 0u,
                                                        8u, 8u, 1u,
                                                        tsub, sizeof tsub, 0u, 32u, 0u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 8u; r++)
        CHECK(memcmp(tsub + (size_t)r * 32u,
                     tst.data + (size_t)(l1base + (uint64_t)r * 256u), 32u) == 0);

    /* Tiled validation failures. */
    nvmtl_native_blit_texture bad = ttex;
    bad.gpu_va = TEX_VA_TILED + 256u;
    nvmtl_native_blit_tex_layout badlay;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&bad, 0u, 0u, &badlay), NVMTL_NBLIT_ERR_ALIGN);
    bad = ttex;
    bad.bytes_per_row = 256u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&bad, 0u, 0u, &badlay), NVMTL_NBLIT_ERR_PITCH);
    bad = ttex;
    bad.bytes_per_image = 4096u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&bad, 0u, 0u, &badlay), NVMTL_NBLIT_ERR_PITCH);
    bad = ttex;
    bad.bytes_per_image = 65536u; /* multiple of 64KiB but < chain_size 131072 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&bad, 0u, 0u, &badlay), NVMTL_NBLIT_ERR_PITCH);
    bad = ttex;
    bad.bytes_per_image = 196608u; /* 3 * 64KiB >= chain_size */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&bad, 0u, 1u, &badlay), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(badlay.slice_stride, 196608u);
    /* Out-of-range slice/level. */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tst.tex, 1u, 0u, &badlay), NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tst.tex, 0u, 2u, &badlay), NVMTL_NBLIT_ERR_OOB);

    synth_tex_free(&tst);
    free(tbuf);

    /* ---- 2D array + mip levels: slice/level indexing and layout. */
    nvmtl_native_blit_texture atex = base_tex(TEX_VA_LIN, 16u, 8u, 3u,
                                              NVMTL_NBLIT_FMT_RGBA8_UNORM);
    atex.type = NVMTL_NBLIT_TEX_TYPE_2D_ARRAY;
    atex.array_length = 3u;
    synth_tex ast;
    synth_tex_init(&ast, atex);
    CHECK_EQ_U64(ast.lay0.slice_stride, 3584u);
    CHECK_EQ_U64(ast.data_size, 10752u);
    nvmtl_native_blit_tex_layout alay12 = synth_layout(&ast, 1u, 2u);
    CHECK_EQ_U32(alay12.width, 4u);
    CHECK_EQ_U32(alay12.height, 2u);
    CHECK_EQ_U64(alay12.slice_offset, 3584u);
    CHECK_EQ_U64(alay12.level_offset, 3072u);
    CHECK_EQ_U64(alay12.gpu_va, TEX_VA_LIN + 3584u + 3072u);

    uint8_t arr_src[32];
    fill_pattern(arr_src, sizeof arr_src, 0x0F1E2D3Cu);
    nvmtl_native_blit_buffer ab = make_buf(BUF_VA_A, sizeof arr_src);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &ab, 0u, 16u, 0u,
                                                    &ast.tex, 1u, 2u, 0u, 0u, 0u,
                                                    4u, 2u, 1u),
                 NVMTL_NBLIT_OK);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_BUF_TO_TEX);
    CHECK_EQ_U32(d.dst_slice, 1u);
    CHECK_EQ_U32(d.dst_level, 2u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 3584u);
    CHECK_EQ_U64(d.dst_va, TEX_VA_LIN + 6656u);
    CHECK_EQ_U32(ib[34], 1u);
    CHECK_EQ_U32(ib[35], 1u);
    CHECK_EQ_U32(verify_ok(ib, ctx.ib_dwords).compute_buf_to_tex_dispatches, 1u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(arr_src, sizeof arr_src, 0u, 16u, 0u,
                                                        &ast.tex, ast.data, ast.data_size,
                                                        1u, 2u, 0u, 0u, 0u,
                                                        4u, 2u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(ast.data + 6656u, arr_src, 16u) == 0);
    CHECK(memcmp(ast.data + 6656u + 256u, arr_src + 16u, 16u) == 0);

    /* T2B from slice 2, level 1 subrect x=4,y=1,w=4,h=2. */
    uint8_t arr_dst[32];
    memset(arr_dst, 0xAB, sizeof arr_dst);
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_buffer adb = make_buf(BUF_VA_B, sizeof arr_dst);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &ast.tex, 2u, 1u, 4u, 1u, 0u,
                                                    4u, 2u, 1u,
                                                    &adb, 0u, 16u, 0u),
                 NVMTL_NBLIT_OK);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_TEX_TO_BUF);
    CHECK_EQ_U32(d.src_slice, 2u);
    CHECK_EQ_U32(d.src_level, 1u);
    CHECK_EQ_U32(d.src_x, 4u);
    CHECK_EQ_U32(d.src_y, 1u);
    CHECK_EQ_U64(d.src_va, TEX_VA_LIN + 7168u + 2048u);
    CHECK_EQ_U32(d.src_bytes_per_row, 256u);
    CHECK_EQ_U32(d.src_bytes_per_image, 3584u);
    CHECK_EQ_U32(verify_ok(ib, ctx.ib_dwords).compute_tex_to_buf_dispatches, 1u);
    /* Populate slice 2 level 1 then ref-copy out. */
    fill_pattern(ast.data + 7168u + 2048u, 4u * 256u, 0x778899AAu);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&ast.tex, ast.data, ast.data_size,
                                                        2u, 1u, 4u, 1u, 0u,
                                                        4u, 2u, 1u,
                                                        arr_dst, sizeof arr_dst, 0u, 16u, 0u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 2u; r++)
        CHECK(memcmp(arr_dst + (size_t)r * 16u,
                     ast.data + 7168u + 2048u + (size_t)(1u + r) * 256u + 16u, 16u) == 0);

    /* Slice / level bounds failures. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &ab, 0u, 16u, 0u,
                                                    &ast.tex, 3u, 0u, 0u, 0u, 0u,
                                                    4u, 2u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &ab, 0u, 16u, 0u,
                                                    &ast.tex, 0u, 3u, 0u, 0u, 0u,
                                                    4u, 2u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    synth_tex_free(&ast);

    /* ---- IOSurface multi-plane / pitch / array rules. */
    nvmtl_native_blit_texture iotex = base_tex(TEX_VA_IO, 16u, 4u, 1u,
                                               NVMTL_NBLIT_FMT_RGBA8_UNORM);
    iotex.flags = NVMTL_BLIT_TEX_IOSURFACE;
    iotex.plane = 1u;
    iotex.surface_id = 0x4242u;
    iotex.bytes_per_row = 64u;
    iotex.bytes_per_image = 0u;
    synth_tex iost;
    synth_tex_init(&iost, iotex);
    CHECK_EQ_U32(iost.lay0.row_pitch, 64u);
    CHECK_EQ_U32(iost.lay0.row_bytes, 64u);
    CHECK_EQ_U64(iost.lay0.slice_stride, 256u);
    CHECK_EQ_U64(iost.data_size, 256u);
    uint8_t io_buf[256];
    fill_pattern(io_buf, sizeof io_buf, 0x2468ACE0u);
    nvmtl_native_blit_buffer iob = make_buf(BUF_VA_A, sizeof io_buf);

    /* Tight IOSurface full-width => fast DMA path. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &iob, 0u, 64u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    16u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 27u);
    CHECK_EQ_U32(ib[10], 0xC0055000u);
    CHECK_EQ_U32(ib[16], 256u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.copy_dma_packets, 1u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK_EQ_U32(info.compute_blit_dispatches, 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.buf_to_tex_ops, 1u);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 1u);

    /* Sub-rect (half width) => compute descriptor carries IOSurface plane bits. */
    nvmtl_native_blit_buffer io_sub = make_buf(BUF_VA_B, 128u);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &io_sub, 0u, 32u, 0u,
                                                    &iost.tex, 0u, 0u, 8u, 0u, 0u,
                                                    8u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.dst_iosurface, 1u);
    CHECK_EQ_U32(d.dst_plane, 1u);
    CHECK_EQ_U32(d.src_iosurface, 0u);
    CHECK_EQ_U32(d.dst_sw_mode, 0u);
    CHECK_EQ_U32(d.dst_x, 8u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 64u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 256u);
    CHECK_EQ_U64(d.dst_va, TEX_VA_IO);
    CHECK_EQ_U32(ib[34], 1u);
    CHECK_EQ_U32(ib[35], 1u);
    info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 1u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);

    /* Reference IOSurface B2T/T2B parity. */
    memset(iost.data, 0, iost.data_size);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(io_buf, sizeof io_buf, 0u, 64u, 0u,
                                                        &iost.tex, iost.data, iost.data_size,
                                                        0u, 0u, 0u, 0u, 0u,
                                                        16u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(iost.data, io_buf, 256u) == 0);
    uint8_t io_back[256];
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_buffer(&iost.tex, iost.data, iost.data_size,
                                                        0u, 0u, 0u, 0u, 0u,
                                                        16u, 4u, 1u,
                                                        io_back, sizeof io_back, 0u, 64u, 0u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(io_back, io_buf, 256u) == 0);

    /* IOSurface array requires explicit bytes_per_image. */
    nvmtl_native_blit_texture ioarr = iotex;
    ioarr.type = NVMTL_NBLIT_TEX_TYPE_2D_ARRAY;
    ioarr.array_length = 2u;
    ioarr.bytes_per_image = 0u;
    nvmtl_native_blit_tex_layout lay;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&ioarr, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    ioarr.bytes_per_image = 512u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&ioarr, 1u, 0u, &lay), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(lay.slice_stride, 512u);
    CHECK_EQ_U64(lay.slice_offset, 512u);
    CHECK_EQ_U64(lay.gpu_va, TEX_VA_IO + 512u);
    synth_tex ioa;
    synth_tex_init(&ioa, ioarr);
    CHECK_EQ_U64(ioa.data_size, 1024u);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &iob, 0u, 64u, 0u,
                                                    &ioa.tex, 1u, 0u, 0u, 0u, 0u,
                                                    16u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 27u); /* full-width slice 1 fast path */
    CHECK_EQ_U32(ib[14], (uint32_t)((TEX_VA_IO + 512u) & 0xFFFFFFFFu));
    CHECK_EQ_U32(ib[16], 256u);
    CHECK_EQ_U32(verify_ok(ib, ctx.ib_dwords).copy_dma_packets, 1u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_buffer_to_texture(io_buf, sizeof io_buf, 0u, 64u, 0u,
                                                        &ioa.tex, ioa.data, ioa.data_size,
                                                        1u, 0u, 0u, 0u, 0u,
                                                        16u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(ioa.data + 512u, io_buf, 256u) == 0);
    synth_tex_free(&ioa);

    /* IOSurface mip array requires chain-fitting bytes_per_image. */
    nvmtl_native_blit_texture iomip = iotex;
    iomip.mip_levels = 2u;
    iomip.bytes_per_image = 0u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iomip, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    iomip.bytes_per_image = 256u; /* chain = 256 + 256 slots = 512 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iomip, 0u, 1u, &lay), NVMTL_NBLIT_ERR_PITCH);
    iomip.bytes_per_image = 448u; /* still < 512 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iomip, 0u, 1u, &lay), NVMTL_NBLIT_ERR_PITCH);
    iomip.bytes_per_image = 512u; /* multiple of 64, >= 512 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iomip, 0u, 1u, &lay), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(lay.level_offset, 256u);
    CHECK_EQ_U64(lay.slice_stride, 512u);

    /* IOSurface validation matrix. */
    nvmtl_native_blit_texture iobad = iotex;
    iobad.flags = 0u;
    iobad.plane = 1u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    iobad = iotex;
    iobad.surface_id = 0u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    iobad = iotex;
    iobad.plane = 4u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    iobad = iotex;
    iobad.bytes_per_row = 0u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    iobad = iotex;
    iobad.width = 4u;
    iobad.bytes_per_row = 32u; /* not multiple of 64 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    iobad = iotex;
    iobad.width = 32u; /* row bytes 128 > pitch 64 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    iobad = iotex;
    iobad.gpu_va = TEX_VA_IO + 8u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ALIGN);
    iobad = iotex;
    iobad.sw_mode = NVMTL_NBLIT_SW_MODE_64KB_Z_X;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    iobad = iotex;
    iobad.flags = NVMTL_BLIT_TEX_IOSURFACE | 0x80u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    iobad = iotex;
    iobad.gpu_va = 0u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    iobad = iotex;
    iobad.size_bytes = 128u; /* < total 256 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&iobad, 0u, 0u, &lay), NVMTL_NBLIT_ERR_OOB);
    synth_tex_free(&iost);

    /* ---- General B2T/T2B argument validation. */
    synth_tex_init(&iost, base_tex(TEX_VA_LIN, 17u, 3u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_buffer goodb = make_buf(BUF_VA_A, 204u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    0u, 3u, 1u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 0u, 1u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 0u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 2u),
                 NVMTL_NBLIT_ERR_TYPE);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 1u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 18u, 0u, 0u,
                                                    1u, 1u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 3u, 0u,
                                                    17u, 1u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 64u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_PITCH);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 67u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_PITCH);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 100u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_PITCH);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 200u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    nvmtl_native_blit_buffer badb = make_buf(0u, 204u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &badb, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, NULL, 0u, 68u, 0u,
                                                    &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &goodb, 0u, 68u, 0u,
                                                    NULL, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_ARG);
    /* T2B symmetric errors. */
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, NULL, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u,
                                                    &goodb, 0u, 68u, 0u),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u,
                                                    NULL, 0u, 68u, 0u),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u,
                                                    &goodb, 0u, 64u, 0u),
                 NVMTL_NBLIT_ERR_PITCH);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &iost.tex, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 3u, 1u,
                                                    &goodb, 204u, 68u, 0u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);

    /* Texture descriptor validation matrix via layout_get. */
    nvmtl_native_blit_texture tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_OK);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.type = NVMTL_NBLIT_TEX_TYPE_3D;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_TYPE);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.type = NVMTL_NBLIT_TEX_TYPE_CUBE;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_TYPE);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.type = NVMTL_NBLIT_TEX_TYPE_2D_MS;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_SAMPLE_COUNT);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.sample_count = 4u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_SAMPLE_COUNT);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.depth = 2u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_TYPE);
    tv = base_tex(TEX_VA_LIN, 0u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    tv = base_tex(TEX_VA_LIN, 16385u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    tv = base_tex(TEX_VA_LIN, 4u, 4u, 4u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_MIPMAP);
    tv = base_tex(TEX_VA_LIN, 4u, 4u, 0u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_MIPMAP);
    tv = base_tex(TEX_VA_LIN, 4u, 4u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.type = NVMTL_NBLIT_TEX_TYPE_2D_ARRAY;
    tv.array_length = 0u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    tv = base_tex(TEX_VA_LIN, 4u, 4u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.array_length = 2u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.gpu_va = TEX_VA_LIN + 16u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ALIGN);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.bytes_per_row = 100u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    tv.bytes_per_row = 64u; /* < row bytes 32? no 64>=32 but 64%256 != 0 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.format = NVMTL_NBLIT_FMT_COUNT;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_FORMAT);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.sw_mode = 7u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.bytes_per_row = 256u;
    tv.bytes_per_image = 300u; /* not multiple of 256 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    tv.bytes_per_image = 256u; /* < chain_size: level0 pitch256*8=2048 */
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_PITCH);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.size_bytes = 0u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_ARG);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.size_bytes = 16u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_OOB);
    tv = base_tex(TEX_VA_LIN, 8u, 8u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tv.gpu_va = UINT64_MAX - 15u;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&tv, 0u, 0u, &lay), NVMTL_NBLIT_ERR_OVERFLOW);

    /* 32-bit slice stride overflow rejection in compute-blit descriptor path. */
    nvmtl_native_blit_texture huge = base_tex(TEX_VA_LIN, 16384u, 16384u, 2u,
                                              NVMTL_NBLIT_FMT_RGBA32_FLOAT);
    huge.size_bytes = 8ull * 1024ull * 1024ull * 1024ull;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&huge, 0u, 1u, &lay), NVMTL_NBLIT_OK);
    CHECK(lay.slice_stride > UINT32_MAX);
    nvmtl_native_blit_buffer hbuf = make_buf(BUF_VA_A, 16ull * 1024ull * 1024ull * 1024ull);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &hbuf, 0u, 524288u, 0u,
                                                    &huge, 0u, 0u, 0u, 0u, 0u,
                                                    16384u, 16383u, 1u),
                 NVMTL_NBLIT_ERR_OVERFLOW);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &huge, 0u, 0u, 0u, 0u, 0u,
                                                    16384u, 16383u, 1u,
                                                    &hbuf, 0u, 524288u, 0u),
                 NVMTL_NBLIT_ERR_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);

    synth_tex_free(&iost);
    free(ib);
}


/* ---- 6. copyFromTexture:toTexture: (format classes, overlap, IOSurface) --- */

static nvmtl_native_blit_desc encode_t2t_expect_ok(nvmtl_native_blit_ctx *ctx, uint32_t *ib,
                                                   const nvmtl_native_blit_texture *src_tex,
                                                   uint32_t src_slice, uint32_t src_level,
                                                   uint32_t src_x, uint32_t src_y,
                                                   const nvmtl_native_blit_texture *dst_tex,
                                                   uint32_t dst_slice, uint32_t dst_level,
                                                   uint32_t dst_x, uint32_t dst_y,
                                                   uint32_t width, uint32_t height)
{
    nvmtl_nblit_reset(ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(ctx, src_tex, src_slice, src_level,
                                                     src_x, src_y, 0u,
                                                     dst_tex, dst_slice, dst_level,
                                                     dst_x, dst_y, 0u,
                                                     width, height, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx->ib_dwords, 48u);
    nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx->ib_dwords);
    CHECK_EQ_U32(info.compute_tex_to_tex_dispatches, 1u);
    CHECK_EQ_U32(info.compute_blit_dispatches, 1u);
    CHECK_EQ_U32(info.compute_buf_to_tex_dispatches, 0u);
    CHECK_EQ_U32(info.compute_tex_to_buf_dispatches, 0u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK_EQ_U32(info.barriers_total, 2u);
    CHECK_EQ_U32(info.c381_acquire_mem_packets, 2u);
    CHECK_EQ_U32(info.dma_packets, 0u);
    return decode_dispatch_desc(ib, 10u);
}

static void test_copy_texture_to_texture(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t *ib = (uint32_t *)calloc(1024u, sizeof(uint32_t));
    if (!ib) exit(2);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 1024u), NVMTL_NBLIT_OK);
    nvmtl_native_blit_telemetry tel;

    /* ---- Basic same-format copy with distinct rect offsets. */
    synth_tex src, dst;
    synth_tex_init(&src, base_tex(TEX_VA_LIN, 16u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    synth_tex_init(&dst, base_tex(TEX_VA_LIN2, 16u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    CHECK_EQ_U64(src.data_size, 2048u);
    CHECK_EQ_U64(dst.data_size, 2048u);
    fill_pattern(src.data, src.data_size, 0x42424242u);
    memset(dst.data, 0, dst.data_size);

    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 1024u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     16u, 8u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    nvmtl_native_blit_desc d = decode_dispatch_desc(ib, 10u);
    CHECK_EQ_U32(d.op, NVMTL_NBLIT_DESC_OP_TEX_TO_TEX);
    CHECK_EQ_U32(d.src_format, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_EQ_U32(d.dst_format, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_EQ_U32(d.width, 16u);
    CHECK_EQ_U32(d.height, 8u);
    CHECK_EQ_U32(d.depth, 1u);
    CHECK_EQ_U32(d.mip_levels, 1u);
    CHECK_EQ_U32(d.sample_count, 1u);
    CHECK_EQ_U32(d.src_x, 0u);
    CHECK_EQ_U32(d.src_y, 0u);
    CHECK_EQ_U32(d.dst_x, 0u);
    CHECK_EQ_U32(d.dst_y, 0u);
    CHECK_EQ_U32(d.src_level, 0u);
    CHECK_EQ_U32(d.dst_level, 0u);
    CHECK_EQ_U32(d.src_slice, 0u);
    CHECK_EQ_U32(d.dst_slice, 0u);
    CHECK_EQ_U32(d.src_bytes_per_row, 256u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
    CHECK_EQ_U32(d.src_bytes_per_image, 2048u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 2048u);
    CHECK_EQ_U64(d.src_va, TEX_VA_LIN);
    CHECK_EQ_U64(d.dst_va, TEX_VA_LIN2);
    CHECK_EQ_U32(d.src_sw_mode, 0u);
    CHECK_EQ_U32(d.dst_sw_mode, 0u);
    CHECK_EQ_U32(d.src_plane, 0u);
    CHECK_EQ_U32(d.dst_plane, 0u);
    CHECK_EQ_U32(d.src_iosurface, 0u);
    CHECK_EQ_U32(d.dst_iosurface, 0u);
    CHECK_EQ_U32(d.srgb_linear, 0u);
    CHECK_EQ_U32(ib[34], 2u); /* ceil(16/8) */
    CHECK_EQ_U32(ib[35], 1u); /* ceil(8/8) */
    nvmtl_native_blit_ib_verify_info info = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(info.compute_tex_to_tex_dispatches, 1u);
    CHECK_EQ_U32(info.compute_blit_dispatches, 1u);
    CHECK_EQ_U32(info.barrier_pairs, 2u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.tex_to_tex_ops, 1u);
    CHECK_EQ_U64(tel.barriers_emitted, 2u);
    CHECK_EQ_U64(tel.bytes_transferred_total, 512u); /* 16*8*4 */
    CHECK_EQ_U64(tel.rejected_format_mismatch, 0u);
    CHECK_EQ_U64(tel.rejected_overlap_hazards, 0u);

    /* Sub-rect with different source/dest origins. */
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&src.tex, src.data, src.data_size,
                                                         0u, 0u, 2u, 1u, 0u,
                                                         &dst.tex, dst.data, dst.data_size,
                                                         0u, 0u, 4u, 3u, 0u,
                                                         8u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 8u; r++) {
        for (uint32_t x = 0u; x < 16u; x++) {
            const size_t doff = (size_t)r * 256u + (size_t)x * 4u;
            const int written = (r >= 3u && r < 7u && x >= 4u && x < 12u);
            if (written) {
                const size_t soff = (size_t)(r - 3u + 1u) * 256u + (size_t)(x - 4u + 2u) * 4u;
                CHECK(memcmp(dst.data + doff, src.data + soff, 4u) == 0);
            } else {
                uint8_t zero4[4] = {0, 0, 0, 0};
                CHECK(memcmp(dst.data + doff, zero4, 4u) == 0);
            }
        }
    }
    d = encode_t2t_expect_ok(&ctx, ib, &src.tex, 0u, 0u, 2u, 1u,
                             &dst.tex, 0u, 0u, 4u, 3u, 8u, 4u);
    CHECK_EQ_U32(d.src_x, 2u);
    CHECK_EQ_U32(d.src_y, 1u);
    CHECK_EQ_U32(d.dst_x, 4u);
    CHECK_EQ_U32(d.dst_y, 3u);
    CHECK_EQ_U32(ib[34], 1u);
    CHECK_EQ_U32(ib[35], 1u);

    synth_tex_free(&src);
    synth_tex_free(&dst);

    /* ---- RGBA8 view-class conversions: RGBA8/BGRA8/sRGB/linear. */
    struct conv_case {
        nvmtl_native_blit_format sf;
        nvmtl_native_blit_format df;
        uint8_t sin[4];
        uint8_t sout[4];
    } const conv_cases[] = {
        /* RGBA8 linear -> BGRA8 linear: swap R/B, keep G/A. */
        { NVMTL_NBLIT_FMT_RGBA8_UNORM, NVMTL_NBLIT_FMT_BGRA8_UNORM,
          { 0x11, 0x22, 0x33, 0x44 }, { 0x33, 0x22, 0x11, 0x44 } },
        /* BGRA8 linear -> RGBA8 linear: swap R/B back. */
        { NVMTL_NBLIT_FMT_BGRA8_UNORM, NVMTL_NBLIT_FMT_RGBA8_UNORM,
          { 0x33, 0x22, 0x11, 0x44 }, { 0x11, 0x22, 0x33, 0x44 } },
        /* RGBA8 linear -> RGBA8 sRGB: encode color, alpha untouched. */
        { NVMTL_NBLIT_FMT_RGBA8_UNORM, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB,
          { 128, 64, 10, 0x80 }, { 188, 137, 56, 0x80 } },
        /* RGBA8 sRGB -> RGBA8 linear: decode color, alpha untouched. */
        { NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB, NVMTL_NBLIT_FMT_RGBA8_UNORM,
          { 188, 128, 64, 0x7F }, { 128, 55, 13, 0x7F } },
        /* BGRA8 linear -> RGBA8 sRGB: reorder + encode. */
        { NVMTL_NBLIT_FMT_BGRA8_UNORM, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB,
          { 10, 128, 64, 0xEE }, { 137, 188, 56, 0xEE } },
        /* RGBA8 sRGB -> BGRA8 linear: decode + reorder. */
        { NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB, NVMTL_NBLIT_FMT_BGRA8_UNORM,
          { 188, 128, 64, 0xEE }, { 13, 55, 128, 0xEE } },
        /* BGRA8 sRGB -> RGBA8 sRGB: pure channel swap, no transfer change. */
        { NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB,
          { 0xAA, 0xBB, 0xCC, 0xDD }, { 0xCC, 0xBB, 0xAA, 0xDD } },
    };
    for (size_t i = 0; i < sizeof conv_cases / sizeof conv_cases[0]; i++) {
        synth_tex_init(&src, base_tex(TEX_VA_LIN, 4u, 4u, 1u, conv_cases[i].sf));
        synth_tex_init(&dst, base_tex(TEX_VA_LIN2, 4u, 4u, 1u, conv_cases[i].df));
        memcpy(src.data, conv_cases[i].sin, 4u);
        /* Second pixel exercises edge values in the 4x4 rect. */
        uint8_t px2[4] = { 254u, 1u, 0u, 255u };
        memcpy(src.data + 4u, px2, 4u);
        memset(dst.data, 0x5A, dst.data_size);
        CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&src.tex, src.data, src.data_size,
                                                             0u, 0u, 0u, 0u, 0u,
                                                             &dst.tex, dst.data, dst.data_size,
                                                             0u, 0u, 0u, 0u, 0u,
                                                             4u, 4u, 1u),
                     NVMTL_NBLIT_OK);
        CHECK(memcmp(dst.data, conv_cases[i].sout, 4u) == 0);
        /* Alpha is preserved linearly in all RGBA8 class conversions. */
        CHECK(dst.data[7u] == 255u);
        /* Rect width 4, height 4: rows 0..3 pixels x=0..3 written; row padding untouched. */
        for (uint32_t r = 0u; r < 4u; r++) {
            for (uint32_t k = 16u; k < 256u; k++)
                CHECK(dst.data[(size_t)r * 256u + k] == 0x5Au);
        }
        for (size_t k = 4u * 256u; k < dst.data_size; k++)
            CHECK(dst.data[k] == 0x5Au);
        d = encode_t2t_expect_ok(&ctx, ib, &src.tex, 0u, 0u, 0u, 0u,
                                 &dst.tex, 0u, 0u, 0u, 0u, 4u, 4u);
        CHECK_EQ_U32(d.src_format, (uint32_t)conv_cases[i].sf);
        CHECK_EQ_U32(d.dst_format, (uint32_t)conv_cases[i].df);
        CHECK_EQ_U32(ib[34], 1u);
        CHECK_EQ_U32(ib[35], 1u);
        synth_tex_free(&src);
        synth_tex_free(&dst);
    }

    /* ---- 2D array + mip levels: cross-slice, cross-level, same-level disjoint. */
    nvmtl_native_blit_texture atex = base_tex(TEX_VA_LIN, 8u, 8u, 2u,
                                              NVMTL_NBLIT_FMT_RGBA8_UNORM);
    atex.type = NVMTL_NBLIT_TEX_TYPE_2D_ARRAY;
    atex.array_length = 2u;
    synth_tex_init(&src, atex);
    CHECK_EQ_U64(src.data_size, 6144u); /* slice_stride 3072 * 2 */
    fill_pattern(src.data, src.data_size, 0x77777777u);

    /* Same texture, level 0 -> level 1 (non-overlapping). */
    d = encode_t2t_expect_ok(&ctx, ib, &src.tex, 0u, 0u, 0u, 0u,
                             &src.tex, 0u, 1u, 0u, 0u, 4u, 4u);
    CHECK_EQ_U32(d.src_slice, 0u);
    CHECK_EQ_U32(d.dst_slice, 0u);
    CHECK_EQ_U32(d.src_level, 0u);
    CHECK_EQ_U32(d.dst_level, 1u);
    CHECK_EQ_U64(d.src_va, TEX_VA_LIN);
    CHECK_EQ_U64(d.dst_va, TEX_VA_LIN + 2048u);
    CHECK_EQ_U32(d.src_bytes_per_row, 256u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 256u);
    CHECK_EQ_U32(d.src_bytes_per_image, 3072u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 3072u);
    /* Reference matches layout: level1 rows 0..3 first 16 bytes copied from level0. */
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&src.tex, src.data, src.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         &src.tex, src.data, src.data_size,
                                                         0u, 1u, 0u, 0u, 0u,
                                                         4u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 4u; r++)
        CHECK(memcmp(src.data + 2048u + (size_t)r * 256u,
                     src.data + (size_t)r * 256u, 16u) == 0);

    /* Slice 0 -> slice 1 same level. */
    d = encode_t2t_expect_ok(&ctx, ib, &src.tex, 0u, 0u, 0u, 0u,
                             &src.tex, 1u, 0u, 0u, 0u, 8u, 8u);
    CHECK_EQ_U32(d.src_slice, 0u);
    CHECK_EQ_U32(d.dst_slice, 1u);
    CHECK_EQ_U64(d.src_va, TEX_VA_LIN);
    CHECK_EQ_U64(d.dst_va, TEX_VA_LIN + 3072u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&src.tex, src.data, src.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         &src.tex, src.data, src.data_size,
                                                         1u, 0u, 0u, 0u, 0u,
                                                         8u, 8u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 8u; r++)
        CHECK(memcmp(src.data + 3072u + (size_t)r * 256u,
                     src.data + (size_t)r * 256u, 32u) == 0);

    /* Same level/slice disjoint sub-rects allowed. */
    d = encode_t2t_expect_ok(&ctx, ib, &src.tex, 0u, 0u, 0u, 0u,
                             &src.tex, 0u, 0u, 4u, 4u, 4u, 4u);
    CHECK_EQ_U32(d.src_x, 0u);
    CHECK_EQ_U32(d.src_y, 0u);
    CHECK_EQ_U32(d.dst_x, 4u);
    CHECK_EQ_U32(d.dst_y, 4u);
    CHECK_EQ_U32(ib[34], 1u);
    CHECK_EQ_U32(ib[35], 1u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&src.tex, src.data, src.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         &src.tex, src.data, src.data_size,
                                                         0u, 0u, 4u, 4u, 0u,
                                                         4u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 4u; r++)
        CHECK(memcmp(src.data + (size_t)(4u + r) * 256u + 16u,
                     src.data + (size_t)r * 256u, 16u) == 0);

    /* Self-overlap hazards on the same (va, slice, level). */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     8u, 8u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &src.tex, 0u, 0u, 2u, 2u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 2u, 0u, 0u,
                                                     &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    nvmtl_native_blit_texture alias_tex = src.tex;
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &alias_tex, 0u, 0u, 2u, 2u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_overlap_hazards, 4u);
    CHECK_EQ_U64(tel.tex_to_tex_ops, 0u);
    /* Reference also rejects overlapping self copies without mutating bytes. */
    uint8_t snap[6144];
    memcpy(snap, src.data, sizeof snap);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&src.tex, src.data, src.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         &src.tex, src.data, src.data_size,
                                                         0u, 0u, 2u, 2u, 0u,
                                                         4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK(memcmp(snap, src.data, sizeof snap) == 0);
    synth_tex_free(&src);

    /* ---- Tiled same-level conservative overlap + cross-level allowed. */
    nvmtl_native_blit_texture ttex = base_tex(TEX_VA_TILED, 64u, 64u, 2u,
                                              NVMTL_NBLIT_FMT_RGBA8_UNORM);
    ttex.sw_mode = NVMTL_NBLIT_SW_MODE_64KB_Z_X;
    synth_tex_init(&src, ttex);
    CHECK_EQ_U64(src.data_size, 131072u);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &src.tex, 0u, 0u, 32u, 32u, 0u,
                                                     16u, 16u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_overlap_hazards, 1u);
    d = encode_t2t_expect_ok(&ctx, ib, &src.tex, 0u, 0u, 0u, 0u,
                             &src.tex, 0u, 1u, 0u, 0u, 16u, 16u);
    CHECK_EQ_U32(d.src_sw_mode, NVMTL_NBLIT_SW_MODE_64KB_Z_X);
    CHECK_EQ_U32(d.dst_sw_mode, NVMTL_NBLIT_SW_MODE_64KB_Z_X);
    CHECK_EQ_U32(d.src_level, 0u);
    CHECK_EQ_U32(d.dst_level, 1u);
    CHECK_EQ_U64(d.src_va, TEX_VA_TILED);
    CHECK_EQ_U64(d.dst_va, TEX_VA_TILED + 65536u);
    CHECK_EQ_U32(d.src_bytes_per_image, 131072u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 131072u);
    synth_tex_free(&src);

    /* ---- Format-class incompatibilities fail closed with format telemetry. */
    nvmtl_native_blit_format incompat[][2] = {
        { NVMTL_NBLIT_FMT_RGBA8_UNORM, NVMTL_NBLIT_FMT_RGBA16_FLOAT },
        { NVMTL_NBLIT_FMT_RGBA8_UNORM, NVMTL_NBLIT_FMT_R32_FLOAT },
        { NVMTL_NBLIT_FMT_R32_UINT, NVMTL_NBLIT_FMT_R32_FLOAT },
        { NVMTL_NBLIT_FMT_D32_FLOAT, NVMTL_NBLIT_FMT_R32_FLOAT },
        { NVMTL_NBLIT_FMT_R8_UNORM, NVMTL_NBLIT_FMT_RG8_UNORM },
        { NVMTL_NBLIT_FMT_RGBA16_FLOAT, NVMTL_NBLIT_FMT_RGBA32_FLOAT },
        { NVMTL_NBLIT_FMT_BC1_RGBA_UNORM, NVMTL_NBLIT_FMT_BC3_RGBA_UNORM },
        { NVMTL_NBLIT_FMT_BC3_RGBA_UNORM, NVMTL_NBLIT_FMT_BC7_RGBA_UNORM },
        { NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB, NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB },
    };
    /* Last pair is compatible; test it separately below. */
    nvmtl_nblit_reset(&ctx);
    for (size_t i = 0; i + 1u < sizeof incompat / sizeof incompat[0]; i++) {
        synth_tex_init(&src, base_tex(TEX_VA_LIN, 8u, 8u, 1u, incompat[i][0]));
        synth_tex_init(&dst, base_tex(TEX_VA_LIN2, 8u, 8u, 1u, incompat[i][1]));
        CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                         &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                         8u, 8u, 1u),
                     NVMTL_NBLIT_ERR_FORMAT_MISMATCH);
        CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&src.tex, src.data, src.data_size,
                                                             0u, 0u, 0u, 0u, 0u,
                                                             &dst.tex, dst.data, dst.data_size,
                                                             0u, 0u, 0u, 0u, 0u,
                                                             8u, 8u, 1u),
                     NVMTL_NBLIT_ERR_FORMAT_MISMATCH);
        CHECK_EQ_U64(ctx.ib_dwords, 0u);
        synth_tex_free(&src);
        synth_tex_free(&dst);
    }
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_format_mismatch, 8u);
    CHECK_EQ_U64(tel.rejected_invalid_args, 0u);
    CHECK_EQ_U64(tel.tex_to_tex_ops, 0u);

    /* Compatible pair from the last row succeeds (RGBA8_sRGB -> BGRA8_sRGB). */
    synth_tex_init(&src, base_tex(TEX_VA_LIN, 8u, 8u, 1u, incompat[8][0]));
    synth_tex_init(&dst, base_tex(TEX_VA_LIN2, 8u, 8u, 1u, incompat[8][1]));
    d = encode_t2t_expect_ok(&ctx, ib, &src.tex, 0u, 0u, 0u, 0u,
                             &dst.tex, 0u, 0u, 0u, 0u, 8u, 8u);
    CHECK_EQ_U32(d.src_format, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB);
    CHECK_EQ_U32(d.dst_format, NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB);
    synth_tex_free(&src);
    synth_tex_free(&dst);

    /* ---- Multisampled / mismatched sample counts. */
    synth_tex_init(&src, base_tex(TEX_VA_LIN, 8u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    synth_tex_init(&dst, base_tex(TEX_VA_LIN2, 8u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    nvmtl_native_blit_texture ms = src.tex;
    ms.type = NVMTL_NBLIT_TEX_TYPE_2D_MS;
    ms.sample_count = 4u;
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &ms, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     8u, 8u, 1u),
                 NVMTL_NBLIT_ERR_SAMPLE_COUNT);
    nvmtl_native_blit_texture ms2 = ms;
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &ms, 0u, 0u, 0u, 0u, 0u,
                                                     &ms2, 0u, 0u, 0u, 0u, 0u,
                                                     8u, 8u, 1u),
                 NVMTL_NBLIT_ERR_SAMPLE_COUNT);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);

    /* ---- Argument validation for T2T. */
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, NULL, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     NULL, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     0u, 4u, 1u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 0u, 1u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 0u),
                 NVMTL_NBLIT_ERR_ZERO_LENGTH);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 2u),
                 NVMTL_NBLIT_ERR_TYPE);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 1u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 6u, 6u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 6u, 6u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &src.tex, 1u, 0u, 0u, 0u, 0u,
                                                     &dst.tex, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OOB);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    synth_tex_free(&src);
    synth_tex_free(&dst);

    /* 32-bit slice stride overflow guard on T2T. */
    nvmtl_native_blit_texture huge = base_tex(TEX_VA_LIN, 16384u, 16384u, 2u,
                                              NVMTL_NBLIT_FMT_RGBA32_FLOAT);
    huge.size_bytes = 8ull * 1024ull * 1024ull * 1024ull;
    nvmtl_native_blit_texture huge2 = huge;
    huge2.gpu_va = TEX_VA_LIN2;
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &huge, 0u, 0u, 0u, 0u, 0u,
                                                     &huge2, 0u, 0u, 0u, 0u, 0u,
                                                     4u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);

    /* ---- IOSurface multi-plane + alias / self-overlap rules. */
    nvmtl_native_blit_texture p0 = base_tex(TEX_VA_IO, 16u, 4u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    p0.flags = NVMTL_BLIT_TEX_IOSURFACE;
    p0.surface_id = 0x7777u;
    p0.plane = 0u;
    p0.bytes_per_row = 64u;
    nvmtl_native_blit_texture p1 = p0;
    p1.gpu_va = TEX_VA_IO2;
    p1.plane = 1u;
    synth_tex sp0, sp1;
    synth_tex_init(&sp0, p0);
    synth_tex_init(&sp1, p1);
    fill_pattern(sp0.data, sp0.data_size, 0xCAFE1234u);
    memset(sp1.data, 0, sp1.data_size);
    d = encode_t2t_expect_ok(&ctx, ib, &sp0.tex, 0u, 0u, 0u, 0u,
                             &sp1.tex, 0u, 0u, 0u, 0u, 16u, 4u);
    CHECK_EQ_U32(d.src_iosurface, 1u);
    CHECK_EQ_U32(d.dst_iosurface, 1u);
    CHECK_EQ_U32(d.src_plane, 0u);
    CHECK_EQ_U32(d.dst_plane, 1u);
    CHECK_EQ_U32(d.src_sw_mode, 0u);
    CHECK_EQ_U32(d.dst_sw_mode, 0u);
    CHECK_EQ_U32(d.src_bytes_per_row, 64u);
    CHECK_EQ_U32(d.dst_bytes_per_row, 64u);
    CHECK_EQ_U32(d.src_bytes_per_image, 256u);
    CHECK_EQ_U32(d.dst_bytes_per_image, 256u);
    CHECK_EQ_U64(d.src_va, TEX_VA_IO);
    CHECK_EQ_U64(d.dst_va, TEX_VA_IO2);
    CHECK_EQ_U32(ib[34], 2u);
    CHECK_EQ_U32(ib[35], 1u);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&sp0.tex, sp0.data, sp0.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         &sp1.tex, sp1.data, sp1.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         16u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK(memcmp(sp0.data, sp1.data, 256u) == 0);

    /* Same IOSurface + same plane + same VA overlapping sub-rect rejected. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &sp0.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &sp0.tex, 0u, 0u, 4u, 0u, 0u,
                                                     8u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&sp0.tex, sp0.data, sp0.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         &sp0.tex, sp0.data, sp0.data_size,
                                                         0u, 0u, 4u, 0u, 0u,
                                                         8u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    /* Disjoint x sub-rect on the same plane allowed. */
    d = encode_t2t_expect_ok(&ctx, ib, &sp0.tex, 0u, 0u, 0u, 0u,
                             &sp0.tex, 0u, 0u, 8u, 0u, 8u, 4u);
    CHECK_EQ_U32(d.src_x, 0u);
    CHECK_EQ_U32(d.dst_x, 8u);
    CHECK_EQ_U32(d.width, 8u);
    uint8_t snap0[256];
    memcpy(snap0, sp0.data, sizeof snap0);
    CHECK_STATUS(nvmtl_nblit_ref_copy_texture_to_texture(&sp0.tex, sp0.data, sp0.data_size,
                                                         0u, 0u, 0u, 0u, 0u,
                                                         &sp0.tex, sp0.data, sp0.data_size,
                                                         0u, 0u, 8u, 0u, 0u,
                                                         8u, 4u, 1u),
                 NVMTL_NBLIT_OK);
    for (uint32_t r = 0u; r < 4u; r++) {
        CHECK(memcmp(sp0.data + (size_t)r * 64u, snap0 + (size_t)r * 64u, 32u) == 0);
        CHECK(memcmp(sp0.data + (size_t)r * 64u + 32u, snap0 + (size_t)r * 64u, 32u) == 0);
    }
    /* Cross-plane VA alias still rejected by generic overlap detection. */
    nvmtl_native_blit_texture p1_alias = p1;
    p1_alias.gpu_va = p0.gpu_va;
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &sp0.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &p1_alias, 0u, 0u, 0u, 0u, 0u,
                                                     16u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    /* Different surfaces sharing a VA overlap too. */
    nvmtl_native_blit_texture p1_other_surface = p1;
    p1_other_surface.gpu_va = p0.gpu_va;
    p1_other_surface.surface_id = 0x8888u;
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &sp0.tex, 0u, 0u, 0u, 0u, 0u,
                                                     &p1_other_surface, 0u, 0u, 0u, 0u, 0u,
                                                     16u, 4u, 1u),
                 NVMTL_NBLIT_ERR_OVERLAP);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.rejected_overlap_hazards, 2u);
    synth_tex_free(&sp0);
    synth_tex_free(&sp1);

    free(ib);
}

/* ---- 8. Half-Float Conversion Helpers ------------------------------------- */

static void test_half_float_helpers(void)
{
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(0.0f), 0x0000u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(-0.0f), 0x8000u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(1.0f), 0x3C00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(-1.0f), 0xBC00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(1.5f), 0x3E00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(2.0f), 0x4000u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(2.5f), 0x4100u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(3.5f), 0x4300u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(4.5f), 0x4480u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(0.75f), 0x3A00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(65504.0f), 0x7BFFu);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(65536.0f), 0x7C00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(-65536.0f), 0xFC00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half((float)INFINITY), 0x7C00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(-(float)INFINITY), 0xFC00u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(ldexpf(1.0f, -14)), 0x0400u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(ldexpf(1.0f, -15)), 0x0200u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(ldexpf(1.0f, -24)), 0x0001u);
    CHECK_EQ_U32(nvmtl_nblit_float_to_half(ldexpf(1.0f, -25)), 0x0000u);

    const uint16_t nan_h = nvmtl_nblit_float_to_half((float)NAN);
    CHECK((nan_h & 0x7C00u) == 0x7C00u && (nan_h & 0x03FFu) != 0u);
    CHECK(isnan(nvmtl_nblit_half_to_float(nan_h)));
    CHECK(isinf(nvmtl_nblit_half_to_float(0x7C00u)) && nvmtl_nblit_half_to_float(0x7C00u) > 0.0f);
    CHECK(isinf(nvmtl_nblit_half_to_float(0xFC00u)) && nvmtl_nblit_half_to_float(0xFC00u) < 0.0f);

    CHECK(nvmtl_nblit_half_to_float(0x0000u) == 0.0f);
    CHECK(signbit(nvmtl_nblit_half_to_float(0x8000u)) != 0);
    CHECK(nvmtl_nblit_half_to_float(0x3C00u) == 1.0f);
    CHECK(nvmtl_nblit_half_to_float(0xBC00u) == -1.0f);
    CHECK(nvmtl_nblit_half_to_float(0x3E00u) == 1.5f);
    CHECK(nvmtl_nblit_half_to_float(0x4100u) == 2.5f);
    CHECK(nvmtl_nblit_half_to_float(0x3A00u) == 0.75f);
    CHECK(nvmtl_nblit_half_to_float(0x7BFFu) == 65504.0f);
    CHECK(nvmtl_nblit_half_to_float(0x0400u) == ldexpf(1.0f, -14));
    CHECK(nvmtl_nblit_half_to_float(0x0200u) == ldexpf(1.0f, -15));
    CHECK(nvmtl_nblit_half_to_float(0x0001u) == ldexpf(1.0f, -24));
}

/* ---- 9. generateMipmapsForTexture: PM4 Chain & Validation ----------------- */

static void test_generate_mipmaps(void)
{
    uint32_t *ib = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    if (!ib) exit(2);
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_telemetry tel;
    nvmtl_native_blit_ib_verify_info vi;
    size_t bad = 0u;

    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 4096u), NVMTL_NBLIT_OK);

    /* Validation matrix. */
    nvmtl_native_blit_texture t_bad = base_tex(TEX_VA_LIN, 64u, 64u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(NULL, &t_bad, 0u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, NULL, 0u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t_bad, 0u), NVMTL_NBLIT_ERR_MIPMAP);
    t_bad.mip_levels = 8u; /* > log2(64)+1 = 7 */
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t_bad, 0u), NVMTL_NBLIT_ERR_MIPMAP);
    t_bad.mip_levels = 20u;
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t_bad, 0u), NVMTL_NBLIT_ERR_MIPMAP);

    /* Ineligible formats: depth, BC compressed, integer. */
    const nvmtl_native_blit_format bad_fmts[] = {
        NVMTL_NBLIT_FMT_D32_FLOAT,
        NVMTL_NBLIT_FMT_BC1_RGBA_UNORM,
        NVMTL_NBLIT_FMT_BC3_RGBA_UNORM,
        NVMTL_NBLIT_FMT_BC7_RGBA_UNORM,
        NVMTL_NBLIT_FMT_R32_UINT,
    };
    for (size_t i = 0u; i < sizeof(bad_fmts) / sizeof(bad_fmts[0]); i++) {
        nvmtl_native_blit_texture ftex = base_tex(TEX_VA_LIN, 16u, 16u, 3u, bad_fmts[i]);
        CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &ftex, 0u), NVMTL_NBLIT_ERR_FORMAT);
    }

    /* MSAA rejected fail-closed. */
    nvmtl_native_blit_texture ms = base_tex(TEX_VA_LIN, 16u, 16u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    ms.sample_count = 4u;
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &ms, 0u), NVMTL_NBLIT_ERR_SAMPLE_COUNT);
    ms.sample_count = 1u;
    ms.type = NVMTL_NBLIT_TEX_TYPE_2D_MS;
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &ms, 0u), NVMTL_NBLIT_ERR_SAMPLE_COUNT);

    /* Flag validation. */
    nvmtl_native_blit_texture t64 = base_tex(TEX_VA_LIN, 64u, 64u, 7u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t64, 0x80u), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t64,
                                              NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR |
                                                  NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR),
                 NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t64, NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR),
                 NVMTL_NBLIT_ERR_ARG); /* non-sRGB texture */
    CHECK_EQ_U64(ctx.ib_dwords, 0u);

    /* 64x64 RGBA8 7 mips: 6 passes * (28 + 10) = 228 dwords. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t64, 0u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 228u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.mipmap_chains, 1u);
    CHECK_EQ_U64(tel.mipmap_levels_generated, 6u);
    CHECK_EQ_U64(tel.barriers_emitted, 6u);
    /* Bytes generated: 32^2 + 16^2 + 8^2 + 4^2 + 2^2 + 1^2 = 1365 pixels * 4 = 5460. */
    CHECK_EQ_U64(tel.bytes_transferred_total, 5460u);

    memset(&vi, 0, sizeof vi);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, ctx.ib_dwords, 7u, 1u, &vi, &bad),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(vi.mipmap_chains_verified, 1u);
    CHECK_EQ_U32(vi.mipmap_chain_complete, 1u);
    CHECK_EQ_U32(vi.mipmap_dispatches, 6u);
    CHECK_EQ_U32(vi.mipmap_barriers, 6u);
    CHECK_EQ_U32(vi.c381_acquire_mem_packets, 6u);
    CHECK_EQ_U32(vi.c3b1_acquire_mem_packets, 0u);
    CHECK_EQ_U32(vi.mipmap_srgb_linear, 0u);
    CHECK_EQ_U32(vi.total_packets, 30u);

    /* Inspect pass 0 (64x64 -> 32x32) and pass 5 (2x2 -> 1x1). */
    nvmtl_native_blit_desc p0 = decode_dispatch_desc(ib, 0u);
    CHECK_EQ_U32(p0.op, NVMTL_NBLIT_DESC_OP_MIP_GEN);
    CHECK_EQ_U32(p0.src_format, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_EQ_U32(p0.dst_format, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    CHECK_EQ_U32(p0.width, 64u);
    CHECK_EQ_U32(p0.height, 64u);
    CHECK_EQ_U32(p0.depth, 1u);
    CHECK_EQ_U32(p0.mip_levels, 7u);
    CHECK_EQ_U32(p0.src_level, 0u);
    CHECK_EQ_U32(p0.dst_level, 1u);
    CHECK_EQ_U32(p0.src_slice, 0u);
    CHECK_EQ_U32(p0.dst_slice, 0u);
    CHECK_EQ_U32(p0.srgb_linear, 0u);
    CHECK_EQ_U64(p0.src_va, TEX_VA_LIN);
    CHECK_EQ_U64(p0.dst_va, TEX_VA_LIN + 16384u);
    CHECK_EQ_U32(ib[24], 4u); /* ceil(32/8) */
    CHECK_EQ_U32(ib[25], 4u);
    CHECK_EQ_U32(ib[26], 1u);
    CHECK_EQ_U32(ib[27], NVMTL_NBLIT_DISPATCH_INITIATOR_COMPUTE);
    CHECK_EQ_U32(ib[37], NVMTL_NBLIT_GCR_FULL_COMPUTE);

    const size_t p5_off = 5u * 38u;
    nvmtl_native_blit_desc p5 = decode_dispatch_desc(ib, p5_off);
    CHECK_EQ_U32(p5.width, 2u);
    CHECK_EQ_U32(p5.height, 2u);
    CHECK_EQ_U32(p5.src_level, 5u);
    CHECK_EQ_U32(p5.dst_level, 6u);
    CHECK_EQ_U32(ib[p5_off + 24u], 1u);
    CHECK_EQ_U32(ib[p5_off + 25u], 1u);
    CHECK_EQ_U32(ib[p5_off + 37u], NVMTL_NBLIT_GCR_FULL_COMPUTE);

    /* Append tail NOPs -> verify_ib & verify_mipmap_chain both succeed. */
    CHECK_STATUS(nvmtl_nblit_emit_tail_nops(&ctx), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 230u);
    vi = verify_ok(ib, ctx.ib_dwords);
    CHECK(vi.saw_tail_nop_pair == 1);
    CHECK_EQ_U32(vi.nop_packets, 2u);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, ctx.ib_dwords, 7u, 1u, &vi, &bad),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(vi.total_packets, 32u);

    /* 2D array 4x4 RGBA8 3 mips, 2 slices: 4 passes = 152 dwords. */
    nvmtl_native_blit_texture arr = base_tex(TEX_VA_LIN, 4u, 4u, 3u, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB);
    arr.type = NVMTL_NBLIT_TEX_TYPE_2D_ARRAY;
    arr.array_length = 2u;
    nvmtl_native_blit_tex_layout l_s0_0, l_s0_1, l_s0_2, l_s1_0, l_s1_1;
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&arr, 0u, 0u, &l_s0_0), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&arr, 0u, 1u, &l_s0_1), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&arr, 0u, 2u, &l_s0_2), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&arr, 1u, 0u, &l_s1_0), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_texture_layout_get(&arr, 1u, 1u, &l_s1_1), NVMTL_NBLIT_OK);
    /* Linear base_pitch=256: level 0 = 4*256=1024, level 1 = 2*256=512, level 2 = 256 -> chain=1792. */
    CHECK_EQ_U64(l_s0_0.chain_size, 1792u);
    CHECK_EQ_U64(l_s1_0.gpu_va, TEX_VA_LIN + 1792u);

    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &arr, 0u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 152u);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, ctx.ib_dwords, 3u, 2u, &vi, &bad),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(vi.mipmap_dispatches, 4u);
    CHECK_EQ_U32(vi.mipmap_barriers, 4u);
    CHECK_EQ_U32(vi.mipmap_srgb_linear, 1u);

    nvmtl_native_blit_desc a0 = decode_dispatch_desc(ib, 0u);
    nvmtl_native_blit_desc a1 = decode_dispatch_desc(ib, 38u);
    nvmtl_native_blit_desc a2 = decode_dispatch_desc(ib, 76u);
    nvmtl_native_blit_desc a3 = decode_dispatch_desc(ib, 114u);
    CHECK_EQ_U32(a0.src_slice, 0u); CHECK_EQ_U32(a0.src_level, 0u); CHECK_EQ_U64(a0.src_va, l_s0_0.gpu_va); CHECK_EQ_U64(a0.dst_va, l_s0_1.gpu_va);
    CHECK_EQ_U32(a1.src_slice, 0u); CHECK_EQ_U32(a1.src_level, 1u); CHECK_EQ_U64(a1.src_va, l_s0_1.gpu_va); CHECK_EQ_U64(a1.dst_va, l_s0_2.gpu_va);
    CHECK_EQ_U32(a2.src_slice, 1u); CHECK_EQ_U32(a2.src_level, 0u); CHECK_EQ_U64(a2.src_va, l_s1_0.gpu_va); CHECK_EQ_U64(a2.dst_va, l_s1_1.gpu_va);
    CHECK_EQ_U32(a3.src_slice, 1u); CHECK_EQ_U32(a3.src_level, 1u); CHECK_EQ_U32(a3.srgb_linear, 1u);

    /* Tiled 64x64 RGBA8 4 mips: 3 passes = 114 dwords, each slot 64KiB. */
    nvmtl_native_blit_texture tiled = base_tex(TEX_VA_TILED, 64u, 64u, 4u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    tiled.sw_mode = NVMTL_NBLIT_SW_MODE_64KB_Z_X;
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &tiled, 0u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 114u);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, ctx.ib_dwords, 4u, 1u, &vi, &bad),
                 NVMTL_NBLIT_OK);
    for (uint32_t k = 0u; k < 3u; k++) {
        nvmtl_native_blit_desc td = decode_dispatch_desc(ib, (size_t)k * 38u);
        CHECK_EQ_U32(td.src_sw_mode, NVMTL_NBLIT_SW_MODE_64KB_Z_X);
        CHECK_EQ_U32(td.dst_sw_mode, NVMTL_NBLIT_SW_MODE_64KB_Z_X);
        CHECK_EQ_U32(td.src_bytes_per_image, 262144u);
        CHECK_EQ_U64(td.src_va, TEX_VA_TILED + (uint64_t)k * 65536u);
        CHECK_EQ_U64(td.dst_va, TEX_VA_TILED + (uint64_t)(k + 1u) * 65536u);
    }
    CHECK_EQ_U32(ib[24], 4u); CHECK_EQ_U32(ib[25], 4u);
    CHECK_EQ_U32(ib[38 + 24], 2u); CHECK_EQ_U32(ib[38 + 25], 2u);
    CHECK_EQ_U32(ib[76 + 24], 1u); CHECK_EQ_U32(ib[76 + 25], 1u);

    /* Exact IB overflow boundary: cap 227 fails atomically and latches sticky; cap 228 succeeds. */
    memset(ib, 0x5A, 256u * sizeof(uint32_t));
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 227u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t64, 0u), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK(ctx.overflow == 1);
    CHECK_EQ_U32(ib[0], 0x5A5A5A5Au);
    /* Sticky check even for smaller mip chain. */
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &tiled, 0u), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 228u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t64, 0u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 228u);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, ctx.ib_dwords, 7u, 1u, &vi, &bad),
                 NVMTL_NBLIT_OK);

    free(ib);
}

/* ---- 10. Reference CPU Mipmap Evaluator (Bit-Exact, NPOT, sRGB, Float) ---- */

static void test_mipmap_reference(void)
{
    /* 4x4 RGBA8 3 mips: 4 distinct 2x2 quadrants -> mip1 quadrants exact, mip2 avg={70,80,90,100}. */
    synth_tex q4;
    synth_tex_init(&q4, base_tex(TEX_VA_LIN, 4u, 4u, 3u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    const nvmtl_native_blit_tex_layout l0 = synth_layout(&q4, 0u, 0u);
    const nvmtl_native_blit_tex_layout l1 = synth_layout(&q4, 0u, 1u);
    const nvmtl_native_blit_tex_layout l2 = synth_layout(&q4, 0u, 2u);
    const uint8_t quads[4][4] = {
        { 10u, 20u,  30u,  40u },
        { 50u, 60u,  70u,  80u },
        { 90u, 100u, 110u, 120u },
        { 130u, 140u, 150u, 160u },
    };
    for (uint32_t y = 0u; y < 4u; y++) {
        for (uint32_t x = 0u; x < 4u; x++) {
            const uint32_t qi = (y >= 2u ? 2u : 0u) + (x >= 2u ? 1u : 0u);
            memcpy(q4.data + (size_t)l0.level_offset + (size_t)y * l0.row_pitch + (size_t)x * 4u,
                   quads[qi], 4u);
        }
    }
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&q4.tex, q4.data, q4.data_size, 0u),
                 NVMTL_NBLIT_OK);
    for (uint32_t y = 0u; y < 2u; y++) {
        for (uint32_t x = 0u; x < 2u; x++) {
            const uint32_t qi = y * 2u + x;
            const uint8_t *p = q4.data + (size_t)l1.level_offset + (size_t)y * l1.row_pitch + (size_t)x * 4u;
            CHECK(memcmp(p, quads[qi], 4u) == 0);
        }
    }
    const uint8_t *p2 = q4.data + (size_t)l2.level_offset;
    CHECK_EQ_U32(p2[0], 70u);
    CHECK_EQ_U32(p2[1], 80u);
    CHECK_EQ_U32(p2[2], 90u);
    CHECK_EQ_U32(p2[3], 100u);
    synth_tex_free(&q4);

    /* 2x2 rounding test: (0,0,0,1)->0, (0,1,1,1)->1, (254,254,254,255)->254, (0,1,2,3)->2. */
    synth_tex r2;
    synth_tex_init(&r2, base_tex(TEX_VA_LIN, 2u, 2u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    const nvmtl_native_blit_tex_layout rl0 = synth_layout(&r2, 0u, 0u);
    const nvmtl_native_blit_tex_layout rl1 = synth_layout(&r2, 0u, 1u);
    const uint8_t rp[2][2][4] = {
        { { 0u, 0u, 254u, 0u }, { 0u, 1u, 254u, 1u } },
        { { 0u, 1u, 254u, 2u }, { 1u, 1u, 255u, 3u } },
    };
    for (uint32_t y = 0u; y < 2u; y++)
        for (uint32_t x = 0u; x < 2u; x++)
            memcpy(r2.data + (size_t)rl0.level_offset + (size_t)y * rl0.row_pitch + (size_t)x * 4u,
                   rp[y][x], 4u);
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&r2.tex, r2.data, r2.data_size, 0u),
                 NVMTL_NBLIT_OK);
    const uint8_t *ro = r2.data + (size_t)rl1.level_offset;
    CHECK_EQ_U32(ro[0], 0u);
    CHECK_EQ_U32(ro[1], 1u);
    CHECK_EQ_U32(ro[2], 254u);
    CHECK_EQ_U32(ro[3], 2u);
    synth_tex_free(&r2);

    /* NPOT 13x7 4 mips: dims 13x7 -> 6x3 -> 3x1 -> 1x1. Uniform stays uniform; pattern matches clamp. */
    synth_tex npot;
    synth_tex_init(&npot, base_tex(TEX_VA_LIN, 13u, 7u, 4u, NVMTL_NBLIT_FMT_RGBA8_UNORM));
    const uint32_t exp_w[4] = { 13u, 6u, 3u, 1u };
    const uint32_t exp_h[4] = { 7u, 3u, 1u, 1u };
    nvmtl_native_blit_tex_layout nl[4];
    for (uint32_t k = 0u; k < 4u; k++) {
        nl[k] = synth_layout(&npot, 0u, k);
        CHECK_EQ_U32(nl[k].width, exp_w[k]);
        CHECK_EQ_U32(nl[k].height, exp_h[k]);
    }
    const uint8_t uval[4] = { 37u, 119u, 203u, 241u };
    for (uint32_t y = 0u; y < 7u; y++)
        for (uint32_t x = 0u; x < 13u; x++)
            memcpy(npot.data + (size_t)nl[0].level_offset + (size_t)y * nl[0].row_pitch + (size_t)x * 4u,
                   uval, 4u);
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&npot.tex, npot.data, npot.data_size, 0u),
                 NVMTL_NBLIT_OK);
    for (uint32_t k = 1u; k < 4u; k++) {
        for (uint32_t y = 0u; y < exp_h[k]; y++) {
            for (uint32_t x = 0u; x < exp_w[k]; x++) {
                const uint8_t *p = npot.data + (size_t)nl[k].level_offset +
                                   (size_t)y * nl[k].row_pitch + (size_t)x * 4u;
                CHECK(memcmp(p, uval, 4u) == 0);
            }
        }
    }
    /* Patterned 13x7 -> check level 1 independently. */
    fill_pattern(npot.data + (size_t)nl[0].level_offset, (size_t)nl[0].level_size, 0x13572468u);
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&npot.tex, npot.data, npot.data_size, 0u),
                 NVMTL_NBLIT_OK);
    for (uint32_t y = 0u; y < 3u; y++) {
        for (uint32_t x = 0u; x < 6u; x++) {
            const uint8_t *a = npot.data + (size_t)nl[0].level_offset + (size_t)(2u * y) * nl[0].row_pitch + (size_t)(2u * x) * 4u;
            const uint8_t *b = npot.data + (size_t)nl[0].level_offset + (size_t)(2u * y) * nl[0].row_pitch + (size_t)(2u * x + 1u) * 4u;
            const uint8_t *c = npot.data + (size_t)nl[0].level_offset + (size_t)(2u * y + 1u) * nl[0].row_pitch + (size_t)(2u * x) * 4u;
            const uint8_t *d = npot.data + (size_t)nl[0].level_offset + (size_t)(2u * y + 1u) * nl[0].row_pitch + (size_t)(2u * x + 1u) * 4u;
            const uint8_t *got = npot.data + (size_t)nl[1].level_offset + (size_t)y * nl[1].row_pitch + (size_t)x * 4u;
            for (uint32_t ch = 0u; ch < 4u; ch++) {
                const uint32_t want = ((uint32_t)a[ch] + b[ch] + c[ch] + d[ch] + 2u) >> 2;
                CHECK_EQ_U32(got[ch], want);
            }
        }
    }
    synth_tex_free(&npot);

    /* 3x1 -> 1x1 NPOT degenerate height=1 clamps sy1=0; drops col 2 (values 100, 150, 250 -> 125). */
    synth_tex strip;
    synth_tex_init(&strip, base_tex(TEX_VA_LIN, 3u, 1u, 2u, NVMTL_NBLIT_FMT_R8_UNORM));
    const nvmtl_native_blit_tex_layout sl0 = synth_layout(&strip, 0u, 0u);
    const nvmtl_native_blit_tex_layout sl1 = synth_layout(&strip, 0u, 1u);
    strip.data[sl0.level_offset + 0u] = 100u;
    strip.data[sl0.level_offset + 1u] = 150u;
    strip.data[sl0.level_offset + 2u] = 250u;
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&strip.tex, strip.data, strip.data_size, 0u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(strip.data[sl1.level_offset], 125u);
    synth_tex_free(&strip);

    /* sRGB vs naive box filter on 2x2 white/black checkerboard. */
    synth_tex srgb;
    synth_tex_init(&srgb, base_tex(TEX_VA_LIN, 2u, 2u, 2u, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB));
    const nvmtl_native_blit_tex_layout sr0 = synth_layout(&srgb, 0u, 0u);
    const nvmtl_native_blit_tex_layout sr1 = synth_layout(&srgb, 0u, 1u);
    const uint8_t wb[2][2][4] = {
        { { 255u, 255u, 255u, 255u }, {   0u,   0u,   0u,   0u } },
        { {   0u,   0u,   0u,   0u }, { 255u, 255u, 255u, 255u } },
    };
    for (uint32_t y = 0u; y < 2u; y++)
        for (uint32_t x = 0u; x < 2u; x++)
            memcpy(srgb.data + (size_t)sr0.level_offset + (size_t)y * sr0.row_pitch + (size_t)x * 4u,
                   wb[y][x], 4u);
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&srgb.tex, srgb.data, srgb.data_size, 0u),
                 NVMTL_NBLIT_OK);
    const uint8_t *so = srgb.data + (size_t)sr1.level_offset;
    CHECK_EQ_U32(so[0], 188u);
    CHECK_EQ_U32(so[1], 188u);
    CHECK_EQ_U32(so[2], 188u);
    CHECK_EQ_U32(so[3], 128u); /* alpha is always linear/naive averaged */

    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&srgb.tex, srgb.data, srgb.data_size,
                                                  NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(so[0], 128u);
    CHECK_EQ_U32(so[1], 128u);
    CHECK_EQ_U32(so[2], 128u);
    CHECK_EQ_U32(so[3], 128u);

    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&srgb.tex, srgb.data, srgb.data_size,
                                                  NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(so[0], 188u);

    /* Custom sRGB pair: (188,128,64,200)+(128,64,10,100) -> linear (162,102,46,150), naive (158,96,37,150). */
    const uint8_t cpair[2][2][4] = {
        { { 188u, 128u, 64u, 200u }, { 128u,  64u, 10u, 100u } },
        { { 188u, 128u, 64u, 200u }, { 128u,  64u, 10u, 100u } },
    };
    for (uint32_t y = 0u; y < 2u; y++)
        for (uint32_t x = 0u; x < 2u; x++)
            memcpy(srgb.data + (size_t)sr0.level_offset + (size_t)y * sr0.row_pitch + (size_t)x * 4u,
                   cpair[y][x], 4u);
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&srgb.tex, srgb.data, srgb.data_size, 0u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(so[0], 162u);
    CHECK_EQ_U32(so[1], 102u);
    CHECK_EQ_U32(so[2], 46u);
    CHECK_EQ_U32(so[3], 150u);
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&srgb.tex, srgb.data, srgb.data_size,
                                                  NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(so[0], 158u);
    CHECK_EQ_U32(so[1], 96u);
    CHECK_EQ_U32(so[2], 37u);
    CHECK_EQ_U32(so[3], 150u);
    synth_tex_free(&srgb);

    /* BGRA8_sRGB variant (channel bytes 0..2 all sRGB, byte 3 alpha). */
    synth_tex bgra_s;
    synth_tex_init(&bgra_s, base_tex(TEX_VA_LIN, 2u, 2u, 2u, NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB));
    const nvmtl_native_blit_tex_layout bs0 = synth_layout(&bgra_s, 0u, 0u);
    const nvmtl_native_blit_tex_layout bs1 = synth_layout(&bgra_s, 0u, 1u);
    const uint8_t bpair[2][2][4] = {
        { { 188u, 64u, 10u, 255u }, { 64u, 188u, 10u, 1u } },
        { { 188u, 64u, 10u, 255u }, { 64u, 188u, 10u, 1u } },
    };
    for (uint32_t y = 0u; y < 2u; y++)
        for (uint32_t x = 0u; x < 2u; x++)
            memcpy(bgra_s.data + (size_t)bs0.level_offset + (size_t)y * bs0.row_pitch + (size_t)x * 4u,
                   bpair[y][x], 4u);
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&bgra_s.tex, bgra_s.data, bgra_s.data_size, 0u),
                 NVMTL_NBLIT_OK);
    const uint8_t *bso = bgra_s.data + (size_t)bs1.level_offset;
    CHECK_EQ_U32(bso[0], 144u);
    CHECK_EQ_U32(bso[1], 144u);
    CHECK_EQ_U32(bso[2], 10u);
    CHECK_EQ_U32(bso[3], 128u);
    synth_tex_free(&bgra_s);

    /* RGBA16Float 2x2 -> 1x1: avg(1.0, 2.0, 3.0, 4.0) = 2.5 (0x4100). */
    synth_tex f16;
    synth_tex_init(&f16, base_tex(TEX_VA_LIN, 2u, 2u, 2u, NVMTL_NBLIT_FMT_RGBA16_FLOAT));
    const nvmtl_native_blit_tex_layout h0 = synth_layout(&f16, 0u, 0u);
    const nvmtl_native_blit_tex_layout h1 = synth_layout(&f16, 0u, 1u);
    const float hvals[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    for (uint32_t y = 0u; y < 2u; y++) {
        for (uint32_t x = 0u; x < 2u; x++) {
            uint8_t *dstp = f16.data + (size_t)h0.level_offset + (size_t)y * h0.row_pitch + (size_t)x * 8u;
            const uint32_t idx = y * 2u + x;
            for (uint32_t c = 0u; c < 4u; c++) {
                const uint16_t hb = nvmtl_nblit_float_to_half(hvals[idx] + (float)c);
                dstp[c * 2u] = (uint8_t)(hb & 0xFFu);
                dstp[c * 2u + 1u] = (uint8_t)(hb >> 8);
            }
        }
    }
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&f16.tex, f16.data, f16.data_size, 0u),
                 NVMTL_NBLIT_OK);
    const uint8_t *ho = f16.data + (size_t)h1.level_offset;
    const uint16_t exp_h16[4] = { 0x4100u, 0x4300u, 0x4480u, 0x4580u }; /* 2.5, 3.5, 4.5, 5.5 */
    for (uint32_t c = 0u; c < 4u; c++) {
        const uint16_t got_h = (uint16_t)((uint16_t)ho[c * 2u] | ((uint16_t)ho[c * 2u + 1u] << 8));
        CHECK_EQ_U32(got_h, exp_h16[c]);
    }
    synth_tex_free(&f16);

    /* RGBA32Float & R32Float 2x2 -> 1x1 exact averages. */
    synth_tex f32;
    synth_tex_init(&f32, base_tex(TEX_VA_LIN, 2u, 2u, 2u, NVMTL_NBLIT_FMT_RGBA32_FLOAT));
    const nvmtl_native_blit_tex_layout fl0 = synth_layout(&f32, 0u, 0u);
    const nvmtl_native_blit_tex_layout fl1 = synth_layout(&f32, 0u, 1u);
    for (uint32_t y = 0u; y < 2u; y++) {
        for (uint32_t x = 0u; x < 2u; x++) {
            float px[4];
            const float base = hvals[y * 2u + x];
            for (uint32_t c = 0u; c < 4u; c++) px[c] = base + (float)c * 0.5f;
            memcpy(f32.data + (size_t)fl0.level_offset + (size_t)y * fl0.row_pitch + (size_t)x * 16u,
                   px, sizeof px);
        }
    }
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&f32.tex, f32.data, f32.data_size, 0u),
                 NVMTL_NBLIT_OK);
    float fo[4];
    memcpy(fo, f32.data + (size_t)fl1.level_offset, sizeof fo);
    CHECK(fo[0] == 2.5f && fo[1] == 3.0f && fo[2] == 3.5f && fo[3] == 4.0f);
    synth_tex_free(&f32);

    synth_tex r32f;
    synth_tex_init(&r32f, base_tex(TEX_VA_LIN, 2u, 2u, 2u, NVMTL_NBLIT_FMT_R32_FLOAT));
    const nvmtl_native_blit_tex_layout rf0 = synth_layout(&r32f, 0u, 0u);
    const nvmtl_native_blit_tex_layout rf1 = synth_layout(&r32f, 0u, 1u);
    for (uint32_t y = 0u; y < 2u; y++) {
        for (uint32_t x = 0u; x < 2u; x++) {
            float v = hvals[y * 2u + x];
            memcpy(r32f.data + (size_t)rf0.level_offset + (size_t)y * rf0.row_pitch + (size_t)x * 4u,
                   &v, sizeof v);
        }
    }
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&r32f.tex, r32f.data, r32f.data_size, 0u),
                 NVMTL_NBLIT_OK);
    float rfo = 0.0f;
    memcpy(&rfo, r32f.data + (size_t)rf1.level_offset, sizeof rfo);
    CHECK(rfo == 2.5f);
    synth_tex_free(&r32f);

    /* RG8Unorm rounding + 2D array slice isolation + tiled logical mip layout. */
    synth_tex rg8;
    nvmtl_native_blit_texture rg_t = base_tex(TEX_VA_LIN, 2u, 2u, 2u, NVMTL_NBLIT_FMT_RG8_UNORM);
    rg_t.type = NVMTL_NBLIT_TEX_TYPE_2D_ARRAY;
    rg_t.array_length = 2u;
    synth_tex_init(&rg8, rg_t);
    for (uint32_t s = 0u; s < 2u; s++) {
        const nvmtl_native_blit_tex_layout al0 = synth_layout(&rg8, s, 0u);
        for (uint32_t y = 0u; y < 2u; y++) {
            for (uint32_t x = 0u; x < 2u; x++) {
                uint8_t *p = rg8.data + (size_t)(al0.slice_offset + al0.level_offset) +
                             (size_t)y * al0.row_pitch + (size_t)x * 2u;
                p[0] = (uint8_t)(s == 0u ? 10u + y * 2u + x : 200u);
                p[1] = (uint8_t)(s == 0u ? 40u : 80u + y * 2u + x);
            }
        }
    }
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&rg8.tex, rg8.data, rg8.data_size, 0u),
                 NVMTL_NBLIT_OK);
    const nvmtl_native_blit_tex_layout a0_1 = synth_layout(&rg8, 0u, 1u);
    const nvmtl_native_blit_tex_layout a1_1 = synth_layout(&rg8, 1u, 1u);
    CHECK_EQ_U32(rg8.data[a0_1.slice_offset + a0_1.level_offset + 0u], 12u); /* (10+11+12+13+2)>>2 = 12 */
    CHECK_EQ_U32(rg8.data[a0_1.slice_offset + a0_1.level_offset + 1u], 40u);
    CHECK_EQ_U32(rg8.data[a1_1.slice_offset + a1_1.level_offset + 0u], 200u);
    CHECK_EQ_U32(rg8.data[a1_1.slice_offset + a1_1.level_offset + 1u], 82u);
    synth_tex_free(&rg8);

    synth_tex tm;
    nvmtl_native_blit_texture tm_t = base_tex(TEX_VA_TILED, 4u, 4u, 3u, NVMTL_NBLIT_FMT_R8_UNORM);
    tm_t.sw_mode = NVMTL_NBLIT_SW_MODE_64KB_Z_X;
    synth_tex_init(&tm, tm_t);
    const nvmtl_native_blit_tex_layout tl0 = synth_layout(&tm, 0u, 0u);
    const nvmtl_native_blit_tex_layout tl2 = synth_layout(&tm, 0u, 2u);
    for (uint32_t y = 0u; y < 4u; y++)
        for (uint32_t x = 0u; x < 4u; x++)
            tm.data[(size_t)tl0.level_offset + (size_t)y * tl0.row_pitch + x] = 77u;
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&tm.tex, tm.data, tm.data_size, 0u),
                 NVMTL_NBLIT_OK);
    CHECK_EQ_U32(tm.data[tl2.level_offset], 77u);
    /* Truncated backing size fails closed. */
    CHECK_STATUS(nvmtl_nblit_ref_generate_mipmaps(&tm.tex, tm.data, tm.data_size - 1u, 0u),
                 NVMTL_NBLIT_ERR_OOB);
    synth_tex_free(&tm);
}

/* ---- 11. synchronizeResource & optimizeContentsForGPU/CPUAccess ----------- */

static void test_sync_and_optimize(void)
{
    uint32_t ib[128];
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_telemetry tel;
    nvmtl_native_blit_ib_verify_info vi;
    const nvmtl_native_blit_buffer buf = make_buf(BUF_VA_A, 4096u);
    const nvmtl_native_blit_texture tex = base_tex(TEX_VA_LIN, 16u, 16u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);

    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 128u), NVMTL_NBLIT_OK);

    /* synchronizeResource: 10 dwords (CS_PARTIAL_FLUSH + ACQUIRE_MEM 0xC381). */
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, &buf), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 10u);
    CHECK_EQ_U32(ib[0], NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH);
    CHECK_EQ_U32(ib[1], NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH);
    CHECK_EQ_U32(ib[2], NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER);
    CHECK_EQ_U32(ib[3], 0u);
    CHECK_EQ_U32(ib[4], 0xFFFFFFFFu);
    CHECK_EQ_U32(ib[5], 0x000000FFu);
    CHECK_EQ_U32(ib[6], 0u);
    CHECK_EQ_U32(ib[7], 0u);
    CHECK_EQ_U32(ib[8], 0x0000000Au);
    CHECK_EQ_U32(ib[9], NVMTL_NBLIT_GCR_FULL_COMPUTE);
    vi = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(vi.barrier_pairs, 1u);
    CHECK_EQ_U32(vi.standalone_acquire_mem, 0u);
    CHECK_EQ_U32(vi.c381_acquire_mem_packets, 1u);
    CHECK_EQ_U32(vi.c3b1_acquire_mem_packets, 0u);
    CHECK_EQ_U32(vi.barriers_total, 1u);

    /* optimizeContentsForGPUAccess: 8 dwords (standalone ACQUIRE_MEM 0xC381). */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_gpu_access(&ctx, &tex), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 8u);
    CHECK_EQ_U32(ib[0], NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER);
    CHECK_EQ_U32(ib[7], NVMTL_NBLIT_GCR_FULL_COMPUTE);
    vi = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(vi.barrier_pairs, 0u);
    CHECK_EQ_U32(vi.standalone_acquire_mem, 1u);
    CHECK_EQ_U32(vi.c381_acquire_mem_packets, 1u);
    CHECK_EQ_U32(vi.barriers_total, 1u);

    /* optimizeContentsForCPUAccess: 10 dwords (CS_PARTIAL_FLUSH + ACQUIRE_MEM 0xC3B1). */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_cpu_access(&ctx, &tex), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 10u);
    CHECK_EQ_U32(ib[0], NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH);
    CHECK_EQ_U32(ib[9], NVMTL_NBLIT_GCR_FULL_WITH_GLM);
    vi = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(vi.barrier_pairs, 1u);
    CHECK_EQ_U32(vi.standalone_acquire_mem, 0u);
    CHECK_EQ_U32(vi.c381_acquire_mem_packets, 0u);
    CHECK_EQ_U32(vi.c3b1_acquire_mem_packets, 1u);
    CHECK_EQ_U32(vi.barriers_total, 1u);

    /* Combined 3-sync IB. */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, &buf), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_gpu_access(&ctx, &tex), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_cpu_access(&ctx, &tex), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 28u);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.sync_ops, 3u);
    CHECK_EQ_U64(tel.barriers_emitted, 3u);
    vi = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(vi.barrier_pairs, 2u);
    CHECK_EQ_U32(vi.standalone_acquire_mem, 1u);
    CHECK_EQ_U32(vi.c381_acquire_mem_packets, 2u);
    CHECK_EQ_U32(vi.c3b1_acquire_mem_packets, 1u);
    CHECK_EQ_U32(vi.barriers_total, 3u);

    /* Invalid args rejected without advancing IB. */
    nvmtl_native_blit_buffer bad_buf = make_buf(0u, 64u);
    nvmtl_native_blit_buffer wrap_buf = make_buf(UINT64_MAX - 15u, 32u);
    nvmtl_native_blit_texture bad_tex = tex;
    bad_tex.width = 0u;
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(NULL, &buf), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, NULL), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, &bad_buf), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, &wrap_buf), NVMTL_NBLIT_ERR_OVERFLOW);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_gpu_access(NULL, &tex), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_gpu_access(&ctx, NULL), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_gpu_access(&ctx, &bad_tex), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_cpu_access(NULL, &tex), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_cpu_access(&ctx, NULL), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_cpu_access(&ctx, &bad_tex), NVMTL_NBLIT_ERR_ARG);
    CHECK_EQ_U64(ctx.ib_dwords, 28u);
}

/* ---- 12. Atomic IB Overflow & Sticky Latch -------------------------------- */

static void test_ib_overflow_atomic(void)
{
    uint32_t ib[64];
    uint32_t snap[64];
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_telemetry tel;
    const nvmtl_native_blit_buffer a = make_buf(BUF_VA_A, 4096u);
    const nvmtl_native_blit_buffer b = make_buf(BUF_VA_B, 4096u);
    const nvmtl_native_blit_texture tex = base_tex(TEX_VA_LIN, 16u, 4u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);

    /* Exact-fit 17-dword aligned fill with capacity 17. */
    memset(ib, 0xCC, sizeof ib);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 17u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &a, 0u, 64u, 0x11u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 17u);
    CHECK_EQ_U64(nvmtl_nblit_remaining_dwords(&ctx), 0u);
    memcpy(snap, ib, sizeof ib);

    /* Next call overflows atomically and latches sticky. */
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, &a), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK(ctx.overflow == 1);
    CHECK_EQ_U64(ctx.ib_dwords, 17u);
    CHECK(memcmp(ib, snap, sizeof ib) == 0);

    /* Even tail NOPs / valid calls return ERR_IB_OVERFLOW while latched. */
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &a, 0u, &b, 0u, 16u), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_STATUS(nvmtl_nblit_emit_tail_nops(&ctx), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_gpu_access(&ctx, &tex), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.fill_ops, 1u);
    CHECK_EQ_U64(tel.rejected_invalid_args, 4u);

    /* Reset clears latch and recovers. */
    nvmtl_nblit_reset(&ctx);
    CHECK(ctx.overflow == 0);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &a, 0u, 64u, 0x22u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 17u);

    /* Compute op exact boundary: 47 fails atomically, 48 succeeds. */
    memset(ib, 0xDD, sizeof ib);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 47u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &a, 1u, 13u, 0x33u), NVMTL_NBLIT_ERR_IB_OVERFLOW);
    CHECK_EQ_U64(ctx.ib_dwords, 0u);
    CHECK_EQ_U32(ib[0], 0xDDDDDDDDu);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 48u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &a, 1u, 13u, 0x33u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    (void)verify_ok(ib, ctx.ib_dwords);
}

/* ---- 13. Strict PM4 Verifier Corruption & Forbidden Opcode Matrix --------- */

static void test_verifier_corruption(void)
{
    uint32_t ib[512];
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_ib_verify_info vi;
    size_t bad = 0u;

    /* Invalid verifier arguments. */
    CHECK_STATUS(nvmtl_nblit_verify_ib(NULL, 4u, &vi, &bad), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_verify_ib(ib, 0u, &vi, &bad), NVMTL_NBLIT_ERR_ARG);

    /* Type-0, Type-1, Type-2, predicate bit, truncation. */
    const uint32_t type0[2] = { 0x00000010u, 0u };
    const uint32_t type1[2] = { 0x40000010u, 0u };
    const uint32_t type2[1] = { 0x80000000u };
    const uint32_t pred[2]  = { NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH | 1u,
                                NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH };
    const uint32_t trunc[1] = { NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH };
    expect_invalid_ib(type0, 2u);
    expect_invalid_ib(type1, 2u);
    expect_invalid_ib(type2, 1u);
    expect_invalid_ib(pred, 2u);
    expect_invalid_ib(trunc, 1u);

    /* Forbidden opcodes (PFP/GFX/normal NOP/unknown). */
    const uint32_t forbidden_ops[] = {
        NVMTL_NBLIT_PKT3_OP_NOP,
        NVMTL_NBLIT_PKT3_OP_SET_BASE,
        NVMTL_NBLIT_PKT3_OP_DISPATCH_INDIRECT,
        NVMTL_NBLIT_PKT3_OP_DRAW_INDEX_2,
        NVMTL_NBLIT_PKT3_OP_CONTEXT_CONTROL,
        NVMTL_NBLIT_PKT3_OP_DRAW_INDEX_AUTO,
        NVMTL_NBLIT_PKT3_OP_INDIRECT_BUFFER,
        NVMTL_NBLIT_PKT3_OP_PFP_SYNC_ME,
        NVMTL_NBLIT_PKT3_OP_RELEASE_MEM,
        NVMTL_NBLIT_PKT3_OP_SET_CONTEXT_REG,
        NVMTL_NBLIT_PKT3_OP_SET_UCONFIG_REG,
        NVMTL_NBLIT_PKT3_OP_DMA_DATA_FILL_MULTI,
        NVMTL_NBLIT_PKT3_OP_SET_SH_REG_INDEX,
        0xFEu,
    };
    for (size_t i = 0u; i < sizeof(forbidden_ops) / sizeof(forbidden_ops[0]); i++) {
        uint32_t pkt[2] = { NVMTL_NBLIT_PKT3_HEADER(forbidden_ops[i], 1u), 0u };
        expect_invalid_ib(pkt, 2u);
    }

    /* Tail NOP misuse: single, wrong 2nd word, triple, misplaced before valid packet. */
    const uint32_t tail1[1] = { NVMTL_NBLIT_TAIL_NOP_WORD };
    const uint32_t tail_bad2[2] = { NVMTL_NBLIT_TAIL_NOP_WORD, 0u };
    const uint32_t tail3[3] = { NVMTL_NBLIT_TAIL_NOP_WORD, NVMTL_NBLIT_TAIL_NOP_WORD, NVMTL_NBLIT_TAIL_NOP_WORD };
    expect_invalid_ib(tail1, 1u);
    expect_invalid_ib(tail_bad2, 2u);
    expect_invalid_ib(tail3, 3u);
    {
        uint32_t misplaced[10];
        misplaced[0] = NVMTL_NBLIT_TAIL_NOP_WORD;
        misplaced[1] = NVMTL_NBLIT_TAIL_NOP_WORD;
        misplaced[2] = NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER;
        misplaced[3] = 0u;
        misplaced[4] = 0xFFFFFFFFu;
        misplaced[5] = 0xFFu;
        misplaced[6] = 0u;
        misplaced[7] = 0u;
        misplaced[8] = 0x0Au;
        misplaced[9] = NVMTL_NBLIT_GCR_FULL_COMPUTE;
        expect_invalid_ib(misplaced, 10u);
    }

    /* ---- DMA_DATA fill & copy mutations ---- */
    const nvmtl_native_blit_buffer ba = make_buf(BUF_VA_A, 128u * 1024u);
    const nvmtl_native_blit_buffer bb = make_buf(BUF_VA_B, 128u * 1024u);

    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 512u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &ba, 0u, 64u, 0xABu), NVMTL_NBLIT_OK);
    (void)verify_ok(ib, ctx.ib_dwords);
    expect_invalid_with_word(ib, ctx.ib_dwords, 0u, 0xC0045000u); /* wrong count */
    expect_invalid_with_word(ib, ctx.ib_dwords, 1u, ib[1] | NVMTL_NBLIT_DMA_W1_PFP_CP_SYNC_BIT);
    expect_invalid_with_word(ib, ctx.ib_dwords, 1u, ib[1] | 1u);  /* reserved bit */
    expect_invalid_with_word(ib, ctx.ib_dwords, 1u, 0x20300000u); /* invalid SRC_SEL */
    expect_invalid_with_word(ib, ctx.ib_dwords, 3u, 1u);          /* fill src_hi != 0 */
    expect_invalid_with_word(ib, ctx.ib_dwords, 4u, 0u);          /* dst_va == 0 */
    expect_invalid_with_word(ib, ctx.ib_dwords, 4u, ib[4] | 2u);  /* unaligned fill dst */
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, 0u);          /* byte_count == 0 */
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, 63u);         /* unaligned fill byte_count */
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, 32740u);      /* > 32736 */
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, ib[6] | NVMTL_NBLIT_DMA_W6_DIS_WC_BIT);
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, ib[6] | NVMTL_NBLIT_DMA_W6_SAS_BIT);
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, ib[6] | NVMTL_NBLIT_DMA_W6_DAS_BIT);
    /* dst VA wrap on fill */
    {
        uint32_t tmp[17];
        memcpy(tmp, ib, sizeof tmp);
        tmp[4] = 0xFFFFFFF0u;
        tmp[5] = 0xFFFFFFFFu;
        expect_invalid_ib(tmp, 17u);
    }

    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &ba, 0u, &bb, 0u, 128u), NVMTL_NBLIT_OK);
    (void)verify_ok(ib, ctx.ib_dwords);
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, 32737u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, 0u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 2u, 0u); /* src_va == 0 */
    /* Overlapping copy VA inside DMA packet */
    {
        uint32_t tmp[17];
        memcpy(tmp, ib, sizeof tmp);
        tmp[4] = tmp[2] + 64u;
        tmp[5] = tmp[3];
        expect_invalid_ib(tmp, 17u);
    }

    /* ---- Barrier mutations ---- */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, &ba), NVMTL_NBLIT_OK);
    expect_invalid_with_word(ib, ctx.ib_dwords, 0u, 0xC0014600u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 1u, 0x00000406u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 2u, 0xC0055800u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 3u, 1u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 4u, 0xFFFFFFFEu);
    expect_invalid_with_word(ib, ctx.ib_dwords, 5u, 0x00000100u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 6u, 1u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 7u, 1u);
    expect_invalid_with_word(ib, ctx.ib_dwords, 8u, 0x0000000Bu);
    expect_invalid_with_word(ib, ctx.ib_dwords, 9u, NVMTL_NBLIT_GCR_L0_L1_INV);
    expect_invalid_ib(ib, 2u); /* dangling EVENT_WRITE without ACQUIRE_MEM */
    /* EVENT_WRITE followed by EVENT_WRITE */
    {
        uint32_t ee[4] = { ib[0], ib[1], ib[0], ib[1] };
        expect_invalid_ib(ee, 4u);
    }

    /* ---- Compute-fill triplet & descriptor mutations ---- */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &ba, 1u, 17u, 0x55u), NVMTL_NBLIT_OK);
    CHECK_EQ_U64(ctx.ib_dwords, 48u);
    (void)verify_ok(ib, 48u);

    expect_invalid_ib(ib + 10u, 38u);  /* missing pre-barrier */
    expect_invalid_ib(ib, 38u);        /* missing post-barrier */
    expect_invalid_with_word(ib, 48u, 9u, NVMTL_NBLIT_GCR_FULL_WITH_GLM);  /* pre-barrier C3B1 */
    expect_invalid_with_word(ib, 48u, 47u, NVMTL_NBLIT_GCR_FULL_WITH_GLM); /* post-barrier C3B1 */
    expect_invalid_with_word(ib, 48u, 10u, 0xC0037600u); /* missing shader bit */
    expect_invalid_with_word(ib, 48u, 11u, 0x208u);      /* wrong SH reg */
    expect_invalid_with_word(ib, 48u, 12u, 16u);         /* wrong thread group x */
    expect_invalid_with_word(ib, 48u, 13u, 0u);          /* zero thread group y */
    expect_invalid_with_word(ib, 48u, 15u, 0xC00F7602u); /* wrong USER_DATA count */
    expect_invalid_with_word(ib, 48u, 16u, 0x241u);      /* wrong USER_DATA reg */
    expect_invalid_with_word(ib, 48u, 33u, 0xC0031500u); /* DISPATCH missing shader bit */
    expect_invalid_with_word(ib, 48u, 34u, 0u);          /* grid_x == 0 */
    expect_invalid_with_word(ib, 48u, 34u, 2u);          /* grid_x mismatch */
    expect_invalid_with_word(ib, 48u, 35u, 2u);          /* grid_y mismatch */
    expect_invalid_with_word(ib, 48u, 37u, 0x00000045u); /* missing W32 bit */
    /* Missing EVENT_WRITE between DISPATCH and ACQUIRE_MEM */
    {
        uint32_t tmp[46];
        memcpy(tmp, ib, 38u * sizeof(uint32_t));
        memcpy(tmp + 38u, ib + 40u, 8u * sizeof(uint32_t));
        expect_invalid_ib(tmp, 46u);
    }
    /* Descriptor mutations on compute FILL (at COMPUTE_DESC_OFF == 17). */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 0u, ib[COMPUTE_DESC_OFF] ^ 1u); /* bad magic */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 0u, ib[COMPUTE_DESC_OFF] ^ (1u << 8)); /* bad ver */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 0u, ib[COMPUTE_DESC_OFF] | (1u << 16)); /* nonzero src_fmt */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 1u, 0u);      /* length == 0 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 3u, 0x100u);  /* fill value > 255 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 4u, 1u);      /* reserved d4 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 11u, 1u);     /* nonzero src_va */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 13u, 0u);     /* dst_va == 0 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 15u, 0u);     /* missing unaligned_fill bit */

    /* ---- Compute T2T descriptor mutations ---- */
    const nvmtl_native_blit_texture ts = base_tex(TEX_VA_LIN, 16u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    const nvmtl_native_blit_texture td = base_tex(TEX_VA_LIN2, 16u, 8u, 1u, NVMTL_NBLIT_FMT_BGRA8_UNORM);
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &ts, 0u, 0u, 0u, 0u, 0u,
                                                     &td, 0u, 0u, 0u, 0u, 0u,
                                                     16u, 8u, 1u),
                 NVMTL_NBLIT_OK);
    (void)verify_ok(ib, 48u);
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 1u, ib[COMPUTE_DESC_OFF + 1u] | 0x80000000u); /* d1 bit31 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 1u, ib[COMPUTE_DESC_OFF + 1u] | (1u << 30));  /* srgb on copy */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 2u, ib[COMPUTE_DESC_OFF + 2u] | 0x01000000u); /* d2 high byte */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 3u, ib[COMPUTE_DESC_OFF + 3u] | 0x40000000u); /* d3 top2 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 4u, ib[COMPUTE_DESC_OFF + 4u] | 0x40000000u); /* d4 top2 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 5u, ib[COMPUTE_DESC_OFF + 5u] | 0x00800000u); /* d5 reserved */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 6u, ib[COMPUTE_DESC_OFF + 6u] | 0x00002000u); /* d6 reserved */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 15u, ib[COMPUTE_DESC_OFF + 15u] | 0x00100000u); /* d15 top12 */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 15u, ib[COMPUTE_DESC_OFF + 15u] | (1u << 19));  /* unaligned_fill */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 7u, 128u);    /* src pitch not 256-aligned */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 11u, 0x10u);  /* src VA misaligned for linear */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 15u, 1u << 10); /* plane!=0 without iosurface */
    /* Format mismatch in descriptor (RGBA8 -> R32Uint). */
    expect_invalid_with_word(ib, 48u, COMPUTE_DESC_OFF + 0u,
                             (ib[COMPUTE_DESC_OFF + 0u] & 0x00FFFFFFu) |
                                 ((uint32_t)NVMTL_NBLIT_FMT_R32_UINT << 24));
    /* T2T VA overlap inside descriptor (set dst_va == src_va). */
    {
        uint32_t tmp[48];
        memcpy(tmp, ib, sizeof tmp);
        tmp[COMPUTE_DESC_OFF + 13u] = tmp[COMPUTE_DESC_OFF + 11u];
        tmp[COMPUTE_DESC_OFF + 14u] = tmp[COMPUTE_DESC_OFF + 12u];
        expect_invalid_ib(tmp, 48u);
    }

    /* ---- MIP_GEN chain mutations ---- */
    nvmtl_native_blit_texture tm = base_tex(TEX_VA_LIN, 8u, 8u, 4u, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB);
    tm.type = NVMTL_NBLIT_TEX_TYPE_2D_ARRAY;
    tm.array_length = 2u;
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &tm, 0u), NVMTL_NBLIT_OK);
    const size_t mip_dw = ctx.ib_dwords; /* 6 passes * 38 = 228 */
    CHECK_EQ_U64(mip_dw, 228u);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, mip_dw, 4u, 2u, &vi, &bad), NVMTL_NBLIT_OK);

    /* Wrong expected args to verify_mipmap_chain. */
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, mip_dw, 1u, 1u, &vi, &bad), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, mip_dw, 4u, 0u, &vi, &bad), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, mip_dw, 3u, 2u, &vi, &bad), NVMTL_NBLIT_ERR_INVALID_IB);
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, mip_dw, 4u, 1u, &vi, &bad), NVMTL_NBLIT_ERR_INVALID_IB);

    /* Truncate chain (missing last pass -> incomplete array chain). */
    expect_invalid_ib(ib, mip_dw - 38u);
    /* Remove post-barrier of pass 0. */
    {
        uint32_t tmp[218];
        memcpy(tmp, ib, 28u * sizeof(uint32_t));
        memcpy(tmp + 28u, ib + 38u, (mip_dw - 38u) * sizeof(uint32_t));
        expect_invalid_ib(tmp, 218u);
    }
    /* Post-barrier GCR 0xC3B1 instead of 0xC381. */
    expect_invalid_with_word(ib, mip_dw, 37u, NVMTL_NBLIT_GCR_FULL_WITH_GLM);
    /* Duplicate / misordered level in pass 1 (desc at offset 38 + 7 = 45). */
    expect_invalid_with_word(ib, mip_dw, 38u + 7u + 5u, ib[7u + 5u]);
    /* Break VA continuity in pass 1. */
    expect_invalid_with_word(ib, mip_dw, 38u + 7u + 11u, ib[38u + 7u + 11u] + 256u);
    /* Break dims in pass 1. */
    expect_invalid_with_word(ib, mip_dw, 38u + 7u + 1u, ib[7u + 1u]);
    /* Toggle sRGB flag mid-chain. */
    expect_invalid_with_word(ib, mip_dw, 38u + 7u + 1u, ib[38u + 7u + 1u] ^ (1u << 30));
    /* Format mismatch between src/dst in pass 0. */
    expect_invalid_with_word(ib, mip_dw, 7u + 0u,
                             (ib[7u + 0u] & 0x00FFFFFFu) |
                                 ((uint32_t)NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB << 24));
    /* Insert a sync op inside open mip chain. */
    {
        uint32_t tmp[238];
        memcpy(tmp, ib, 38u * sizeof(uint32_t));
        tmp[38] = NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH;
        tmp[39] = NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH;
        tmp[40] = NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER;
        tmp[41] = 0u;
        tmp[42] = 0xFFFFFFFFu;
        tmp[43] = 0xFFu;
        tmp[44] = 0u;
        tmp[45] = 0u;
        tmp[46] = 0x0Au;
        tmp[47] = NVMTL_NBLIT_GCR_FULL_COMPUTE;
        memcpy(tmp + 48u, ib + 38u, (mip_dw - 38u) * sizeof(uint32_t));
        expect_invalid_ib(tmp, 238u);
    }

    /* nvmtl_nblit_decode_desc direct error paths. */
    uint32_t raw[16];
    memset(raw, 0, sizeof raw);
    nvmtl_native_blit_desc dd;
    CHECK_STATUS(nvmtl_nblit_decode_desc(NULL, &dd), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_decode_desc(raw, NULL), NVMTL_NBLIT_ERR_ARG);
    CHECK_STATUS(nvmtl_nblit_decode_desc(raw, &dd), NVMTL_NBLIT_ERR_ARG); /* bad magic */
    raw[0] = NVMTL_NBLIT_DESC_MAGIC | (2u << 8) | (1u << 12);
    CHECK_STATUS(nvmtl_nblit_decode_desc(raw, &dd), NVMTL_NBLIT_ERR_ARG); /* bad version */
    raw[0] = NVMTL_NBLIT_DESC_MAGIC | (1u << 8) | (0u << 12);
    CHECK_STATUS(nvmtl_nblit_decode_desc(raw, &dd), NVMTL_NBLIT_ERR_ARG); /* op NONE */
    raw[0] = NVMTL_NBLIT_DESC_MAGIC | (1u << 8) | (6u << 12);
    CHECK_STATUS(nvmtl_nblit_decode_desc(raw, &dd), NVMTL_NBLIT_ERR_ARG); /* op > MIP_GEN */
}

/* ---- 14. Mixed End-to-End Command Stream Invariants ----------------------- */

static void test_mixed_end_to_end_ib(void)
{
    uint32_t *ib = (uint32_t *)calloc(2048u, sizeof(uint32_t));
    if (!ib) exit(2);
    nvmtl_native_blit_ctx ctx;
    nvmtl_native_blit_telemetry tel;
    nvmtl_native_blit_ib_verify_info vi;

    const nvmtl_native_blit_buffer ba = make_buf(BUF_VA_A, 128u * 1024u);
    const nvmtl_native_blit_buffer bb = make_buf(BUF_VA_B, 128u * 1024u);
    const nvmtl_native_blit_texture t_fast = base_tex(TEX_VA_LIN, 64u, 8u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    const nvmtl_native_blit_texture t_comp = base_tex(TEX_VA_LIN2, 17u, 5u, 1u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    const nvmtl_native_blit_texture t_t2t  = base_tex(TEX_VA_TILED, 17u, 5u, 1u, NVMTL_NBLIT_FMT_BGRA8_UNORM);
    nvmtl_native_blit_texture t_t2t_tiled = t_t2t;
    t_t2t_tiled.sw_mode = NVMTL_NBLIT_SW_MODE_64KB_Z_X;
    const nvmtl_native_blit_texture t_mip = base_tex(TEX_VA_IO, 4u, 4u, 3u, NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB);

    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 2048u), NVMTL_NBLIT_OK);

    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &ba, 0u, 1024u, 0x3Cu), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_copy_buffer(&ctx, &ba, 0u, &bb, 0u, 1024u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &bb, 3u, 19u, 0x77u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &ba, 0u, 256u, 2048u,
                                                    &t_fast, 0u, 0u, 0u, 0u, 0u,
                                                    64u, 8u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &ba, 0u, 68u, 340u,
                                                    &t_comp, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 5u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &t_comp, 0u, 0u, 0u, 0u, 0u,
                                                     &t_t2t_tiled, 0u, 0u, 0u, 0u, 0u,
                                                     17u, 5u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &t_t2t_tiled, 0u, 0u, 0u, 0u, 0u,
                                                    17u, 5u, 1u, &bb, 4096u, 68u, 340u),
                 NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &t_mip, 0u), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_synchronize_resource(&ctx, &bb), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_gpu_access(&ctx, &t_mip), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_optimize_contents_for_cpu_access(&ctx, &t_mip), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_emit_tail_nops(&ctx), NVMTL_NBLIT_OK);

    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK_EQ_U64(tel.fill_ops, 2u);
    CHECK_EQ_U64(tel.buf_to_buf_ops, 1u);
    CHECK_EQ_U64(tel.buf_to_tex_ops, 2u);
    CHECK_EQ_U64(tel.tex_to_buf_ops, 1u);
    CHECK_EQ_U64(tel.tex_to_tex_ops, 1u);
    CHECK_EQ_U64(tel.mipmap_chains, 1u);
    CHECK_EQ_U64(tel.mipmap_levels_generated, 2u);
    CHECK_EQ_U64(tel.dma_chunks_emitted, 3u);
    CHECK_EQ_U64(tel.sync_ops, 3u);
    CHECK_EQ_U64(tel.barriers_emitted, 17u);
    CHECK_EQ_U64(tel.rejected_invalid_args, 0u);
    CHECK_EQ_U64(tel.rejected_overlap_hazards, 0u);
    CHECK_EQ_U64(tel.rejected_format_mismatch, 0u);

    vi = verify_ok(ib, ctx.ib_dwords);
    CHECK_EQ_U32(vi.dma_packets, 3u);
    CHECK_EQ_U32(vi.fill_dma_packets, 1u);
    CHECK_EQ_U32(vi.copy_dma_packets, 2u);
    CHECK_EQ_U32(vi.compute_fill_dispatches, 1u);
    CHECK_EQ_U32(vi.compute_buf_to_tex_dispatches, 1u);
    CHECK_EQ_U32(vi.compute_tex_to_buf_dispatches, 1u);
    CHECK_EQ_U32(vi.compute_tex_to_tex_dispatches, 1u);
    CHECK_EQ_U32(vi.compute_blit_dispatches, 3u);
    CHECK_EQ_U32(vi.mipmap_dispatches, 2u);
    CHECK_EQ_U32(vi.mipmap_barriers, 2u);
    CHECK_EQ_U32(vi.mipmap_chains_verified, 1u);
    CHECK_EQ_U32(vi.mipmap_chain_complete, 1u);
    CHECK_EQ_U32(vi.standalone_acquire_mem, 1u);
    CHECK_EQ_U32(vi.barrier_pairs, 16u);
    CHECK_EQ_U32(vi.barriers_total, (uint32_t)tel.barriers_emitted);
    CHECK_EQ_U32(vi.c3b1_acquire_mem_packets, 1u);
    CHECK_EQ_U32(vi.c381_acquire_mem_packets, 16u);
    CHECK(vi.saw_tail_nop_pair == 1);

    /* Pure mipmap verifier must reject mixed IB. */
    size_t bad = 0u;
    CHECK_STATUS(nvmtl_nblit_verify_mipmap_chain(ib, ctx.ib_dwords, 3u, 1u, &vi, &bad),
                 NVMTL_NBLIT_ERR_INVALID_IB);

    free(ib);
}

int main(void)
{
    test_constants_and_formats();
    test_context_and_tail_nops();
    test_fill_buffer();
    test_copy_buffer();
    test_copy_buffer_texture_fast_and_compute();
    test_copy_texture_bc_tiled_array_iosurface();
    test_copy_texture_to_texture();
    test_half_float_helpers();
    test_generate_mipmaps();
    test_mipmap_reference();
    test_sync_and_optimize();
    test_ib_overflow_atomic();
    test_verifier_corruption();
    test_mixed_end_to_end_ib();

    printf("test_native_blit_engine: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
