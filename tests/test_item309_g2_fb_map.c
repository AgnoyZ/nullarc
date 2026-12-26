/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_item309_g2_fb_map.c - CPU-only exhaustive tests for the pure-C
 * shape.reject_mask -> NVMTL_G2_FB_* mapping.
 *
 * Covers every defined reject bit, all pairs, exhaustive low/high bit subsets,
 * resolve/MSAA sample-count and per-target resolve combinations (valid and
 * invalid 4x), combined flags, unknown-bit fail-closed handling, missing and
 * malformed context, and legacy bucket parity. Strictly offline CPU only.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_g2_shape_fb_map.h"

#define ASSERT_EQ(a, b, msg) _Static_assert((a) == (b), msg)
ASSERT_EQ(NVMTL_G2_SHAPE_FB_MAP_ABI_VERSION, 1u, "map ABI");
ASSERT_EQ(NVMTL_G2_FB_REASON_COUNT, 13, "13 legacy fallback buckets");
ASSERT_EQ(NVMTL_G2_SHAPE_FB_CTX_REQUIRED, NVMTL_G2_SHAPE_FB_CTX_KNOWN_MASK, "ctx required mask");
ASSERT_EQ(NVMTL_G2_FB_UNSUPPORTED_MSAA, (1ull << 10), "MSAA bucket is 0x400");
ASSERT_EQ(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, (1ull << 11), "resolve bucket is 0x800");
ASSERT_EQ(NVMTL_G2_FB_UNSUPPORTED_STATE, (1ull << 4), "state bucket is 0x10");
ASSERT_EQ(NVMTL_G2_FB_INVARIANT_REJECT, (1ull << 6), "invariant bucket is 0x40");
ASSERT_EQ(NVMTL_G2_SHAPE_FB_CTX_SAMPLE_COUNT_KNOWN, 1u, "ctx sample bit");
ASSERT_EQ(NVMTL_G2_SHAPE_FB_CTX_COLOR_RESOLVE_KNOWN, 2u, "ctx color resolve bit");
ASSERT_EQ(NVMTL_G2_SHAPE_FB_CTX_DEPTH_RESOLVE_KNOWN, 4u, "ctx depth resolve bit");

static int g_checks;
static int g_failures;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
    } \
} while (0)

typedef struct {
    uint32_t bit;
    uint64_t fb;
    const char *name;
} bit_row;

/* Legacy bits 0..20 (MSAA dynamic, excluded) + stage 3A bits 21..24. */
static const bit_row k_bits[] = {
    { NVMTL_G2_SHAPE_REJECT_NULL_PASS,         NVMTL_G2_FB_NULL_OR_MALFORMED,        "NULL_PASS" },
    { NVMTL_G2_SHAPE_REJECT_MRT_COUNT,         NVMTL_G2_FB_UNSUPPORTED_MRT,          "MRT_COUNT" },
    { NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,      NVMTL_G2_FB_UNSUPPORTED_FORMAT,       "COLOR_FORMAT" },
    { NVMTL_G2_SHAPE_REJECT_COLOR_GEOMETRY,    NVMTL_G2_FB_UNSUPPORTED_STATE,        "COLOR_GEOMETRY" },
    { NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,      NVMTL_G2_FB_UNSUPPORTED_FORMAT,       "DEPTH_FORMAT" },
    { NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,    NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,"DEPTH_GEOMETRY" },
    { NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,       NVMTL_G2_FB_UNSUPPORTED_STATE,        "DEPTH_STATE" },
    { NVMTL_G2_SHAPE_REJECT_VIEWPORT_SCISSOR,  NVMTL_G2_FB_UNSUPPORTED_STATE,        "VIEWPORT_SCISSOR" },
    { NVMTL_G2_SHAPE_REJECT_UNSUPPORTED_STAGE, NVMTL_G2_FB_UNSUPPORTED_STATE,        "UNSUPPORTED_STAGE" },
    { NVMTL_G2_SHAPE_REJECT_ATTR_RING,         NVMTL_G2_FB_UNSUPPORTED_STATE,        "ATTR_RING" },
    { NVMTL_G2_SHAPE_REJECT_SCRATCH,           NVMTL_G2_FB_UNSUPPORTED_STATE,        "SCRATCH" },
    { NVMTL_G2_SHAPE_REJECT_DRAW_LIST,         NVMTL_G2_FB_NULL_OR_MALFORMED,        "DRAW_LIST" },
    { NVMTL_G2_SHAPE_REJECT_SHADER_META,       NVMTL_G2_FB_SHADER_COMPILE_REJECT,    "SHADER_META" },
    { NVMTL_G2_SHAPE_REJECT_VBO_DESC,          NVMTL_G2_FB_UNSUPPORTED_STATE,        "VBO_DESC" },
    { NVMTL_G2_SHAPE_REJECT_IBO_DESC,          NVMTL_G2_FB_UNSUPPORTED_STATE,        "IBO_DESC" },
    { NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,   NVMTL_G2_FB_UNSUPPORTED_STATE,        "BLEND_OR_RASTER" },
    { NVMTL_G2_SHAPE_REJECT_FENCE_VA,          NVMTL_G2_FB_UNSUPPORTED_STATE,        "FENCE_VA" },
    { NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,      NVMTL_G2_FB_UNSUPPORTED_TEXTURE,      "TEXTURE_DESC" },
    { NVMTL_G2_SHAPE_REJECT_RESOLVE,           NVMTL_G2_FB_UNSUPPORTED_RESOLVE,      "RESOLVE" },
    { NVMTL_G2_SHAPE_REJECT_CLEAR,             NVMTL_G2_FB_UNSUPPORTED_CLEAR,        "CLEAR" },
    { NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,  NVMTL_G2_FB_UNSUPPORTED_STATE,        "PIPELINE_FEATURE" },
    { NVMTL_G2_SHAPE_REJECT_MALFORMED,         NVMTL_G2_FB_NULL_OR_MALFORMED,        "MALFORMED" },
    { NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,    NVMTL_G2_FB_SHADER_COMPILE_REJECT,    "BUFFER_BINDING" },
    { NVMTL_G2_SHAPE_REJECT_BACKEND_OPS,       NVMTL_G2_FB_INVARIANT_REJECT,         "BACKEND_OPS" },
};

static nvmtl_g2_shape_fb_context ctx_make(uint32_t sample_count,
                                          uint32_t color_resolve_mask,
                                          uint32_t depth_resolve_requested)
{
    nvmtl_g2_shape_fb_context c;
    c.known = NVMTL_G2_SHAPE_FB_CTX_REQUIRED;
    c.sample_count = sample_count;
    c.color_resolve_mask = color_resolve_mask;
    c.depth_resolve_requested = depth_resolve_requested;
    return c;
}

static uint64_t expected_non_msaa(uint32_t mask)
{
    uint64_t fb = 0ull;
    for (size_t i = 0u; i < sizeof k_bits / sizeof k_bits[0]; i++)
        if ((mask & k_bits[i].bit) != 0u) fb |= k_bits[i].fb;
    return fb;
}

/* Legacy preflight bucket from context (0x400/0x800 distinctions). */
static uint64_t expected_context_bucket(uint32_t sample_count,
                                        uint32_t color_resolve_mask,
                                        uint32_t depth_resolve_requested)
{
    const uint32_t sc = sample_count ? sample_count : 1u;
    if (sc != 1u) {
        if (sc != 4u) return NVMTL_G2_FB_UNSUPPORTED_MSAA;
        return color_resolve_mask ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE
                                  : NVMTL_G2_FB_UNSUPPORTED_MSAA;
    }
    if ((color_resolve_mask & 1u) != 0u) return NVMTL_G2_FB_UNSUPPORTED_MSAA;
    if ((color_resolve_mask & ~1u) != 0u) return NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
    if (depth_resolve_requested != 0u) return NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
    return 0ull;
}

static void test_known_bits_and_single_mapping(void)
{
    CHECK(nvmtl_g2_shape_fb_known_reject_mask() == 0x01FFFFFFu,
          "known reject mask must be bits 0..24 (0x01ffffff), got 0x%08x",
          nvmtl_g2_shape_fb_known_reject_mask());
    uint32_t covered = 0u;
    for (size_t i = 0u; i < sizeof k_bits / sizeof k_bits[0]; i++)
        covered |= k_bits[i].bit;
    covered |= NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED;
    CHECK(covered == nvmtl_g2_shape_fb_known_reject_mask(),
          "table must cover exactly the 25 known reject bits");

    const nvmtl_g2_shape_fb_context c4 = ctx_make(4u, 0u, 0u);
    const nvmtl_g2_shape_fb_context c1res = ctx_make(1u, 1u, 0u);
    for (size_t i = 0u; i < sizeof k_bits / sizeof k_bits[0]; i++) {
        uint64_t fb = 0ull;
        char err[160];
        err[0] = 'x';
        const int st = nvmtl_g2_shape_reject_to_fb(k_bits[i].bit, &c4, &fb, err, sizeof err);
        CHECK(st == NVMTL_G2_SHAPE_FB_MAP_OK && fb == k_bits[i].fb && err[0] == '\0',
              "single bit %s: st=%d fb=0x%llx want 0x%llx", k_bits[i].name,
              st, (unsigned long long)fb, (unsigned long long)k_bits[i].fb);
        fb = 0ull;
        const int st2 = nvmtl_g2_shape_reject_to_fb(k_bits[i].bit, &c1res, &fb, err, sizeof err);
        CHECK(st2 == NVMTL_G2_SHAPE_FB_MAP_OK && fb == k_bits[i].fb,
              "single bit %s independent of resolve ctx: st=%d fb=0x%llx", k_bits[i].name,
              st2, (unsigned long long)fb);
    }

    uint64_t fb = 0ull;
    char err[160];
    /* MSAA bit uses context; 0x400 vs 0x800 distinction. */
    CHECK(nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED, &c4, &fb,
                                      err, sizeof err) == NVMTL_G2_SHAPE_FB_MAP_OK &&
          fb == NVMTL_G2_FB_UNSUPPORTED_MSAA,
          "MSAA 4x no resolve -> 0x400, got 0x%llx", (unsigned long long)fb);
    const nvmtl_g2_shape_fb_context c4r = ctx_make(4u, 1u, 0u);
    CHECK(nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED, &c4r, &fb,
                                      err, sizeof err) == NVMTL_G2_SHAPE_FB_MAP_OK &&
          fb == NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
          "MSAA 4x resolve -> 0x800, got 0x%llx", (unsigned long long)fb);
    /* Legacy 1x resolve action: RT0 -> MSAA 0x400, RT1+ -> RESOLVE 0x800. */
    CHECK(nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED, &c1res, &fb,
                                      err, sizeof err) == NVMTL_G2_SHAPE_FB_MAP_OK &&
          fb == NVMTL_G2_FB_UNSUPPORTED_MSAA,
          "1x RT0 resolve -> 0x400, got 0x%llx", (unsigned long long)fb);
    const nvmtl_g2_shape_fb_context c1rt1 = ctx_make(1u, 2u, 0u);
    CHECK(nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED, &c1rt1, &fb,
                                      err, sizeof err) == NVMTL_G2_SHAPE_FB_MAP_OK &&
          fb == NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
          "1x RT1 resolve -> 0x800, got 0x%llx", (unsigned long long)fb);

    /* Legacy bit 0..20 table parity: exact buckets match legacy g2_rt_reject_bits_to_fb
     * except MSAA, which is context-resolved above. */
    CHECK(expected_non_msaa(0x1fffffu & ~NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) ==
          (NVMTL_G2_FB_NULL_OR_MALFORMED | NVMTL_G2_FB_UNSUPPORTED_MRT |
           NVMTL_G2_FB_UNSUPPORTED_FORMAT | NVMTL_G2_FB_UNSUPPORTED_STATE |
           NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR | NVMTL_G2_FB_SHADER_COMPILE_REJECT |
           NVMTL_G2_FB_UNSUPPORTED_TEXTURE | NVMTL_G2_FB_UNSUPPORTED_RESOLVE |
           NVMTL_G2_FB_UNSUPPORTED_CLEAR),
          "legacy bits 0..20 bucket union parity");
}

static void test_context_matrix_and_4x(void)
{
    static const uint32_t k_samples[] = { 0u, 1u, 2u, 3u, 4u, 8u, 16u };
    for (size_t si = 0u; si < sizeof k_samples / sizeof k_samples[0]; si++) {
        for (uint32_t resolve_mask = 0u; resolve_mask < 16u; resolve_mask++) {
            for (uint32_t depth_res = 0u; depth_res <= 1u; depth_res++) {
                const nvmtl_g2_shape_fb_context ctx =
                    ctx_make(k_samples[si], resolve_mask, depth_res);
                const uint64_t exp = expected_context_bucket(k_samples[si], resolve_mask, depth_res);
                uint64_t fb = 0xDEADBEEFull;
                char err[160];
                err[0] = '\0';

                /* MSAA reject bit: legacy bucket or fail-closed inconsistent context. */
                int st = nvmtl_g2_shape_reject_to_fb(
                    NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED, &ctx, &fb, err, sizeof err);
                if (exp == 0ull) {
                    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT &&
                          fb == (NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_INVARIANT_REJECT),
                          "MSAA inconsistent ctx sample=%u resolve=0x%x depth=%u: st=%d fb=0x%llx",
                          k_samples[si], resolve_mask, depth_res, st, (unsigned long long)fb);
                } else {
                    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_OK && fb == exp,
                          "MSAA ctx sample=%u resolve=0x%x depth=%u: st=%d fb=0x%llx want 0x%llx",
                          k_samples[si], resolve_mask, depth_res, st,
                          (unsigned long long)fb, (unsigned long long)exp);
                }

                /* Shape eligible (mask 0): context-only legacy resolve/MSAA decision. */
                fb = 0xDEADBEEFull;
                st = nvmtl_g2_shape_reject_to_fb(0u, &ctx, &fb, err, sizeof err);
                CHECK(st == NVMTL_G2_SHAPE_FB_MAP_OK && fb == exp,
                      "mask0 ctx sample=%u resolve=0x%x depth=%u: st=%d fb=0x%llx want 0x%llx",
                      k_samples[si], resolve_mask, depth_res, st,
                      (unsigned long long)fb, (unsigned long long)exp);

                /* Combined MSAA + COLOR_FORMAT keeps both mapped buckets. */
                fb = 0xDEADBEEFull;
                st = nvmtl_g2_shape_reject_to_fb(
                    NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED | NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,
                    &ctx, &fb, err, sizeof err);
                if (exp == 0ull) {
                    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT &&
                          fb == (NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_UNSUPPORTED_FORMAT |
                                 NVMTL_G2_FB_INVARIANT_REJECT),
                          "combined MSAA+format inconsistent ctx: st=%d fb=0x%llx",
                          st, (unsigned long long)fb);
                } else {
                    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_OK &&
                          fb == (exp | NVMTL_G2_FB_UNSUPPORTED_FORMAT),
                          "combined MSAA+format ctx: st=%d fb=0x%llx want 0x%llx", st,
                          (unsigned long long)fb,
                          (unsigned long long)(exp | NVMTL_G2_FB_UNSUPPORTED_FORMAT));
                }
            }
        }
    }
}

static void test_combinations_exhaustive(void)
{
    /* All pairs of defined bits in both MSAA contexts. */
    uint32_t all_bits[25];
    for (uint32_t b = 0u; b < 25u; b++) all_bits[b] = 1u << b;
    const nvmtl_g2_shape_fb_context ctx0 = ctx_make(4u, 0u, 0u);
    const nvmtl_g2_shape_fb_context ctx1 = ctx_make(4u, 1u, 0u);
    for (uint32_t i = 0u; i < 25u; i++) {
        for (uint32_t j = i + 1u; j < 25u; j++) {
            const uint32_t mask = all_bits[i] | all_bits[j];
            const uint64_t base = expected_non_msaa(mask);
            const int has_msaa = ((mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u);
            uint64_t fb = 0ull;
            char err[160];
            int st = nvmtl_g2_shape_reject_to_fb(mask, &ctx0, &fb, err, sizeof err);
            uint64_t want = base | (has_msaa ? NVMTL_G2_FB_UNSUPPORTED_MSAA : 0ull);
            CHECK(st == NVMTL_G2_SHAPE_FB_MAP_OK && fb == want,
                  "pair bits %u,%u ctx0: st=%d fb=0x%llx want 0x%llx",
                  i, j, st, (unsigned long long)fb, (unsigned long long)want);
            fb = 0ull;
            st = nvmtl_g2_shape_reject_to_fb(mask, &ctx1, &fb, err, sizeof err);
            want = base | (has_msaa ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : 0ull);
            CHECK(st == NVMTL_G2_SHAPE_FB_MAP_OK && fb == want,
                  "pair bits %u,%u ctx1: st=%d fb=0x%llx want 0x%llx",
                  i, j, st, (unsigned long long)fb, (unsigned long long)want);
        }
    }

    /* Exhaustive 2^16 subsets of reject bits 0..15 with both MSAA/context buckets. */
    for (uint32_t sub = 0u; sub < (1u << 16); sub++) {
        const uint64_t base = expected_non_msaa(sub);
        const int has_msaa = ((sub & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u);
        uint64_t fb0 = 0ull, fb1 = 0ull;
        char err[160];
        const int st0 = nvmtl_g2_shape_reject_to_fb(sub, &ctx0, &fb0, err, sizeof err);
        const int st1 = nvmtl_g2_shape_reject_to_fb(sub, &ctx1, &fb1, err, sizeof err);
        uint64_t want0 = base | (has_msaa ? NVMTL_G2_FB_UNSUPPORTED_MSAA : 0ull);
        uint64_t want1 = base | (has_msaa ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : 0ull);
        if (sub == 0u) {
            want0 = expected_context_bucket(4u, 0u, 0u);
            want1 = expected_context_bucket(4u, 1u, 0u);
        }
        if (st0 != NVMTL_G2_SHAPE_FB_MAP_OK || fb0 != want0 ||
            st1 != NVMTL_G2_SHAPE_FB_MAP_OK || fb1 != want1) {
            CHECK(0, "low16 subset 0x%04x: st=%d/%d fb=0x%llx/0x%llx want 0x%llx/0x%llx",
                  sub, st0, st1, (unsigned long long)fb0, (unsigned long long)fb1,
                  (unsigned long long)want0, (unsigned long long)want1);
        }
    }
    g_checks++; /* count the exhaustive low16 sweep as one aggregate check */
    CHECK(1, "exhaustive low16 sweep completed");

    /* Exhaustive 2^9 subsets of high bits 16..24 combined with MSAA + resolve bit. */
    for (uint32_t sub = 0u; sub < (1u << 9); sub++) {
        const uint32_t mask = NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED |
                              NVMTL_G2_SHAPE_REJECT_RESOLVE |
                              (sub << 16);
        const uint64_t want = expected_non_msaa(mask) | NVMTL_G2_FB_UNSUPPORTED_MSAA;
        uint64_t fb = 0ull;
        char err[160];
        const int st = nvmtl_g2_shape_reject_to_fb(mask, &ctx0, &fb, err, sizeof err);
        if (st != NVMTL_G2_SHAPE_FB_MAP_OK || fb != want) {
            CHECK(0, "high9 subset 0x%03x: st=%d fb=0x%llx want 0x%llx",
                  sub, st, (unsigned long long)fb, (unsigned long long)want);
        }
    }
    g_checks++;
    CHECK(1, "exhaustive high9+MSAA+RESOLVE sweep completed");

    /* All-25-bits union with both MSAA contexts. */
    const uint32_t all = nvmtl_g2_shape_fb_known_reject_mask();
    for (int r = 0; r < 2; r++) {
        const nvmtl_g2_shape_fb_context c = r ? ctx1 : ctx0;
        uint64_t fb = 0ull;
        char err[160];
        const int st = nvmtl_g2_shape_reject_to_fb(all, &c, &fb, err, sizeof err);
        const uint64_t want = expected_non_msaa(all) |
                              (r ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE
                                 : NVMTL_G2_FB_UNSUPPORTED_MSAA);
        CHECK(st == NVMTL_G2_SHAPE_FB_MAP_OK && fb == want,
              "all-bits union resolve=%d: st=%d fb=0x%llx want 0x%llx",
              r, st, (unsigned long long)fb, (unsigned long long)want);
    }

    /* MSAA + RESOLVE reject-bit combination preserves both buckets when
     * independent (ctx no resolve -> 0x400|0x800), and collapses cleanly to
     * 0x800 when the context itself requests resolve. */
    uint64_t fb = 0ull;
    char err[160];
    const uint32_t both = NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED |
                          NVMTL_G2_SHAPE_REJECT_RESOLVE;
    CHECK(nvmtl_g2_shape_reject_to_fb(both, &ctx0, &fb, err, sizeof err) ==
          NVMTL_G2_SHAPE_FB_MAP_OK &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_MSAA | NVMTL_G2_FB_UNSUPPORTED_RESOLVE),
          "MSAA+RESOLVE ctx0 => 0x400|0x800, got 0x%llx", (unsigned long long)fb);
    CHECK(nvmtl_g2_shape_reject_to_fb(both, &ctx1, &fb, err, sizeof err) ==
          NVMTL_G2_SHAPE_FB_MAP_OK && fb == NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
          "MSAA+RESOLVE ctx1 => 0x800, got 0x%llx", (unsigned long long)fb);
}

static void test_unknown_and_context_fail_closed(void)
{
    const nvmtl_g2_shape_fb_context full = ctx_make(4u, 1u, 0u);
    uint64_t fb = 0ull;
    char err[160];

    for (uint32_t b = 25u; b < 32u; b++) {
        const uint32_t unknown = 1u << b;
        fb = 0ull;
        err[0] = '\0';
        int st = nvmtl_g2_shape_reject_to_fb(unknown, &full, &fb, err, sizeof err);
        CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT &&
              fb == NVMTL_G2_FB_INVARIANT_REJECT && err[0] != '\0',
              "unknown bit %u alone fails closed: st=%d fb=0x%llx", b, st,
              (unsigned long long)fb);
        fb = 0ull;
        st = nvmtl_g2_shape_reject_to_fb(unknown | NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,
                                         &full, &fb, err, sizeof err);
        CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT &&
              fb == (NVMTL_G2_FB_UNSUPPORTED_FORMAT | NVMTL_G2_FB_INVARIANT_REJECT),
              "unknown bit %u + known fails closed preserving known: st=%d fb=0x%llx",
              b, st, (unsigned long long)fb);
        fb = 0ull;
        st = nvmtl_g2_shape_reject_to_fb(unknown | NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                                         &full, &fb, err, sizeof err);
        CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT &&
              fb == (NVMTL_G2_FB_UNSUPPORTED_RESOLVE | NVMTL_G2_FB_INVARIANT_REJECT),
              "unknown bit %u + MSAA exact-context fails closed: st=%d fb=0x%llx",
              b, st, (unsigned long long)fb);
    }

    /* Missing context: fail closed with invariant plus legacy pre-resolve bucket. */
    fb = 0ull;
    err[0] = '\0';
    int st = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                                         NULL, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_INVARIANT_REJECT) &&
          err[0] != '\0',
          "null context MSAA missing->fail closed: st=%d fb=0x%llx", st,
          (unsigned long long)fb);
    fb = 0ull;
    st = nvmtl_g2_shape_reject_to_fb(0u, NULL, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT &&
          fb == NVMTL_G2_FB_INVARIANT_REJECT,
          "null context mask0 missing->fail closed: st=%d fb=0x%llx", st,
          (unsigned long long)fb);
    fb = 0ull;
    st = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,
                                     NULL, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_FORMAT | NVMTL_G2_FB_INVARIANT_REJECT),
          "null context COLOR_FORMAT missing->fail closed: st=%d fb=0x%llx", st,
          (unsigned long long)fb);

    nvmtl_g2_shape_fb_context partial = full;
    partial.known = NVMTL_G2_SHAPE_FB_CTX_SAMPLE_COUNT_KNOWN |
                    NVMTL_G2_SHAPE_FB_CTX_COLOR_RESOLVE_KNOWN; /* depth known missing */
    fb = 0ull;
    st = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                                     &partial, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_INVARIANT_REJECT),
          "partial context missing depth->fail closed: st=%d fb=0x%llx", st,
          (unsigned long long)fb);

    /* Malformed context: unknown known flags, out-of-range resolve mask, non-bool depth. */
    nvmtl_g2_shape_fb_context bad = full;
    bad.known = NVMTL_G2_SHAPE_FB_CTX_REQUIRED | (1u << 31);
    fb = 0ull;
    st = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                                     &bad, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_INVARIANT_REJECT),
          "unknown ctx known bit malformed: st=%d fb=0x%llx", st, (unsigned long long)fb);
    bad = full;
    bad.color_resolve_mask = 0x10u;
    fb = 0ull;
    st = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,
                                     &bad, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_FORMAT | NVMTL_G2_FB_INVARIANT_REJECT),
          "out-of-range color resolve mask malformed: st=%d fb=0x%llx", st,
          (unsigned long long)fb);
    bad = full;
    bad.depth_resolve_requested = 2u;
    fb = 0ull;
    st = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                                     &bad, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_FORMAT | NVMTL_G2_FB_INVARIANT_REJECT),
          "non-bool depth resolve malformed: st=%d fb=0x%llx", st, (unsigned long long)fb);

    /* Inconsistent MSAA context: MSAA reject bit with 1x/no-resolve context. */
    const nvmtl_g2_shape_fb_context one_x = ctx_make(1u, 0u, 0u);
    fb = 0ull;
    st = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                                     &one_x, &fb, err, sizeof err);
    CHECK(st == NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT &&
          fb == (NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_INVARIANT_REJECT),
          "MSAA reject with 1x no-resolve context malformed: st=%d fb=0x%llx", st,
          (unsigned long long)fb);

    /* Arg / err handling. */
    CHECK(nvmtl_g2_shape_reject_to_fb(0u, &full, NULL, err, sizeof err) ==
          NVMTL_G2_SHAPE_FB_MAP_ERR_ARG && err[0] != '\0',
          "null out mask rejected");
    fb = 0xDEADBEEFull;
    CHECK(nvmtl_g2_shape_reject_to_fb(0u, &one_x, &fb, NULL, 0u) ==
          NVMTL_G2_SHAPE_FB_MAP_OK && fb == 0ull,
          "null err buffer accepted on success");
    CHECK(strcmp(nvmtl_g2_shape_fb_map_status_name(NVMTL_G2_SHAPE_FB_MAP_OK), "ok") == 0 &&
          strcmp(nvmtl_g2_shape_fb_map_status_name(NVMTL_G2_SHAPE_FB_MAP_ERR_ARG),
                 "null output mask") == 0 &&
          strcmp(nvmtl_g2_shape_fb_map_status_name(NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT),
                 "unknown reject bit") == 0 &&
          strcmp(nvmtl_g2_shape_fb_map_status_name(NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT),
                 "missing legacy context") == 0 &&
          strcmp(nvmtl_g2_shape_fb_map_status_name(NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT),
                 "malformed legacy context") == 0 &&
          strcmp(nvmtl_g2_shape_fb_map_status_name(12345), "unknown") == 0,
          "status names");
}

int main(void)
{
    test_known_bits_and_single_mapping();
    test_context_matrix_and_4x();
    test_combinations_exhaustive();
    test_unknown_and_context_fail_closed();

    if (g_failures != 0) {
        fprintf(stderr, "Item309 G2 shape->FB map: %d checks, %d failures\n",
                g_checks, g_failures);
        return 1;
    }
    printf("Item309 G2 shape->FB map: %d checks, 0 failures\n", g_checks);
    return 0;
}
