/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_native_render_ext.c - Offline ASan+UBSan unit tests for Item 185 (P7-3):
 * Native Render Modern Extensions:
 *   1. IOSurface / CAMetalLayer Native Present handoff (nvmtl_native_present_iosurface.h/.c):
 *      format table, descriptor fail-closed validation + rejection counters, GFX11 Present
 *      flush epilogue (split PWS flush + 64-bit EOP fence), tamper rejection, state machine.
 *   2. Extended GFX11 pixel formats + CB0 emission (BGRA8/RGBA8 UNORM+SRGB, RGBA16F,
 *      RGB10A2/BGR10A2, R8/RG8/R16F/R32F/RG32F), SX RB+ downconvert/epsilon encoding.
 *   3. 4x MSAA state, standard D3D/Metal sample pattern, clean 1x cold-state restore,
 *      D32F SW_MODE=24 depth parity, 4x -> 1x resolve emitter/validator.
 *   4. Instanced & indirect draw PM4: PKT3_NUM_INSTANCES (0 = clean no-op), baseVertex /
 *      baseInstance NGG-VS SGPR pair, PKT3_SET_BASE + DRAW_INDIRECT / DRAW_INDEX_INDIRECT,
 *      UINT16/UINT32 index type via SET_UCONFIG_REG_INDEX idx=2, bounds validation.
 *   5. Combined full-pipeline validate_draw_ib integration + tamper rejection.
 *
 * Strictly offline: ZERO IOKit calls, ZERO Metal/Vulkan calls, ZERO live GPU submissions.
 * All fixtures and identifiers are synthetic.
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_present_iosurface.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                             \
    do {                                                                             \
        if (cond) {                                                                  \
            g_pass++;                                                                \
        } else {                                                                     \
            g_fail++;                                                                \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                            \
    } while (0)

/* ---- Synthetic address fixtures (canonical, aligned, no personal data) ----------------------------------------- */

#define T_RT_VA           0x000100400000ull /* 256B aligned, 64 KiB aligned */
#define T_RT2_VA          0x000100800000ull /* 4 MiB after T_RT_VA */
#define T_DEPTH_VA        0x000100C00000ull /* 64 KiB aligned D32F depth surface */
#define T_FENCE_VA        0x000100A00000ull /* 8B aligned 64-bit EOP fence */
#define T_FENCE_SEQ       0x1122334455667788ull
#define T_ARG_VA          0x000101000000ull /* indirect argument buffer */
#define T_IBO_VA          0x000101200000ull /* index buffer */
#define T_HIGH_RT_VA      0xFFFF800000400000ull /* high canonical 48-bit sign-extended VA */
#define T_VS_ISA_VA       0x00100000ull
#define T_PS_ISA_VA       0x00200000ull

/* ---- Small IB packet-scan helpers for exact decoding assertions ------------------------------------------------ */

static size_t ib_next_packet(const uint32_t *ib, size_t ndw, size_t pos,
                             uint32_t *op_out, uint32_t *payload_out)
{
    if (pos >= ndw)
        return ndw + 1u;
    const uint32_t hdr = ib[pos];
    if ((hdr >> 30) != NVMTL_GFX11_PKT3_TYPE3)
        return ndw + 1u;
    const uint32_t payload = ((hdr >> 16) & 0x3FFFu) + 1u;
    if (op_out) *op_out = (hdr >> 8) & 0xFFu;
    if (payload_out) *payload_out = payload;
    if (pos + 1u + payload > ndw)
        return ndw + 1u;
    return pos + 1u + payload;
}

static size_t ib_find_packet_by_op(const uint32_t *ib, size_t ndw, uint32_t want_op, size_t start)
{
    size_t pos = start;
    while (pos < ndw) {
        uint32_t op = 0u, payload = 0u;
        const size_t next = ib_next_packet(ib, ndw, pos, &op, &payload);
        if (next > ndw)
            return SIZE_MAX;
        if (op == want_op)
            return pos;
        pos = next;
    }
    return SIZE_MAX;
}

static size_t ib_find_ctx_reg_last_pos(const uint32_t *ib, size_t ndw, uint32_t reg)
{
    size_t found = SIZE_MAX;
    size_t pos = 0u;
    while (pos < ndw) {
        uint32_t op = 0u, payload = 0u;
        const size_t next = ib_next_packet(ib, ndw, pos, &op, &payload);
        if (next > ndw)
            break;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload >= 2u) {
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((raw_idx & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i + 1u < payload; i++) {
                if (base + i * 4u == reg)
                    found = pos + 2u + i;
            }
        }
        pos = next;
    }
    return found;
}

static int ib_ctx_reg_value(const uint32_t *ib, size_t ndw, uint32_t reg, uint32_t *val_out)
{
    const size_t pos = ib_find_ctx_reg_last_pos(ib, ndw, reg);
    if (pos == SIZE_MAX)
        return 0;
    if (val_out) *val_out = ib[pos];
    return 1;
}

static size_t ib_find_release_pos(const uint32_t *ib, size_t ndw, int pws_enable,
                                  size_t start, uint32_t *w1_out)
{
    size_t pos = start;
    while (pos < ndw) {
        uint32_t op = 0u, payload = 0u;
        const size_t next = ib_next_packet(ib, ndw, pos, &op, &payload);
        if (next > ndw)
            return SIZE_MAX;
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && payload == 7u) {
            const uint32_t w1 = ib[pos + 1u];
            const int is_pws = (w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u;
            if (is_pws == (pws_enable != 0)) {
                if (w1_out) *w1_out = w1;
                return pos;
            }
        }
        pos = next;
    }
    return SIZE_MAX;
}

static size_t ib_find_acquire_pos(const uint32_t *ib, size_t ndw, size_t start)
{
    return ib_find_packet_by_op(ib, ndw, NVMTL_GFX11_PKT3_ACQUIRE_MEM, start);
}

static int append_word(uint32_t *buf, size_t cap, size_t *ndw, uint32_t w)
{
    if (*ndw >= cap)
        return 0;
    buf[(*ndw)++] = w;
    return 1;
}

/* ================================================================================================================ */
/* Section 1: Present IOSurface handoff                                                                             */
/* ================================================================================================================ */

static nvmtl_present_desc present_base_desc(void)
{
    nvmtl_present_desc d;
    memset(&d, 0, sizeof(d));
    d.surface_id = 0x1234u;
    d.plane = 0u;
    d.share_cookie = 0xAABBCCDD11223344ull;
    d.gpu_va = T_RT_VA;
    d.width = 1920u;
    d.height = 1080u;
    d.bytes_per_row = 1920u * 4u; /* 7680, 256B aligned */
    d.length = (uint64_t)d.bytes_per_row * (uint64_t)d.height;
    d.format = NVMTL_PRESENT_FMT_BGRA8_UNORM;
    d.tiling = (uint32_t)NVMTL_PRESENT_TILING_LINEAR;
    d.fourcc = 0u;
    d.share_format = 0u;
    return d;
}

static int present_stats_invariant(const nvmtl_present_stats *s)
{
    return s->accepted + s->rejected == s->total_checks &&
           s->rejected <= s->total_checks;
}

static void test_present_format_and_names(void)
{
    CHECK(strcmp(nvmtl_present_status_name(NVMTL_PRESENT_OK), "OK") == 0, "status OK name");
    CHECK(strcmp(nvmtl_present_status_name(NVMTL_PRESENT_ERR_ARG), "ERR_ARG") == 0, "status ERR_ARG name");
    CHECK(strcmp(nvmtl_present_status_name(NVMTL_PRESENT_ERR_DESC), "ERR_DESC") == 0, "status ERR_DESC name");
    CHECK(strcmp(nvmtl_present_status_name(NVMTL_PRESENT_ERR_OVERFLOW), "ERR_OVERFLOW") == 0, "status ERR_OVERFLOW name");
    CHECK(strcmp(nvmtl_present_status_name(NVMTL_PRESENT_ERR_STATE), "ERR_STATE") == 0, "status ERR_STATE name");
    CHECK(strcmp(nvmtl_present_status_name(NVMTL_PRESENT_ERR_VALIDATE), "ERR_VALIDATE") == 0, "status ERR_VALIDATE name");
    CHECK(strcmp(nvmtl_present_status_name((nvmtl_present_status)99), "UNKNOWN") == 0, "status unknown name");

    CHECK(strcmp(nvmtl_present_state_name(NVMTL_PRESENT_STATE_IDLE), "IDLE") == 0, "state IDLE name");
    CHECK(strcmp(nvmtl_present_state_name(NVMTL_PRESENT_STATE_ACQUIRED), "ACQUIRED") == 0, "state ACQUIRED name");
    CHECK(strcmp(nvmtl_present_state_name(NVMTL_PRESENT_STATE_RENDERING), "RENDERING") == 0, "state RENDERING name");
    CHECK(strcmp(nvmtl_present_state_name(NVMTL_PRESENT_STATE_FLUSHED), "FLUSHED") == 0, "state FLUSHED name");
    CHECK(strcmp(nvmtl_present_state_name(NVMTL_PRESENT_STATE_PRESENTED), "PRESENTED") == 0, "state PRESENTED name");
    CHECK(strcmp(nvmtl_present_state_name(NVMTL_PRESENT_STATE_RETIRED), "RETIRED") == 0, "state RETIRED name");
    CHECK(strcmp(nvmtl_present_state_name((nvmtl_present_state)77), "UNKNOWN") == 0, "state unknown name");

    CHECK(strcmp(nvmtl_present_format_name(NVMTL_PRESENT_FMT_BGRA8_UNORM), "BGRA8Unorm") == 0, "fmt BGRA8 name");
    CHECK(strcmp(nvmtl_present_format_name(NVMTL_PRESENT_FMT_BGRA8_SRGB), "BGRA8Unorm_sRGB") == 0, "fmt BGRA8 sRGB name");
    CHECK(strcmp(nvmtl_present_format_name(NVMTL_PRESENT_FMT_RGBA16_FLOAT), "RGBA16Float") == 0, "fmt RGBA16F name");
    CHECK(strcmp(nvmtl_present_format_name(NVMTL_PRESENT_FMT_BGR10A2_UNORM), "BGR10A2Unorm") == 0, "fmt BGR10A2 name");
    CHECK(strcmp(nvmtl_present_format_name(NVMTL_PRESENT_FMT_UNSUPPORTED_COMPRESSED), "UnsupportedCompressed") == 0,
          "fmt compressed name");
    CHECK(strcmp(nvmtl_present_format_name(NVMTL_PRESENT_FMT_UNSUPPORTED_P010), "UnsupportedP010") == 0, "fmt P010 name");
    CHECK(strcmp(nvmtl_present_format_name(NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8), "UnsupportedRGBA8") == 0,
          "fmt RGBA8 unsupported name");
    CHECK(strcmp(nvmtl_present_format_name((nvmtl_present_format)0x77), "Unknown") == 0, "fmt unknown name");

    const nvmtl_present_format_info *fi = nvmtl_present_format_lookup(NVMTL_PRESENT_FMT_BGRA8_UNORM);
    CHECK(fi != NULL && fi->bpp == 4u && fi->fourcc == NVMTL_PRESENT_FOURCC_BGRA &&
          fi->share_format == NVMTL_PRESENT_SHARE_FMT_BGRA8, "BGRA8Unorm ABI mapping");
    CHECK(nvmtl_present_format_bpp(NVMTL_PRESENT_FMT_BGRA8_UNORM) == 4u, "BGRA8 bpp helper");
    CHECK(nvmtl_present_format_fourcc(NVMTL_PRESENT_FMT_BGRA8_UNORM) == 0x42475241u, "BGRA8 fourcc");
    CHECK(nvmtl_present_format_share_format(NVMTL_PRESENT_FMT_BGRA8_UNORM) == 1u, "BGRA8 share fmt 1");

    fi = nvmtl_present_format_lookup(NVMTL_PRESENT_FMT_BGRA8_SRGB);
    CHECK(fi != NULL && fi->bpp == 4u && fi->fourcc == NVMTL_PRESENT_FOURCC_BGRA &&
          fi->share_format == NVMTL_PRESENT_SHARE_FMT_BGRA8, "BGRA8Unorm_sRGB same wire format");

    fi = nvmtl_present_format_lookup(NVMTL_PRESENT_FMT_RGBA16_FLOAT);
    CHECK(fi != NULL && fi->bpp == 8u && fi->fourcc == 0x52476841u &&
          fi->share_format == NVMTL_PRESENT_SHARE_FMT_NONE, "RGBA16Float direct-only mapping (8bpp, 'RGhA', share 0)");

    fi = nvmtl_present_format_lookup(NVMTL_PRESENT_FMT_BGR10A2_UNORM);
    CHECK(fi != NULL && fi->bpp == 4u && fi->fourcc == 0x6C313072u &&
          fi->share_format == NVMTL_PRESENT_SHARE_FMT_BGR10A2, "BGR10A2Unorm 'l10r' share 3");

    CHECK(nvmtl_present_format_lookup(NVMTL_PRESENT_FMT_UNSUPPORTED_COMPRESSED) == NULL, "compressed lookup NULL");
    CHECK(nvmtl_present_format_lookup(NVMTL_PRESENT_FMT_UNSUPPORTED_P010) == NULL, "P010 lookup NULL");
    CHECK(nvmtl_present_format_lookup(NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8) == NULL, "RGBA8 lookup NULL");
    CHECK(nvmtl_present_format_bpp(NVMTL_PRESENT_FMT_UNSUPPORTED_P010) == 0u &&
          nvmtl_present_format_fourcc(NVMTL_PRESENT_FMT_UNSUPPORTED_P010) == 0u &&
          nvmtl_present_format_share_format(NVMTL_PRESENT_FMT_UNSUPPORTED_P010) == 0u,
          "unsupported format helpers return 0");

    CHECK(nvmtl_present_va_canonical(0ull) == 1, "va canonical 0");
    CHECK(nvmtl_present_va_canonical(0x00007FFFFFFFFFFFull) == 1, "va canonical low max");
    CHECK(nvmtl_present_va_canonical(0xFFFF800000000000ull) == 1, "va canonical high min");
    CHECK(nvmtl_present_va_canonical(0x0000800000000000ull) == 0, "va non-canonical bit47");
    CHECK(nvmtl_present_va_canonical(0x0001000000000000ull) == 0, "va non-canonical bit48");

    CHECK(nvmtl_present_validate_fence_va(0ull) == 0, "fence va zero invalid");
    CHECK(nvmtl_present_validate_fence_va(0x1004ull) == 0, "fence va 4B unaligned invalid");
    CHECK(nvmtl_present_validate_fence_va(T_FENCE_VA) == 1, "fence va 8B aligned valid");
    CHECK(nvmtl_present_validate_fence_va(0xFFFF800000000008ull) == 1, "fence va high canonical valid");
    CHECK(nvmtl_present_validate_fence_va(0x0001000000000008ull) == 0, "fence va non-canonical invalid");
}

static void test_present_desc_validation(void)
{
    nvmtl_present_stats stats;
    memset(&stats, 0, sizeof(stats));

    nvmtl_present_desc d = present_base_desc();
    uint32_t rej = nvmtl_present_validate_desc(&d, &stats);
    CHECK(rej == NVMTL_PRESENT_REJECT_NONE, "present base descriptor accepted");
    CHECK(stats.total_checks == 1u && stats.accepted == 1u && stats.rejected == 0u, "present stats accepted");
    CHECK(present_stats_invariant(&stats), "present stats invariant after accept");

    d.fourcc = NVMTL_PRESENT_FOURCC_BGRA;
    d.share_format = NVMTL_PRESENT_SHARE_FMT_BGRA8;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == 0u, "present descriptor explicit fourcc/share accepted");

    /* Per-field rejection cases, each from a clean base descriptor. */
    d = present_base_desc();
    d.width = 0u;
    rej = nvmtl_present_validate_desc(&d, NULL);
    CHECK(rej == NVMTL_PRESENT_REJECT_BAD_DIMENSIONS, "reject width 0");

    d = present_base_desc();
    d.width = 16385u;
    CHECK((nvmtl_present_validate_desc(&d, NULL) & NVMTL_PRESENT_REJECT_BAD_DIMENSIONS) != 0u,
          "reject width > 16384");

    d = present_base_desc();
    d.height = 0u;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_DIMENSIONS, "reject height 0");

    d = present_base_desc();
    d.bytes_per_row = 7680u - 128u;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_MISALIGNED_PITCH, "reject non-256B pitch");

    d = present_base_desc();
    d.bytes_per_row = 512u;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_MISALIGNED_PITCH, "reject pitch < width*bpp");

    d = present_base_desc();
    d.bytes_per_row = 0u;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_MISALIGNED_PITCH, "reject pitch 0");

    d = present_base_desc();
    d.format = NVMTL_PRESENT_FMT_UNSUPPORTED_COMPRESSED;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_UNSUPPORTED_FORMAT, "reject compressed format");

    d = present_base_desc();
    d.format = NVMTL_PRESENT_FMT_UNSUPPORTED_P010;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_UNSUPPORTED_FORMAT, "reject P010 format");

    d = present_base_desc();
    d.format = NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_UNSUPPORTED_FORMAT, "reject RGBA8 direct format");

    d = present_base_desc();
    d.gpu_va = 0ull;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_ZERO_VA, "reject zero VA");

    d = present_base_desc();
    d.gpu_va = T_RT_VA + 0x80ull;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_MISALIGNED_VA, "reject 128B misaligned VA");

    d = present_base_desc();
    d.gpu_va = 0x0001000000000000ull;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_INVALID_VA, "reject non-canonical VA");

    d = present_base_desc();
    d.length = 0ull;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_LENGTH, "reject length 0");

    d = present_base_desc();
    d.length--;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_LENGTH, "reject length < pitch*height");

    d = present_base_desc();
    d.surface_id = 0u;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_ZERO_SURFACE_ID, "reject zero surface_id");

    d = present_base_desc();
    d.share_cookie = 0ull;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_ZERO_SHARE_COOKIE, "reject zero share_cookie");

    d = present_base_desc();
    d.plane = 1u;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_PLANE, "reject plane != 0");

    d = present_base_desc();
    d.tiling = (uint32_t)NVMTL_PRESENT_TILING_DISPLAY_TILED;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING, "reject tiled tiling");

    d.tiling = (uint32_t)NVMTL_PRESENT_TILING_COMPRESSED;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING, "reject compressed tiling");

    d = present_base_desc();
    d.fourcc = 0x12345678u;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_FOURCC, "reject mismatched fourcc");

    d = present_base_desc();
    d.fourcc = NVMTL_PRESENT_FOURCC_RGHA;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_FOURCC, "reject BGRA with RGhA fourcc");

    d = present_base_desc();
    d.share_format = NVMTL_PRESENT_SHARE_FMT_BGR10A2;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_SHARE_FORMAT, "reject mismatched share_format");

    /* RGBA16Float requires share_format == 0 (direct-only grant). */
    d = present_base_desc();
    d.format = NVMTL_PRESENT_FMT_RGBA16_FLOAT;
    d.width = 1280u;
    d.height = 720u;
    d.bytes_per_row = 1280u * 8u; /* 10240, 256B aligned */
    d.length = (uint64_t)d.bytes_per_row * d.height;
    d.fourcc = NVMTL_PRESENT_FOURCC_RGHA;
    d.share_format = NVMTL_PRESENT_SHARE_FMT_NONE;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == 0u, "RGBA16Float direct present accepted");
    d.share_format = NVMTL_PRESENT_SHARE_FMT_BGRA8;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == NVMTL_PRESENT_REJECT_BAD_SHARE_FORMAT,
          "RGBA16Float rejects non-zero share_format");

    /* BGRA8_sRGB and BGR10A2 valid descriptors. */
    d = present_base_desc();
    d.format = NVMTL_PRESENT_FMT_BGRA8_SRGB;
    d.fourcc = NVMTL_PRESENT_FOURCC_BGRA;
    d.share_format = NVMTL_PRESENT_SHARE_FMT_BGRA8;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == 0u, "BGRA8_sRGB descriptor accepted");

    d = present_base_desc();
    d.format = NVMTL_PRESENT_FMT_BGR10A2_UNORM;
    d.fourcc = NVMTL_PRESENT_FOURCC_L10R;
    d.share_format = NVMTL_PRESENT_SHARE_FMT_BGR10A2;
    CHECK(nvmtl_present_validate_desc(&d, NULL) == 0u, "BGR10A2 descriptor accepted");

    /* Multiple simultaneous errors accumulate in the bitmask and counters. */
    nvmtl_present_stats s2;
    memset(&s2, 0, sizeof(s2));
    d = present_base_desc();
    d.gpu_va = 0ull;
    d.surface_id = 0u;
    d.plane = 2u;
    rej = nvmtl_present_validate_desc(&d, &s2);
    CHECK((rej & NVMTL_PRESENT_REJECT_ZERO_VA) != 0u &&
          (rej & NVMTL_PRESENT_REJECT_ZERO_SURFACE_ID) != 0u &&
          (rej & NVMTL_PRESENT_REJECT_BAD_PLANE) != 0u, "multi-error bitmask");
    CHECK(s2.total_checks == 1u && s2.rejected == 1u && s2.accepted == 0u &&
          s2.zero_va == 1u && s2.zero_surface_id == 1u && s2.bad_plane == 1u,
          "multi-error stats per reason and single rejected count");
    CHECK(present_stats_invariant(&s2), "present stats invariant after multi-error");

    /* NULL descriptor -> BAD_ARG. */
    nvmtl_present_stats s3;
    memset(&s3, 0, sizeof(s3));
    CHECK(nvmtl_present_validate_desc(NULL, &s3) == NVMTL_PRESENT_REJECT_BAD_ARG, "NULL desc rejected BAD_ARG");
    CHECK(s3.total_checks == 1u && s3.rejected == 1u && s3.bad_arg == 1u &&
          present_stats_invariant(&s3), "NULL desc stats counters");

    /* Aggregate stats counters across many earlier calls. */
    memset(&stats, 0, sizeof(stats));
    for (int i = 0; i < 5; i++) {
        d = present_base_desc();
        d.bytes_per_row = 1000u; /* misaligned */
        CHECK(nvmtl_present_validate_desc(&d, &stats) == NVMTL_PRESENT_REJECT_MISALIGNED_PITCH,
              "aggregate misaligned pitch rejected");
    }
    d = present_base_desc();
    CHECK(nvmtl_present_validate_desc(&d, &stats) == 0u, "aggregate valid accepted");
    CHECK(stats.total_checks == 6u && stats.accepted == 1u && stats.rejected == 5u &&
          stats.misaligned_pitch == 5u, "aggregate stats exact");
    CHECK(present_stats_invariant(&stats), "aggregate stats invariant");
}

static void test_present_epilogue(void)
{
    uint32_t buf[128];
    nvmtl_gfx11_ib ib;
    uint32_t ndw = 0u;
    nvmtl_present_epilogue_info info;

    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    memset(&info, 0xAA, sizeof(info));
    nvmtl_present_status st = nvmtl_present_emit_flush_epilogue(&ib, T_FENCE_VA, T_FENCE_SEQ, 0, &ndw, &info);
    CHECK(st == NVMTL_PRESENT_OK, "emit color-only present epilogue OK");
    CHECK(ndw == NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY && ndw == 28u, "color epilogue 28 dw");
    CHECK(ib.ndw == 28u, "color epilogue appended 28 dw");
    CHECK(info.ndw == 28u && info.packet_count == 5u, "color epilogue info counts");
    CHECK(info.release_w1 == 0x8070F52Du, "color PWS release w1 exact");
    CHECK(info.acquire_w1 == 0x00022800u, "acquire PWS wait word exact");
    CHECK(info.acquire_gcr_cntl == 0x00018000u, "acquire GCR_CNTL GL2_WB|SEQ_FWD exact");
    CHECK(info.fence_w1 == 0x00000528u, "fence w1 exact");
    CHECK(info.fence_w2 == 0x40000000u, "fence w2 DATA_SEL=64BIT exact");
    CHECK(info.fence_va == T_FENCE_VA && info.fence_seq == T_FENCE_SEQ, "fence va/seq roundtrip");
    CHECK(info.depth_active == 0, "color epilogue depth_active 0");
    CHECK(info.saw_vgt_flush == 1 && info.saw_cb_meta_flush == 1 && info.saw_ts_flush == 1, "color epilogue events");
    CHECK(info.saw_pws_release == 1 && info.saw_pws_acquire == 1 && info.saw_gl2_wb == 1 && info.saw_eop_fence == 1,
          "color epilogue flush witnesses");
    CHECK(info.first_bad_dw == 0u && info.error_reason == NULL, "color epilogue info clean");

    /* Exact dword layout: VGT_FLUSH, CB_META flush, PWS RELEASE_MEM(w2=0), ACQUIRE_MEM(GL2 WB), 64-bit EOP fence. */
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u), "dw0 VGT_FLUSH header");
    CHECK(buf[1] == (NVMTL_GFX11_EVENT_TYPE(36u) | NVMTL_GFX11_EVENT_INDEX(0u)), "dw1 VGT_FLUSH event word");
    CHECK(buf[2] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u), "dw2 CB_META header");
    CHECK(buf[3] == (NVMTL_GFX11_EVENT_TYPE(46u) | NVMTL_GFX11_EVENT_INDEX(0u)), "dw3 CB_META event word");
    CHECK(buf[4] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u), "dw4 PWS RELEASE_MEM header");
    CHECK(buf[5] == 0x8070F52Du, "dw5 PWS RELEASE_MEM w1");
    for (size_t i = 6u; i <= 11u; i++) {
        CHECK(buf[i] == 0u, "PWS RELEASE_MEM w2..w7 zero (split PWS/fence invariant)");
    }
    CHECK(buf[12] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u), "dw12 ACQUIRE_MEM header");
    CHECK(buf[13] == 0x00022800u && buf[14] == 0xFFFFFFFFu && buf[15] == 0x01FFFFFFu, "ACQUIRE_MEM wait words");
    CHECK(buf[16] == 0u && buf[17] == 0u && buf[18] == 0x80000000u && buf[19] == 0x00018000u, "ACQUIRE_MEM PWS_ENA/GCR");
    CHECK(buf[20] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u), "dw20 EOP fence header");
    CHECK(buf[21] == 0x00000528u && (buf[21] & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) == 0u, "EOP fence PWS_ENABLE=0");
    CHECK(buf[22] == 0x40000000u, "EOP fence DATA_SEL=64BIT");
    CHECK(buf[23] == (uint32_t)(T_FENCE_VA & 0xFFFFFFFFull) &&
          buf[24] == (uint32_t)(T_FENCE_VA >> 32), "EOP fence VA lo/hi");
    CHECK(buf[25] == (uint32_t)(T_FENCE_SEQ & 0xFFFFFFFFull) &&
          buf[26] == (uint32_t)(T_FENCE_SEQ >> 32), "EOP fence seq lo/hi");
    CHECK(buf[27] == 0u, "EOP fence INT_CTXID zero");

    /* Validator accepts the emitted color epilogue and rejects it when expected as depth-active. */
    nvmtl_present_epilogue_info vinfo;
    CHECK(nvmtl_present_validate_epilogue(buf, 28u, 0, &vinfo) == NVMTL_PRESENT_OK, "validate color epilogue OK");
    CHECK(vinfo.ndw == 28u && vinfo.packet_count == 5u && vinfo.depth_active == 0 &&
          vinfo.fence_va == T_FENCE_VA && vinfo.fence_seq == T_FENCE_SEQ, "validated color epilogue info");
    CHECK(nvmtl_present_validate_epilogue(buf, 28u, 1, &vinfo) == NVMTL_PRESENT_ERR_VALIDATE,
          "color epilogue rejected when depth expected");

    /* Depth-active epilogue: 26 dw / 4 packets, event 20, no separate CB_META event. */
    uint32_t dbuf[128];
    nvmtl_gfx11_ib dib;
    nvmtl_gfx11_ib_init(&dib, dbuf, 128u);
    ndw = 0u;
    st = nvmtl_present_emit_flush_epilogue(&dib, T_FENCE_VA, T_FENCE_SEQ, 1, &ndw, &info);
    CHECK(st == NVMTL_PRESENT_OK, "emit depth-active present epilogue OK");
    CHECK(ndw == NVMTL_PRESENT_EPILOGUE_DW_DEPTH_ACTIVE && ndw == 26u && dib.ndw == 26u, "depth epilogue 26 dw");
    CHECK(info.packet_count == 4u && info.depth_active == 1, "depth epilogue 4 packets");
    CHECK(info.release_w1 == 0x8070F514u, "depth PWS release w1 event20 exact");
    CHECK(info.saw_vgt_flush == 1 && info.saw_cb_meta_flush == 0 && info.saw_ts_flush == 1, "depth epilogue events");
    CHECK(info.saw_pws_release == 1 && info.saw_pws_acquire == 1 && info.saw_gl2_wb == 1 && info.saw_eop_fence == 1,
          "depth epilogue witnesses");
    CHECK(dbuf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u) &&
          dbuf[1] == (NVMTL_GFX11_EVENT_TYPE(36u) | NVMTL_GFX11_EVENT_INDEX(0u)), "depth dw0 VGT_FLUSH");
    CHECK(dbuf[2] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u) && dbuf[3] == 0x8070F514u,
          "depth dw2 PWS RELEASE_MEM");
    for (size_t i = 4u; i <= 9u; i++) {
        CHECK(dbuf[i] == 0u, "depth PWS RELEASE_MEM w2..w7 zero");
    }
    CHECK(dbuf[10] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u) &&
          dbuf[17] == 0x00018000u, "depth ACQUIRE_MEM GL2 WB");
    CHECK(dbuf[18] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u) &&
          dbuf[19] == 0x00000528u && dbuf[20] == 0x40000000u, "depth EOP fence packet");
    CHECK(dbuf[21] == (uint32_t)(T_FENCE_VA & 0xFFFFFFFFull) && dbuf[25] == 0u, "depth EOP fence VA/ctx");
    CHECK(nvmtl_present_validate_epilogue(dbuf, 26u, 1, &vinfo) == NVMTL_PRESENT_OK, "validate depth epilogue OK");
    CHECK(vinfo.release_w1 == 0x8070F514u && vinfo.packet_count == 4u, "validated depth epilogue info");
    CHECK(nvmtl_present_validate_epilogue(dbuf, 26u, 0, &vinfo) == NVMTL_PRESENT_ERR_VALIDATE,
          "depth epilogue rejected when color expected");

    /* Argument & fence failures never consume IB. */
    uint32_t small[64];
    nvmtl_gfx11_ib sib;
    nvmtl_gfx11_ib_init(&sib, small, 64u);
    small[0] = 0xDEADBEEFu;
    sib.ndw = 1u;
    info.error_reason = NULL;
    CHECK(nvmtl_present_emit_flush_epilogue(NULL, T_FENCE_VA, 1ull, 0, &ndw, &info) == NVMTL_PRESENT_ERR_ARG,
          "emit NULL ib ERR_ARG");
    CHECK(nvmtl_present_emit_flush_epilogue(&sib, T_FENCE_VA, 1ull, 2, &ndw, &info) == NVMTL_PRESENT_ERR_ARG,
          "emit depth_active 2 ERR_ARG");
    CHECK(info.error_reason != NULL && sib.ndw == 1u && small[0] == 0xDEADBEEFu, "ERR_ARG leaves IB untouched");
    CHECK(nvmtl_present_emit_flush_epilogue(&sib, 0ull, 1ull, 0, &ndw, &info) == NVMTL_PRESENT_ERR_DESC,
          "emit zero fence VA ERR_DESC");
    CHECK(nvmtl_present_emit_flush_epilogue(&sib, T_FENCE_VA + 4ull, 1ull, 0, &ndw, &info) == NVMTL_PRESENT_ERR_DESC,
          "emit 4B-misaligned fence VA ERR_DESC");
    CHECK(nvmtl_present_emit_flush_epilogue(&sib, 0x0001000000000000ull, 1ull, 0, &ndw, &info) == NVMTL_PRESENT_ERR_DESC,
          "emit non-canonical fence VA ERR_DESC");
    CHECK(sib.ndw == 1u && small[0] == 0xDEADBEEFu, "fence failures leave IB untouched");

    /* Capacity overflow rollback. */
    uint32_t capbuf[32];
    nvmtl_gfx11_ib cib;
    nvmtl_gfx11_ib_init(&cib, capbuf, 27u);
    capbuf[0] = 0xCAFEBABEu;
    cib.ndw = 1u;
    CHECK(nvmtl_present_emit_flush_epilogue(&cib, T_FENCE_VA, 1ull, 0, &ndw, &info) == NVMTL_PRESENT_ERR_OVERFLOW,
          "emit color overflow at cap 27");
    CHECK(cib.ndw == 1u && capbuf[0] == 0xCAFEBABEu && info.error_reason != NULL, "overflow rollback preserves prefix");
    nvmtl_gfx11_ib_init(&cib, capbuf, 26u);
    CHECK(nvmtl_present_emit_flush_epilogue(&cib, T_FENCE_VA, 1ull, 1, &ndw, &info) == NVMTL_PRESENT_OK,
          "emit depth fits exact cap 26");
    CHECK(cib.ndw == 26u && ndw == 26u, "depth exact capacity consumed");
    CHECK(nvmtl_present_emit_flush_epilogue(&cib, T_FENCE_VA, 1ull, 0, &ndw, &info) == NVMTL_PRESENT_ERR_OVERFLOW,
          "second emit overflows remaining capacity");

    /* Tamper tests on color epilogue copies. */
    uint32_t base[28];
    memcpy(base, buf, sizeof(base));
    uint32_t t[32];
    nvmtl_present_epilogue_info ti;

    memset(t, 0, sizeof(t));
    memcpy(t, base, sizeof(base));
    t[6] = 0x00000001u; /* merged PWS w2 non-zero */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE &&
          ti.first_bad_dw == 6u && ti.error_reason != NULL, "tamper merged PWS w2 rejected at dw6");

    memcpy(t, base, sizeof(base));
    t[5] = 0x8070352Du; /* legacy release w1 without GLV/GL1 INV */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE &&
          ti.first_bad_dw == 5u, "tamper PWS release w1 rejected at dw5");

    memcpy(t, base, sizeof(base));
    t[19] = 0x00010000u; /* clear GL2_WB in ACQUIRE_MEM GCR_CNTL */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE &&
          ti.first_bad_dw == 19u, "tamper ACQUIRE GCR_CNTL missing GL2_WB rejected");

    memcpy(t, base, sizeof(base));
    t[13] = 0x00002000u; /* wrong PWS wait stage */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "tamper ACQUIRE w1 rejected");

    memcpy(t, base, sizeof(base));
    t[14] = 0x7FFFFFFFu; /* GCR_SIZE wrong */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "tamper ACQUIRE GCR_SIZE rejected");

    memcpy(t, base, sizeof(base));
    t[18] = 0u; /* PWS_ENA cleared */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "tamper ACQUIRE PWS_ENA cleared rejected");

    memcpy(t, base, sizeof(base));
    t[21] |= NVMTL_GFX11_S_491_PWS_ENABLE(1u); /* merged PWS into fence */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE &&
          ti.first_bad_dw == 21u, "tamper EOP fence PWS_ENABLE=1 rejected");

    memcpy(t, base, sizeof(base));
    t[22] = 0u; /* DATA_SEL no longer 64BIT */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE &&
          ti.first_bad_dw == 22u, "tamper EOP fence DATA_SEL=0 rejected");

    memcpy(t, base, sizeof(base));
    t[23] = 4u; /* misaligned fence VA */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "tamper EOP fence misaligned VA rejected");

    memcpy(t, base, sizeof(base));
    t[27] = 1u; /* non-zero INT_CTXID */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE &&
          ti.first_bad_dw == 27u, "tamper EOP fence INT_CTXID non-zero rejected");

    memcpy(t, base, sizeof(base));
    t[0] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NOP, 1u); /* wrong first packet */
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "tamper VGT_FLUSH header rejected");

    memcpy(t, base, sizeof(base));
    t[1] = NVMTL_GFX11_EVENT_TYPE(45u) | NVMTL_GFX11_EVENT_INDEX(0u);
    CHECK(nvmtl_present_validate_epilogue(t, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "tamper VGT_FLUSH event word rejected");

    memcpy(t, base, sizeof(base));
    t[27] = 0u;
    t[28] = 0u;
    CHECK(nvmtl_present_validate_epilogue(t, 27u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "truncated epilogue rejected");
    CHECK(nvmtl_present_validate_epilogue(t, 29u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "trailing dword epilogue rejected");
    CHECK(nvmtl_present_validate_epilogue(NULL, 28u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "NULL epilogue rejected");
    CHECK(nvmtl_present_validate_epilogue(base, 0u, 0, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "empty epilogue rejected");
    CHECK(nvmtl_present_validate_epilogue(base, 28u, 2, &ti) == NVMTL_PRESENT_ERR_VALIDATE,
          "invalid expect_depth_active rejected");
}

static void test_present_tracker(void)
{
    nvmtl_present_tracker tr;
    memset(&tr, 0x55, sizeof(tr));
    nvmtl_present_tracker_init(&tr);
    CHECK(tr.state == NVMTL_PRESENT_STATE_IDLE, "tracker starts IDLE");
    CHECK(tr.present_count == 0u && tr.has_desc == 0 && tr.stats.total_checks == 0u, "tracker init zeroed");
    nvmtl_present_tracker_init(NULL);

    uint32_t buf[256];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    nvmtl_present_desc d = present_base_desc();
    nvmtl_present_epilogue_info info;

    /* Out-of-order calls from IDLE. */
    CHECK(nvmtl_present_begin_render(&tr) == NVMTL_PRESENT_ERR_STATE && tr.stats.out_of_order == 1u,
          "begin_render from IDLE rejected");
    CHECK(nvmtl_present_emit_epilogue(&tr, &ib, T_FENCE_VA, 1ull, 0, NULL) == NVMTL_PRESENT_ERR_STATE &&
          tr.stats.out_of_order == 2u && ib.ndw == 0u, "emit_epilogue from IDLE rejected");
    CHECK(nvmtl_present_present(&tr) == NVMTL_PRESENT_ERR_STATE && tr.stats.out_of_order == 3u,
          "present from IDLE rejected");
    CHECK(nvmtl_present_retire(&tr) == NVMTL_PRESENT_ERR_STATE && tr.stats.out_of_order == 4u,
          "retire from IDLE rejected");

    /* Invalid descriptor rejected and counted. */
    nvmtl_present_desc bad = present_base_desc();
    bad.bytes_per_row = 100u;
    CHECK(nvmtl_present_acquire(&tr, &bad) == NVMTL_PRESENT_ERR_DESC, "acquire invalid desc rejected");
    CHECK(tr.state == NVMTL_PRESENT_STATE_IDLE && tr.stats.misaligned_pitch == 1u &&
          tr.stats.rejected == 5u && tr.stats.accepted == 0u, "acquire reject counters");

    /* Happy path: IDLE -> ACQUIRED -> RENDERING -> FLUSHED -> PRESENTED -> RETIRED. */
    CHECK(nvmtl_present_acquire(&tr, &d) == NVMTL_PRESENT_OK, "acquire valid desc OK");
    CHECK(tr.state == NVMTL_PRESENT_STATE_ACQUIRED && tr.has_desc == 1 &&
          tr.desc.surface_id == d.surface_id && tr.desc.gpu_va == d.gpu_va, "acquired state + desc copy");
    CHECK(nvmtl_present_acquire(&tr, &d) == NVMTL_PRESENT_ERR_STATE &&
          tr.stats.out_of_order == 5u, "double acquire while ACQUIRED rejected");
    CHECK(nvmtl_present_begin_render(&tr) == NVMTL_PRESENT_OK &&
          tr.state == NVMTL_PRESENT_STATE_RENDERING, "begin_render -> RENDERING");
    CHECK(nvmtl_present_begin_render(&tr) == NVMTL_PRESENT_ERR_STATE &&
          tr.stats.out_of_order == 6u, "double begin_render rejected");

    /* Bad fence and overflow at emit keep state RENDERING and count reasons. */
    memcpy(&info, &(nvmtl_present_epilogue_info){0}, sizeof(info));
    CHECK(nvmtl_present_emit_epilogue(&tr, &ib, 4ull, 1ull, 0, &info) == NVMTL_PRESENT_ERR_DESC,
          "tracker emit misaligned fence rejected");
    CHECK(tr.state == NVMTL_PRESENT_STATE_RENDERING && tr.stats.bad_fence_va == 1u &&
          info.error_reason != NULL && ib.ndw == 0u, "tracker bad fence stats");
    CHECK(nvmtl_present_emit_epilogue(&tr, &ib, T_FENCE_VA, 1ull, 3, &info) == NVMTL_PRESENT_ERR_ARG &&
          tr.state == NVMTL_PRESENT_STATE_RENDERING && tr.stats.bad_arg == 1u,
          "tracker emit bad depth flag rejected");

    uint32_t tiny[8];
    nvmtl_gfx11_ib tib;
    nvmtl_gfx11_ib_init(&tib, tiny, 8u);
    CHECK(nvmtl_present_emit_epilogue(&tr, &tib, T_FENCE_VA, 1ull, 0, &info) == NVMTL_PRESENT_ERR_OVERFLOW &&
          tr.state == NVMTL_PRESENT_STATE_RENDERING && tr.stats.ib_overflow == 1u && tib.ndw == 0u,
          "tracker emit overflow rejected and counted");

    CHECK(nvmtl_present_emit_epilogue(&tr, &ib, T_FENCE_VA, T_FENCE_SEQ, 0, &info) == NVMTL_PRESENT_OK,
          "tracker emit epilogue OK");
    CHECK(tr.state == NVMTL_PRESENT_STATE_FLUSHED && tr.epilogue_dw == 28u &&
          tr.fence_va == T_FENCE_VA && tr.fence_seq == T_FENCE_SEQ && ib.ndw == 28u,
          "tracker FLUSHED state fields");
    CHECK(nvmtl_present_retire(&tr) == NVMTL_PRESENT_ERR_STATE && tr.stats.out_of_order == 7u,
          "retire before present rejected");

    CHECK(nvmtl_present_present(&tr) == NVMTL_PRESENT_OK && tr.state == NVMTL_PRESENT_STATE_PRESENTED &&
          tr.present_count == 1u, "present -> PRESENTED");
    CHECK(nvmtl_present_present(&tr) == NVMTL_PRESENT_ERR_STATE && tr.stats.double_present == 1u,
          "double present rejected");
    CHECK(nvmtl_present_acquire(&tr, &d) == NVMTL_PRESENT_ERR_STATE && tr.stats.double_present == 2u,
          "acquire while PRESENTED double-present rejected");
    CHECK(nvmtl_present_retire(&tr) == NVMTL_PRESENT_OK && tr.state == NVMTL_PRESENT_STATE_RETIRED,
          "retire -> RETIRED");
    CHECK(nvmtl_present_retire(&tr) == NVMTL_PRESENT_ERR_STATE && tr.stats.out_of_order == 8u,
          "double retire rejected");

    /* Reacquire after RETIRED and run a depth-active present cycle. */
    nvmtl_present_desc d2 = present_base_desc();
    d2.format = NVMTL_PRESENT_FMT_BGR10A2_UNORM;
    d2.fourcc = NVMTL_PRESENT_FOURCC_L10R;
    d2.share_format = NVMTL_PRESENT_SHARE_FMT_BGR10A2;
    d2.surface_id = 0x5678u;
    CHECK(nvmtl_present_acquire(&tr, &d2) == NVMTL_PRESENT_OK &&
          tr.state == NVMTL_PRESENT_STATE_ACQUIRED && tr.desc.surface_id == 0x5678u,
          "reacquire after RETIRED OK");
    CHECK(nvmtl_present_begin_render(&tr) == NVMTL_PRESENT_OK, "second cycle begin_render OK");
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_present_emit_epilogue(&tr, &ib, T_FENCE_VA, 0x55ull, 1, &info) == NVMTL_PRESENT_OK,
          "second cycle depth epilogue OK");
    CHECK(tr.state == NVMTL_PRESENT_STATE_FLUSHED && tr.epilogue_dw == 26u && ib.ndw == 26u &&
          info.release_w1 == 0x8070F514u, "second cycle depth FLUSHED");
    CHECK(nvmtl_present_present(&tr) == NVMTL_PRESENT_OK && tr.present_count == 2u &&
          tr.state == NVMTL_PRESENT_STATE_PRESENTED, "second present OK");
    CHECK(nvmtl_present_retire(&tr) == NVMTL_PRESENT_OK && tr.state == NVMTL_PRESENT_STATE_RETIRED,
          "second retire OK");

    CHECK(tr.stats.accepted == 2u && tr.stats.rejected + tr.stats.accepted == tr.stats.total_checks,
          "tracker final stats invariant");
    CHECK(present_stats_invariant(&tr.stats), "tracker stats helper invariant");

    /* NULL tracker guards. */
    CHECK(nvmtl_present_acquire(NULL, &d) == NVMTL_PRESENT_ERR_ARG, "NULL tracker acquire ERR_ARG");
    CHECK(nvmtl_present_begin_render(NULL) == NVMTL_PRESENT_ERR_ARG, "NULL tracker begin_render ERR_ARG");
    CHECK(nvmtl_present_emit_epilogue(NULL, &ib, T_FENCE_VA, 1ull, 0, NULL) == NVMTL_PRESENT_ERR_ARG,
          "NULL tracker emit ERR_ARG");
    CHECK(nvmtl_present_present(NULL) == NVMTL_PRESENT_ERR_ARG, "NULL tracker present ERR_ARG");
    CHECK(nvmtl_present_retire(NULL) == NVMTL_PRESENT_ERR_ARG, "NULL tracker retire ERR_ARG");
}

/* ================================================================================================================ */
/* Section 2: Extended formats + CB0 emission                                                                       */
/* ================================================================================================================ */

static void test_ext_formats_and_sx(void)
{
    CHECK(strcmp(nvmtl_gfx11_ext_status_name(NVMTL_GFX11_EXT_OK), "OK") == 0, "ext status OK name");
    CHECK(strcmp(nvmtl_gfx11_ext_status_name(NVMTL_GFX11_EXT_ERR_FORMAT), "ERR_FORMAT") == 0, "ext status ERR_FORMAT");
    CHECK(strcmp(nvmtl_gfx11_ext_status_name(NVMTL_GFX11_EXT_ERR_MSAA), "ERR_MSAA") == 0, "ext status ERR_MSAA");
    CHECK(strcmp(nvmtl_gfx11_ext_status_name(NVMTL_GFX11_EXT_ERR_INDIRECT), "ERR_INDIRECT") == 0, "ext status ERR_INDIRECT");
    CHECK(strcmp(nvmtl_gfx11_ext_status_name(NVMTL_GFX11_EXT_ERR_VALIDATE), "ERR_VALIDATE") == 0, "ext status ERR_VALIDATE");
    CHECK(strcmp(nvmtl_gfx11_ext_status_name((nvmtl_gfx11_ext_status)99), "UNKNOWN") == 0, "ext status unknown name");

    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_RGBA16_FLOAT), "RGBA16Float") == 0, "ext fmt RGBA16F name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_BGR10A2_UNORM), "BGR10A2Unorm") == 0, "ext fmt BGR10A2 name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_RG32_FLOAT), "RG32Float") == 0, "ext fmt RG32F name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_INVALID), "Invalid") == 0, "ext fmt invalid name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED), "UnsupportedCompressed") == 0,
          "ext fmt compressed name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_UNSUPPORTED_ASTC), "UnsupportedASTC") == 0, "ext fmt ASTC name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_UNSUPPORTED_DCC), "UnsupportedDCC") == 0, "ext fmt DCC name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name(NVMTL_GFX11_FMT_UNSUPPORTED_DEPTH), "UnsupportedDepth") == 0,
          "ext fmt depth name");
    CHECK(strcmp(nvmtl_gfx11_ext_format_name((nvmtl_gfx11_ext_format)0x7F), "Unknown") == 0, "ext fmt unknown name");

    /* Exact CB_COLOR0_INFO words + bpp for all 12 supported formats. */
    struct fmt_expect {
        nvmtl_gfx11_ext_format fmt;
        const char *name;
        uint32_t bpp;
        uint32_t cb_info;
        uint32_t force_alpha1;
        uint32_t sx_dc;
        uint32_t sx_eps;
        uint32_t round_mode;
    };
    static const struct fmt_expect fexp[] = {
        { NVMTL_GFX11_FMT_BGRA8_UNORM,    "BGRA8Unorm",        4u, 0x0002880Au, 0u, 5u, 6u, 0u },
        { NVMTL_GFX11_FMT_BGRA8_SRGB,     "BGRA8Unorm_sRGB",   4u, 0x00028E0Au, 0u, 5u, 0u, 0u },
        { NVMTL_GFX11_FMT_RGBA8_UNORM,    "RGBA8Unorm",        4u, 0x0002800Au, 0u, 5u, 6u, 0u },
        { NVMTL_GFX11_FMT_RGBA8_SRGB,     "RGBA8Unorm_sRGB",   4u, 0x0002860Au, 0u, 5u, 0u, 0u },
        { NVMTL_GFX11_FMT_RGBA16_FLOAT,   "RGBA16Float",       8u, 0x0006070Cu, 0u, 0u, 0u, 1u },
        { NVMTL_GFX11_FMT_RGB10A2_UNORM,  "RGB10A2Unorm",      4u, 0x00028009u, 0u, 4u, 2u, 0u },
        { NVMTL_GFX11_FMT_BGR10A2_UNORM,  "BGR10A2Unorm",      4u, 0x00028809u, 0u, 4u, 2u, 0u },
        { NVMTL_GFX11_FMT_R8_UNORM,       "R8Unorm",           1u, 0x00028001u, 1u, 5u, 6u, 0u },
        { NVMTL_GFX11_FMT_RG8_UNORM,      "RG8Unorm",          2u, 0x00028003u, 1u, 5u, 6u, 0u },
        { NVMTL_GFX11_FMT_R16_FLOAT,      "R16Float",          2u, 0x00060702u, 1u, 9u, 0u, 1u },
        { NVMTL_GFX11_FMT_R32_FLOAT,      "R32Float",          4u, 0x00060704u, 1u, 0u, 0u, 1u },
        { NVMTL_GFX11_FMT_RG32_FLOAT,     "RG32Float",         8u, 0x0006070Bu, 1u, 0u, 0u, 1u },
    };
    CHECK(sizeof(fexp) / sizeof(fexp[0]) == 12u, "12 supported extended formats");
    for (size_t i = 0u; i < sizeof(fexp) / sizeof(fexp[0]); i++) {
        const nvmtl_gfx11_ext_format_info *fi = nvmtl_gfx11_ext_format_lookup(fexp[i].fmt);
        CHECK(fi != NULL, "format lookup non-NULL");
        if (!fi) continue;
        CHECK(fi->format == fexp[i].fmt, "format entry enum match");
        CHECK(strcmp(fi->name, fexp[i].name) == 0, "format entry name match");
        CHECK(fi->bpp == fexp[i].bpp && nvmtl_gfx11_ext_format_bpp(fexp[i].fmt) == fexp[i].bpp, "format bpp match");
        CHECK(fi->cb_color_info == fexp[i].cb_info, "format CB_COLOR0_INFO exact word");
        CHECK(fi->force_dst_alpha_1 == fexp[i].force_alpha1, "format FORCE_DST_ALPHA_1 match");
        CHECK(fi->sx_downconvert_fp16 == fexp[i].sx_dc && fi->sx_epsilon_fp16 == fexp[i].sx_eps,
              "format default SX downconvert/epsilon match");
        CHECK(fi->round_mode == fexp[i].round_mode && fi->simple_float == 1u, "format SIMPLE_FLOAT/ROUND_MODE");
        const uint32_t composed = (fi->cb_format & 0x1Fu) |
                                  ((fi->number_type & 0x7u) << 8) |
                                  ((fi->comp_swap & 0x3u) << 11) |
                                  ((fi->blend_clamp & 1u) << 15) |
                                  ((fi->blend_bypass & 1u) << 16) |
                                  ((fi->simple_float & 1u) << 17) |
                                  ((fi->round_mode & 1u) << 18);
        CHECK(composed == fi->cb_color_info, "format cb_color_info field composition");
    }

    CHECK(nvmtl_gfx11_ext_format_lookup(NVMTL_GFX11_FMT_INVALID) == NULL, "INVALID lookup NULL");
    CHECK(nvmtl_gfx11_ext_format_lookup(NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED) == NULL, "compressed lookup NULL");
    CHECK(nvmtl_gfx11_ext_format_lookup(NVMTL_GFX11_FMT_UNSUPPORTED_ASTC) == NULL, "ASTC lookup NULL");
    CHECK(nvmtl_gfx11_ext_format_lookup(NVMTL_GFX11_FMT_UNSUPPORTED_DCC) == NULL, "DCC lookup NULL");
    CHECK(nvmtl_gfx11_ext_format_lookup(NVMTL_GFX11_FMT_UNSUPPORTED_DEPTH) == NULL, "depth lookup NULL");
    CHECK(nvmtl_gfx11_ext_format_bpp(NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED) == 0u, "unsupported bpp 0");

    /* SX RB+ downconvert / epsilon encoding. */
    uint32_t dc = 99u, eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_RGBA16_FLOAT, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 0u && eps == 0u, "RGBA16F FP16 no downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_RGBA16_FLOAT, NVMTL_V_028714_SPI_SHADER_32_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 0u && eps == 0u, "RGBA16F 32_ABGR no downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 5u && eps == 6u, "BGRA8Unorm FP16 -> 8_8_8_8 + eps 0.5");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 5u, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 0u && eps == 0u, "BGRA8Unorm UNORM16 no downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 7u, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 5u && eps == 6u, "BGRA8Unorm UINT16 downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_SRGB, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 5u && eps == 0u, "BGRA8_sRGB FP16 downconvert without epsilon");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_RGBA8_SRGB, 8u, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 5u && eps == 0u, "RGBA8_sRGB SINT16 downconvert without epsilon");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_RGBA8_UNORM, NVMTL_V_028714_SPI_SHADER_32_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 0u && eps == 0u, "RGBA8Unorm 32_ABGR no downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_RGB10A2_UNORM, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 4u && eps == 2u, "RGB10A2 FP16 -> 2_10_10_10 + 10-bit eps");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGR10A2_UNORM, 8u, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 4u && eps == 2u, "BGR10A2 SINT16 -> 2_10_10_10 + 10-bit eps");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_R8_UNORM, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 5u && eps == 6u, "R8 FP16 downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_RG8_UNORM, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 5u && eps == 6u, "RG8 FP16 downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_R16_FLOAT, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 9u && eps == 0u, "R16F FP16 -> 16_16_GR");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_R32_FLOAT, 1u, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 1u && eps == 0u, "R32F SPI 32_R -> 32_R");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_R32_FLOAT, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 0u && eps == 0u, "R32F FP16 no downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_R32_FLOAT, 2u, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 0u && eps == 0u, "R32F 32_GR no downconvert");
    dc = 99u; eps = 99u;
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_RG32_FLOAT, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dc, &eps) ==
          NVMTL_GFX11_EXT_OK && dc == 0u && eps == 0u, "RG32F FP16 no downconvert");

    /* Fail-closed SX inputs. */
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED, 4u, &dc, &eps) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "SX unsupported format rejected");
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 0u, &dc, &eps) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "SX spi 0 rejected");
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 10u, &dc, &eps) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "SX spi 10 rejected");
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 0x14u, &dc, &eps) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "SX spi upper bits rejected");
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 0x10u, &dc, &eps) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "SX spi 0x10 rejected");
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 4u, NULL, &eps) == NVMTL_GFX11_EXT_ERR_ARG,
          "SX NULL downconvert rejected");
    CHECK(nvmtl_gfx11_ext_sx_encode(NVMTL_GFX11_FMT_BGRA8_UNORM, 4u, &dc, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "SX NULL epsilon rejected");
}

static nvmtl_gfx11_ext_rt_desc ext_rt_base(void)
{
    nvmtl_gfx11_ext_rt_desc rt;
    memset(&rt, 0, sizeof(rt));
    rt.gpu_va = T_RT_VA;
    rt.width = 1920u;
    rt.height = 1080u;
    rt.pitch_bytes = 1920u * 4u;
    rt.format = NVMTL_GFX11_FMT_BGRA8_UNORM;
    rt.sample_count = 1u;
    rt.write_mask = 0u;
    return rt;
}

static void test_ext_rt_and_cb0(void)
{
    nvmtl_gfx11_ext_rt_desc rt = ext_rt_base();
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "ext rt valid");
    CHECK(nvmtl_gfx11_ext_rt_min_span_bytes(&rt) == 7680ull * 1080ull, "ext rt min span 1x");
    rt.sample_count = 4u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "ext rt 4x valid");
    CHECK(nvmtl_gfx11_ext_rt_min_span_bytes(&rt) == 7680ull * 1080ull * 4ull, "ext rt min span 4x");

    CHECK(nvmtl_gfx11_ext_rt_validate(NULL) == NVMTL_GFX11_EXT_ERR_ARG, "rt NULL rejected");
    CHECK(nvmtl_gfx11_ext_rt_min_span_bytes(NULL) == 0ull, "min span NULL 0");

    rt = ext_rt_base();
    rt.format = NVMTL_GFX11_FMT_INVALID;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_FORMAT, "rt invalid format rejected");
    rt.format = NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_FORMAT, "rt compressed format rejected");
    rt.format = NVMTL_GFX11_FMT_UNSUPPORTED_DEPTH;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_FORMAT, "rt depth format rejected");
    CHECK(nvmtl_gfx11_ext_rt_min_span_bytes(&rt) == 0ull, "min span invalid format 0");

    rt = ext_rt_base();
    rt.sample_count = 2u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_MSAA, "rt sample_count 2 rejected");
    rt.sample_count = 0u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_MSAA, "rt sample_count 0 rejected");

    rt = ext_rt_base();
    rt.width = 0u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_DIM, "rt width 0 rejected");
    rt = ext_rt_base();
    rt.height = 16385u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_DIM, "rt height > 16384 rejected");

    rt = ext_rt_base();
    rt.gpu_va = 0ull;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_VA, "rt zero VA rejected");
    rt.gpu_va = T_RT_VA + 128ull;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_VA, "rt 128B misaligned VA rejected");
    rt.gpu_va = 0x0001000000000000ull;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_VA, "rt non-canonical VA rejected");
    rt.gpu_va = T_HIGH_RT_VA;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "rt high canonical VA accepted");

    rt = ext_rt_base();
    rt.pitch_bytes = 0u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_PITCH, "rt pitch 0 rejected");
    rt.pitch_bytes = 100u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_PITCH, "rt pitch 100 rejected");
    rt.pitch_bytes = 7680u - 256u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_PITCH, "rt pitch < width*bpp rejected");
    rt = ext_rt_base();
    rt.format = NVMTL_GFX11_FMT_RGBA16_FLOAT;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_PITCH, "rt RGBA16F pitch too small rejected");
    rt.pitch_bytes = 1920u * 8u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "rt RGBA16F 15360B pitch accepted");
    rt = ext_rt_base();
    rt.format = NVMTL_GFX11_FMT_R8_UNORM;
    rt.width = 256u;
    rt.pitch_bytes = 256u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "rt R8 256B pitch accepted");
    rt.pitch_bytes = 16640u; /* /1 = 16640 > 16384 */
    rt.width = 1u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_RT_PITCH, "rt pitch_px > 16384 rejected");
    rt = ext_rt_base();
    rt.format = NVMTL_GFX11_FMT_R16_FLOAT;
    rt.pitch_bytes = 1920u * 2u; /* 3840, multiple of 256 and 2 */
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "rt R16F 3840B pitch accepted");
    rt = ext_rt_base();
    rt.format = NVMTL_GFX11_FMT_RG32_FLOAT;
    rt.pitch_bytes = 1920u * 8u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "rt RG32F 15360B pitch accepted");

    rt = ext_rt_base();
    rt.write_mask = 0x10u;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_ERR_ARG, "rt write_mask > 0xF rejected");
    rt.write_mask = 0xFu;
    CHECK(nvmtl_gfx11_ext_rt_validate(&rt) == NVMTL_GFX11_EXT_OK, "rt write_mask 0xF accepted");

    /* CB0 emission: 44 dwords, exact register values. */
    uint32_t buf[128];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ext_cb0_info ci;
    nvmtl_gfx11_ext_rt_desc frt = ext_rt_base();
    frt.format = NVMTL_GFX11_FMT_RGBA16_FLOAT;
    frt.pitch_bytes = 1920u * 8u;
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    memset(&ci, 0xAA, sizeof(ci));
    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_emit_cb0(&ib, &frt, NVMTL_GFX11_BLEND_OPAQUE,
                                                         NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &ci);
    CHECK(st == NVMTL_GFX11_EXT_OK && ib.ndw == 44u, "emit CB0 RGBA16F 44 dw");
    CHECK(ci.cb_color0_info == 0x0006070Cu, "CB0 RGBA16F info exact");
    CHECK(ci.cb_color0_attrib == 0u && ci.sample_log2 == 0u, "CB0 RGBA16F 1x attrib");
    CHECK(ci.pitch_pixels == 1920u, "CB0 RGBA16F pitch_pixels 1920");
    CHECK(ci.cb_color0_attrib2 == (NVMTL_S_028EC0_MIP0_HEIGHT(1079u) | NVMTL_S_028EC0_MIP0_WIDTH(1919u)),
          "CB0 RGBA16F attrib2 height/width");
    CHECK(ci.cb_color0_base == (uint32_t)((T_RT_VA >> 8) & 0xFFFFFFFFull) &&
          ci.cb_color0_base_ext == (uint32_t)((T_RT_VA >> 40) & 0xFFull), "CB0 base lo/ext 256B units");
    CHECK(ci.cb_color0_attrib3 == 0x01000001u, "CB0 ATTRIB3 SW_LINEAR 2D");
    CHECK(ci.cb_target_mask == 0xFu && ci.cb_shader_mask == 0xFu, "CB0 masks default");
    CHECK(ci.cb_color_control == (NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                                  NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY)), "CB0 color control");
    CHECK(ci.cb_blend0_control == 0u, "CB0 opaque blend disabled");
    CHECK(ci.sx_ps_downconvert == 0u && ci.sx_blend_opt_epsilon == 0u, "CB0 RGBA16F SX no downconvert");
    CHECK(ci.sx_mrt0_blend_opt == (NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED) |
                                   NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED)),
          "CB0 opaque SX MRT0 blend opt");

    /* Emitted packet stream checks. */
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 5u), "CB0 first packet seq4 header");
    CHECK(buf[1] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028C6C_CB_COLOR0_VIEW), "CB0 seq4 starts at COLOR0_VIEW");
    CHECK(buf[2] == ci.cb_color0_view && buf[3] == ci.cb_color0_info && buf[4] == ci.cb_color0_attrib &&
          buf[5] == 0u, "CB0 seq4 values view/info/attrib/fdcc");
    CHECK(buf[41] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
          buf[42] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028760_SX_MRT0_BLEND_OPT) &&
          buf[43] == ci.sx_mrt0_blend_opt, "CB0 last packet SX_MRT0_BLEND_OPT");
    uint32_t val = 0u;
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C60_CB_COLOR0_BASE, &val) && val == ci.cb_color0_base,
          "decoded CB_COLOR0_BASE matches");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028E40_CB_COLOR0_BASE_EXT, &val) && val == ci.cb_color0_base_ext,
          "decoded CB_COLOR0_BASE_EXT matches");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C94_CB_COLOR0_DCC_BASE, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028EA0_CB_COLOR0_DCC_BASE_EXT, &val) && val == 0u,
          "decoded DCC bases zero");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C70_CB_COLOR0_INFO, &val) && val == 0x0006070Cu,
          "decoded CB_COLOR0_INFO matches");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028EC0_CB_COLOR0_ATTRIB2, &val) && val == ci.cb_color0_attrib2,
          "decoded CB_COLOR0_ATTRIB2 matches");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3, &val) && val == 0x01000001u,
          "decoded CB_COLOR0_ATTRIB3 matches");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028754_SX_PS_DOWNCONVERT, &val) && val == 0u,
          "decoded SX_PS_DOWNCONVERT 0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, &val) && val == 0u,
          "decoded SX_BLEND_OPT_EPSILON 0");

    /* BGRA8 UNORM 4x + FP16 downconvert. */
    nvmtl_gfx11_ext_rt_desc brt = ext_rt_base();
    brt.sample_count = 4u;
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    st = nvmtl_gfx11_ext_emit_cb0(&ib, &brt, NVMTL_GFX11_BLEND_PREMUL_SRCOVER,
                                  NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &ci);
    CHECK(st == NVMTL_GFX11_EXT_OK && ib.ndw == 44u, "emit CB0 BGRA8 4x OK");
    CHECK(ci.cb_color0_info == 0x0002880Au && ci.cb_color0_attrib == 2u && ci.sample_log2 == 2u,
          "CB0 BGRA8 4x info/attrib");
    CHECK(ci.sx_ps_downconvert == 5u && ci.sx_blend_opt_epsilon == 6u, "CB0 BGRA8 FP16 SX downconvert");
    CHECK(ci.cb_blend0_control ==
          (NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
           NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
           NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
           NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
           NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
           NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
           NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) | NVMTL_S_028780_ENABLE(1u)),
          "CB0 premul SrcOver blend word exact");
    CHECK(ci.sx_mrt0_blend_opt ==
          (NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
           NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
           NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
           NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
           NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
           NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD)),
          "CB0 premul SX MRT0 blend opt exact");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C74_CB_COLOR0_ATTRIB, &val) && val == 2u,
          "decoded CB0 ATTRIB 4x");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028780_CB_BLEND0_CONTROL, &val) && val == ci.cb_blend0_control,
          "decoded CB_BLEND0_CONTROL matches");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028754_SX_PS_DOWNCONVERT, &val) && val == 5u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, &val) && val == 6u,
          "decoded SX downconvert/epsilon values");

    /* SRC_ALPHA_OVER blend + RGB10A2. */
    nvmtl_gfx11_ext_rt_desc r10 = ext_rt_base();
    r10.format = NVMTL_GFX11_FMT_RGB10A2_UNORM;
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    st = nvmtl_gfx11_ext_emit_cb0(&ib, &r10, NVMTL_GFX11_BLEND_SRC_ALPHA_OVER,
                                  NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &ci);
    CHECK(st == NVMTL_GFX11_EXT_OK && ci.cb_color0_info == 0x00028009u, "CB0 RGB10A2 info");
    CHECK(ci.sx_ps_downconvert == 4u && ci.sx_blend_opt_epsilon == 2u, "CB0 RGB10A2 SX 2_10_10_10");
    CHECK((ci.cb_blend0_control & NVMTL_S_028780_COLOR_SRCBLEND(0x1Fu)) == NVMTL_V_028780_BLEND_SRC_ALPHA &&
          (ci.cb_blend0_control & NVMTL_S_028780_ENABLE(1u)) != 0u, "CB0 SRC_ALPHA_OVER color src blend");

    /* BGR10A2 + BGRA8 sRGB. */
    nvmtl_gfx11_ext_rt_desc b10 = ext_rt_base();
    b10.format = NVMTL_GFX11_FMT_BGR10A2_UNORM;
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    CHECK(nvmtl_gfx11_ext_emit_cb0(&ib, &b10, NVMTL_GFX11_BLEND_OPAQUE,
                                   NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &ci) == NVMTL_GFX11_EXT_OK &&
          ci.cb_color0_info == 0x00028809u && ci.sx_ps_downconvert == 4u && ci.sx_blend_opt_epsilon == 2u,
          "CB0 BGR10A2 info/SX");
    nvmtl_gfx11_ext_rt_desc srgb = ext_rt_base();
    srgb.format = NVMTL_GFX11_FMT_BGRA8_SRGB;
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    CHECK(nvmtl_gfx11_ext_emit_cb0(&ib, &srgb, NVMTL_GFX11_BLEND_OPAQUE,
                                   NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &ci) == NVMTL_GFX11_EXT_OK &&
          ci.cb_color0_info == 0x00028E0Au && ci.sx_ps_downconvert == 5u && ci.sx_blend_opt_epsilon == 0u,
          "CB0 BGRA8 sRGB info/SX");

    /* Single-channel R8 with SPI_SHADER_32_R + custom write mask. */
    nvmtl_gfx11_ext_rt_desc r8 = ext_rt_base();
    r8.format = NVMTL_GFX11_FMT_R8_UNORM;
    r8.width = 256u;
    r8.pitch_bytes = 256u;
    r8.write_mask = 0x5u;
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    CHECK(nvmtl_gfx11_ext_emit_cb0(&ib, &r8, NVMTL_GFX11_BLEND_OPAQUE, 1u, &ci) == NVMTL_GFX11_EXT_OK &&
          ci.cb_color0_info == 0x00028001u && ci.cb_color0_attrib == 4u &&
          ci.cb_target_mask == 5u && ci.cb_shader_mask == 1u,
          "CB0 R8 force alpha 1 + 32_R shader mask + custom target mask");

    /* Error paths & atomic rollback. */
    uint32_t pbuf[64];
    nvmtl_gfx11_ib pib;
    nvmtl_gfx11_ib_init(&pib, pbuf, 64u);
    pbuf[0] = 0x11111111u;
    pbuf[1] = 0x22222222u;
    pib.ndw = 2u;
    CHECK(nvmtl_gfx11_ext_emit_cb0(&pib, &brt, (nvmtl_gfx11_blend_mode)99,
                                   NVMTL_V_028714_SPI_SHADER_FP16_ABGR, NULL) == NVMTL_GFX11_EXT_ERR_BLEND,
          "CB0 invalid blend rejected");
    CHECK(pib.ndw == 2u && pbuf[0] == 0x11111111u && pbuf[1] == 0x22222222u, "invalid blend leaves IB untouched");
    CHECK(nvmtl_gfx11_ext_emit_cb0(&pib, &r10, NVMTL_GFX11_BLEND_OPAQUE, 0u, NULL) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "CB0 spi 0 rejected");
    CHECK(nvmtl_gfx11_ext_emit_cb0(&pib, &r10, NVMTL_GFX11_BLEND_OPAQUE, 10u, NULL) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "CB0 spi 10 rejected");
    CHECK(nvmtl_gfx11_ext_emit_cb0(&pib, &r10, NVMTL_GFX11_BLEND_OPAQUE, 0x14u, NULL) == NVMTL_GFX11_EXT_ERR_FORMAT,
          "CB0 spi upper bits rejected");
    CHECK(nvmtl_gfx11_ext_emit_cb0(&pib, NULL, NVMTL_GFX11_BLEND_OPAQUE, 4u, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "CB0 NULL rt rejected");
    CHECK(nvmtl_gfx11_ext_emit_cb0(NULL, &r10, NVMTL_GFX11_BLEND_OPAQUE, 4u, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "CB0 NULL ib rejected");
    brt.gpu_va = 0ull;
    CHECK(nvmtl_gfx11_ext_emit_cb0(&pib, &brt, NVMTL_GFX11_BLEND_OPAQUE, 4u, NULL) == NVMTL_GFX11_EXT_ERR_RT_VA,
          "CB0 invalid rt propagates");
    CHECK(pib.ndw == 2u, "failed CB0 calls leave IB untouched");

    uint32_t cbuf[64];
    nvmtl_gfx11_ib cib;
    nvmtl_gfx11_ib_init(&cib, cbuf, 43u);
    CHECK(nvmtl_gfx11_ext_emit_cb0(&cib, &r10, NVMTL_GFX11_BLEND_OPAQUE, 4u, NULL) == NVMTL_GFX11_EXT_ERR_OVERFLOW,
          "CB0 overflow at cap 43");
    CHECK(cib.ndw == 0u, "CB0 overflow no writes");
    nvmtl_gfx11_ib_init(&cib, cbuf, 45u);
    cbuf[0] = 0xAAAA5555u;
    cib.ndw = 2u;
    CHECK(nvmtl_gfx11_ext_emit_cb0(&cib, &r10, NVMTL_GFX11_BLEND_OPAQUE, 4u, NULL) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          cib.ndw == 2u && cbuf[0] == 0xAAAA5555u, "CB0 overflow preserves prefix");
    nvmtl_gfx11_ib_init(&cib, cbuf, 44u);
    CHECK(nvmtl_gfx11_ext_emit_cb0(&cib, &r10, NVMTL_GFX11_BLEND_OPAQUE, 4u, NULL) == NVMTL_GFX11_EXT_OK &&
          cib.ndw == 44u, "CB0 fits exact cap 44");
}

/* ================================================================================================================ */
/* Section 3: 4x MSAA state, 1x cold restore, D32F parity & Resolve                                                 */
/* ================================================================================================================ */

static nvmtl_gfx11_ext_depth_desc d32f_depth_desc(uint32_t sample_count)
{
    nvmtl_gfx11_ext_depth_desc dd;
    memset(&dd, 0, sizeof(dd));
    dd.format = NVMTL_GFX11_DEPTH_FMT_D32_FLOAT;
    dd.width = 1920u;
    dd.height = 1080u;
    dd.sample_count = sample_count;
    dd.sw_mode = NVMTL_EXT_SW_MODE_64KB_Z_X;
    dd.z_gpu_va = T_DEPTH_VA;
    dd.clear_depth_bits = 0x3F800000u;
    dd.z_read_only = 0u;
    return dd;
}

static void test_msaa_state_and_emit(void)
{
    nvmtl_gfx11_ext_msaa_state st1, st4;
    nvmtl_gfx11_ext_depth_desc d4 = d32f_depth_desc(4u);

    CHECK(nvmtl_gfx11_ext_encode_msaa_state(128u, 64u, 1u, NULL, 0u, &st1) == NVMTL_GFX11_EXT_OK,
          "encode 1x MSAA state OK");
    CHECK(st1.sample_count == 1u && st1.sample_log2 == 0u &&
          st1.pa_sc_aa_config == 0x00000000u && st1.pa_sc_mode_cntl_0 == 0x00000022u,
          "1x baseline AA_CONFIG/MODE_CNTL_0");
    CHECK(st1.pa_sc_centroid_priority_0 == 0u && st1.pa_sc_centroid_priority_1 == 0u &&
          st1.pa_sc_sample_locs_x0y0 == 0u && st1.pa_sc_sample_locs_x1y0 == 0u &&
          st1.pa_sc_sample_locs_x0y1 == 0u && st1.pa_sc_sample_locs_x1y1 == 0u,
          "1x baseline sample locs/centroid zero");
    CHECK(st1.pa_sc_aa_mask_x0y0_x1y0 == 0xFFFFFFFFu && st1.pa_sc_aa_mask_x0y1_x1y1 == 0xFFFFFFFFu,
          "1x AA masks all");
    CHECK(st1.db_eqaa == 0x00130000u && st1.db_alpha_to_mask == 0u, "1x DB_EQAA/ALPHA_TO_MASK");
    CHECK(st1.cb_color0_attrib == 0u && st1.cb_color0_attrib3 == 0x01000001u, "1x CB attrib/attrib3");
    CHECK(st1.db_z_info == 0u && st1.db_stencil_info == 0u && st1.depth_active == 0, "1x null DS reset");
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&st1) == NVMTL_GFX11_EXT_OK, "1x state valid");

    CHECK(nvmtl_gfx11_ext_encode_msaa_state(128u, 64u, 4u, NULL, 0u, &st4) == NVMTL_GFX11_EXT_OK,
          "encode 4x MSAA state OK");
    CHECK(st4.sample_count == 4u && st4.sample_log2 == 2u, "4x sample count/log2");
    CHECK(st4.pa_sc_aa_config == 0x2020C002u && st4.pa_sc_mode_cntl_0 == 0x00000023u, "4x AA_CONFIG/MODE_CNTL_0");
    CHECK(st4.pa_sc_centroid_priority_0 == 0x32103210u && st4.pa_sc_centroid_priority_1 == 0x32103210u,
          "4x centroid priority 0x32103210");
    CHECK(st4.pa_sc_sample_locs_x0y0 == 0x622AE6AEu && st4.pa_sc_sample_locs_x1y0 == 0x622AE6AEu &&
          st4.pa_sc_sample_locs_x0y1 == 0x622AE6AEu && st4.pa_sc_sample_locs_x1y1 == 0x622AE6AEu,
          "4x standard D3D/Metal sample pattern 0x622AE6AE");
    CHECK(st4.db_eqaa == 0x00132202u && st4.db_alpha_to_mask == 0x00018700u, "4x DB_EQAA/ALPHA_TO_MASK");
    CHECK(st4.cb_color0_attrib == 2u && st4.cb_color0_attrib3 == 0x01000001u, "4x CB attrib NUM_FRAGMENTS=2");
    CHECK(st4.db_z_info == 0x00000008u && st4.db_stencil_info == 0u && st4.depth_active == 0, "4x null DS NUM_SAMPLES=2");
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&st4) == NVMTL_GFX11_EXT_OK, "4x state valid");

    nvmtl_gfx11_ext_msaa_state st4a;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(128u, 64u, 4u, NULL, 1u, &st4a) == NVMTL_GFX11_EXT_OK &&
          st4a.cb_color0_attrib == 6u && st4a.force_dst_alpha_1 == 1u, "4x force dst alpha 1 (2|4)");

    /* D32F SW_MODE=24 depth parity. */
    nvmtl_gfx11_ext_msaa_state sd4, sd1;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &d4, 0u, &sd4) == NVMTL_GFX11_EXT_OK,
          "encode 4x D32F MSAA OK");
    CHECK(sd4.depth_active == 1 && sd4.depth_format == NVMTL_GFX11_DEPTH_FMT_D32_FLOAT &&
          sd4.depth_sw_mode == 24u && sd4.depth_z_va == T_DEPTH_VA &&
          sd4.depth_clear_bits == 0x3F800000u && sd4.depth_read_only == 0u, "4x D32F depth descriptor fields");
    CHECK(sd4.db_z_info == 0x0010018Bu, "4x D32F DB_Z_INFO exact (SW_MODE 24 + NUM_SAMPLES 2 + ITERATE_256)");
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&sd4) == NVMTL_GFX11_EXT_OK, "4x D32F state valid");

    nvmtl_gfx11_ext_depth_desc d1 = d32f_depth_desc(1u);
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 1u, &d1, 0u, &sd1) == NVMTL_GFX11_EXT_OK &&
          sd1.db_z_info == 0x00100183u, "1x D32F DB_Z_INFO exact (SW_MODE 24 + ITERATE_256)");

    /* Sample-count parity mismatch is fail-closed. Use a scratch output so st1/st4/sd1/sd4 stay intact. */
    nvmtl_gfx11_ext_msaa_state tmpst;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &d1, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_MSAA,
          "color 4x + depth 1x parity mismatch rejected");
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 1u, &d4, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_MSAA,
          "color 1x + depth 4x parity mismatch rejected");

    /* Other depth validation failures. */
    nvmtl_gfx11_ext_depth_desc dx = d4;
    dx.format = (nvmtl_gfx11_ext_depth_format)99;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "unsupported depth format rejected");
    dx = d4; dx.width = 1919u;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "depth width mismatch rejected");
    dx = d4; dx.height = 1079u;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "depth height mismatch rejected");
    dx = d4; dx.sw_mode = 25u;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "depth sw_mode != 24 rejected");
    dx = d4; dx.z_gpu_va = 0ull;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "depth zero VA rejected");
    dx = d4; dx.z_gpu_va = T_DEPTH_VA + 256ull;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "depth VA not 64KiB aligned rejected");
    dx = d4; dx.z_gpu_va = 0x0001000000000000ull;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "depth non-canonical VA rejected");
    dx = d4; dx.z_read_only = 2u;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dx, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_DEPTH,
          "depth z_read_only 2 rejected");

    CHECK(nvmtl_gfx11_ext_encode_msaa_state(128u, 64u, 2u, NULL, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_MSAA,
          "encode sample_count 2 rejected");
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(0u, 64u, 1u, NULL, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_RT_DIM,
          "encode width 0 rejected");
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(16385u, 64u, 1u, NULL, 0u, &tmpst) == NVMTL_GFX11_EXT_ERR_RT_DIM,
          "encode width > 16384 rejected");
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(128u, 64u, 1u, NULL, 2u, &tmpst) == NVMTL_GFX11_EXT_ERR_ARG,
          "encode force_dst_alpha_1 2 rejected");
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(128u, 64u, 1u, NULL, 0u, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "encode NULL out rejected");

    /* encode_msaa_state_for_rt derives format force_dst_alpha_1. */
    nvmtl_gfx11_ext_rt_desc rt4 = ext_rt_base();
    rt4.format = NVMTL_GFX11_FMT_RGBA16_FLOAT;
    rt4.pitch_bytes = 1920u * 8u;
    rt4.sample_count = 4u;
    nvmtl_gfx11_ext_msaa_state rst;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state_for_rt(&rt4, NULL, &rst) == NVMTL_GFX11_EXT_OK &&
          rst.sample_count == 4u && rst.cb_color0_attrib == 2u && rst.force_dst_alpha_1 == 0u,
          "encode_for_rt RGBA16F 4x");
    rt4.format = NVMTL_GFX11_FMT_R8_UNORM;
    rt4.width = 256u;
    rt4.pitch_bytes = 256u;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state_for_rt(&rt4, NULL, &rst) == NVMTL_GFX11_EXT_OK &&
          rst.cb_color0_attrib == 6u && rst.force_dst_alpha_1 == 1u, "encode_for_rt R8 propagates force alpha 1");
    CHECK(nvmtl_gfx11_ext_encode_msaa_state_for_rt(NULL, NULL, &rst) == NVMTL_GFX11_EXT_ERR_ARG,
          "encode_for_rt NULL rt rejected");
    rt4.gpu_va = 0ull;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state_for_rt(&rt4, NULL, &rst) == NVMTL_GFX11_EXT_ERR_RT_VA,
          "encode_for_rt invalid rt propagates");

    /* validate_msaa_state tamper matrix. */
    nvmtl_gfx11_ext_msaa_state tst = st4;
    tst.sample_count = 2u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper sample_count");
    tst = st4; tst.sample_log2 = 1u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper sample_log2");
    tst = st4; tst.pa_sc_aa_config = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper AA_CONFIG");
    tst = st4; tst.pa_sc_mode_cntl_0 = 0x22u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper MODE_CNTL_0");
    tst = st4; tst.pa_sc_centroid_priority_0 = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper centroid priority");
    tst = st4; tst.pa_sc_sample_locs_x0y0 = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper sample locs");
    tst = st4; tst.db_eqaa = 0x00130000u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper DB_EQAA");
    tst = st4; tst.db_alpha_to_mask = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper ALPHA_TO_MASK");
    tst = st4; tst.cb_color0_attrib = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper CB ATTRIB");
    tst = st4; tst.cb_color0_attrib3 = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper CB ATTRIB3");
    tst = st4; tst.db_z_info = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper null DS DB_Z_INFO");
    tst = st4; tst.db_stencil_info = 1u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper DB_STENCIL_INFO");
    tst = st4; tst.depth_active = 2;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper depth_active");
    tst = sd4; tst.depth_sample_count = 1u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_MSAA, "state tamper depth parity");
    tst = sd4; tst.depth_sw_mode = 25u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_DEPTH, "state tamper depth SW_MODE");
    tst = sd4; tst.depth_z_va = 0ull;
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(&tst) == NVMTL_GFX11_EXT_ERR_DEPTH, "state tamper depth VA");
    CHECK(nvmtl_gfx11_ext_validate_msaa_state(NULL) == NVMTL_GFX11_EXT_ERR_ARG, "validate_state NULL rejected");

    /* Emit 4x state (42 dw) and decode every register. */
    uint32_t buf[256];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&ib, &st4) == NVMTL_GFX11_EXT_OK && ib.ndw == 42u, "emit 4x MSAA 42 dw");
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
          buf[1] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028A48_PA_SC_MODE_CNTL_0) && buf[2] == 0x23u,
          "4x emit starts with PA_SC_MODE_CNTL_0=0x23");
    uint32_t val = 0u;
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, &val) && val == 0x23u, "decoded MODE_CNTL_0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BE0_PA_SC_AA_CONFIG, &val) && val == 0x2020C002u, "decoded AA_CONFIG");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028804_DB_EQAA, &val) && val == 0x00132202u, "decoded DB_EQAA");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028B70_DB_ALPHA_TO_MASK, &val) && val == 0x00018700u, "decoded ALPHA_TO_MASK");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0, &val) && val == 0xFFFFFFFFu,
          "decoded AA_MASK_X0Y0_X1Y0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C3C_PA_SC_AA_MASK_X0Y1_X1Y1, &val) && val == 0xFFFFFFFFu,
          "decoded AA_MASK_X0Y1_X1Y1");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, &val) && val == 0x622AE6AEu,
          "decoded sample locs X0Y0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, &val) && val == 0x622AE6AEu,
          "decoded sample locs X1Y0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, &val) && val == 0x622AE6AEu,
          "decoded sample locs X0Y1");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, &val) && val == 0x622AE6AEu,
          "decoded sample locs X1Y1");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, &val) && val == 0x32103210u,
          "decoded centroid priority 0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BD8_PA_SC_CENTROID_PRIORITY_1, &val) && val == 0x32103210u,
          "decoded centroid priority 1");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C74_CB_COLOR0_ATTRIB, &val) && val == 2u, "decoded CB0 ATTRIB");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3, &val) && val == 0x01000001u,
          "decoded CB0 ATTRIB3");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028040_DB_Z_INFO, &val) && val == 8u, "decoded null DS DB_Z_INFO");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028044_DB_STENCIL_INFO, &val) && val == 0u, "decoded DB_STENCIL_INFO");

    nvmtl_gfx11_ext_draw_validate_info vi;
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(buf, ib.ndw, &st4, &vi) == NVMTL_GFX11_EXT_OK, "validate 4x MSAA IB OK");
    CHECK(vi.sample_count == 4u && vi.saw_msaa_4x == 1 && vi.saw_msaa_1x_state == 0,
          "validated 4x info flags");
    CHECK(vi.last_cb_color0_attrib == 2u && vi.last_cb_color0_attrib3 == 0x01000001u, "validated 4x attrib fields");
    CHECK(vi.last_pa_sc_aa_config == 0x2020C002u && vi.last_pa_sc_mode_cntl_0 == 0x23u &&
          vi.last_db_eqaa == 0x00132202u && vi.last_db_alpha_to_mask == 0x00018700u, "validated 4x AA fields");
    CHECK(vi.last_db_z_info == 8u && vi.last_db_stencil_info == 0u, "validated 4x null DS fields");
    CHECK(vi.last_sample_locs_x0y0 == 0x622AE6AEu && vi.last_sample_locs_x1y1 == 0x622AE6AEu &&
          vi.last_centroid_priority_0 == 0x32103210u && vi.last_centroid_priority_1 == 0x32103210u,
          "validated 4x sample locs/centroid");
    CHECK(vi.draw_count == 0u && vi.error_reason == NULL, "validated 4x no draw / clean info");

    /* Emit 4x D32F depth-active MSAA (79 dw) and decode depth state. */
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&ib, &sd4) == NVMTL_GFX11_EXT_OK && ib.ndw == 79u,
          "emit 4x D32F MSAA 79 dw");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028040_DB_Z_INFO, &val) && val == 0x0010018Bu, "decoded D32F 4x Z_INFO");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_02801C_DB_DEPTH_SIZE_XY, &val) &&
          val == (NVMTL_EXT_S_02801C_X_MAX(1919u) | NVMTL_EXT_S_02801C_Y_MAX(1079u)), "decoded DB_DEPTH_SIZE_XY");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_02802C_DB_DEPTH_CLEAR, &val) && val == 0x3F800000u,
          "decoded DB_DEPTH_CLEAR");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028008_DB_DEPTH_VIEW, &val) && val == 0u,
          "decoded DB_DEPTH_VIEW rw");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028048_DB_Z_READ_BASE, &val) &&
          val == (uint32_t)((T_DEPTH_VA >> 8) & 0xFFFFFFFFull), "decoded DB_Z_READ_BASE");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028050_DB_Z_WRITE_BASE, &val) &&
          val == (uint32_t)((T_DEPTH_VA >> 8) & 0xFFFFFFFFull), "decoded DB_Z_WRITE_BASE");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028068_DB_Z_READ_BASE_HI, &val) &&
          val == (uint32_t)((T_DEPTH_VA >> 40) & 0xFFull), "decoded DB_Z_READ_BASE_HI");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028070_DB_Z_WRITE_BASE_HI, &val) &&
          val == (uint32_t)((T_DEPTH_VA >> 40) & 0xFFull), "decoded DB_Z_WRITE_BASE_HI");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028014_DB_HTILE_DATA_BASE, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028ABC_DB_HTILE_SURFACE, &val) && val == 0u,
          "decoded DB HTILE disabled");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028000_DB_RENDER_CONTROL, &val) && val == 0x60u,
          "decoded DB_RENDER_CONTROL depth enable");
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(buf, ib.ndw, &sd4, &vi) == NVMTL_GFX11_EXT_OK,
          "validate 4x D32F MSAA IB OK");
    CHECK(vi.sample_count == 4u && vi.last_db_z_info == 0x0010018Bu, "validated 4x D32F info");

    /* read_only=1 sets DB_DEPTH_VIEW Z_READ_ONLY bit 24. */
    nvmtl_gfx11_ext_depth_desc dr1 = d32f_depth_desc(4u);
    dr1.z_read_only = 1u;
    nvmtl_gfx11_ext_msaa_state sdr;
    CHECK(nvmtl_gfx11_ext_encode_msaa_state(1920u, 1080u, 4u, &dr1, 0u, &sdr) == NVMTL_GFX11_EXT_OK,
          "encode read-only depth OK");
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&ib, &sdr) == NVMTL_GFX11_EXT_OK &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_EXT_R_028008_DB_DEPTH_VIEW, &val) && val == (1u << 24),
          "read-only depth sets Z_READ_ONLY");

    /* Emit 1x cold restore (42 dw) and verify clean baseline. */
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_restore_1x(&ib) == NVMTL_GFX11_EXT_OK && ib.ndw == 42u, "emit 1x restore 42 dw");
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
          buf[1] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028A48_PA_SC_MODE_CNTL_0) && buf[2] == 0x22u,
          "1x restore MODE_CNTL_0=0x22");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BE0_PA_SC_AA_CONFIG, &val) && val == 0u, "1x restore AA_CONFIG=0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028804_DB_EQAA, &val) && val == 0x00130000u, "1x restore DB_EQAA");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028B70_DB_ALPHA_TO_MASK, &val) && val == 0u,
          "1x restore ALPHA_TO_MASK=0");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, &val) && val == 0u,
          "1x restore clears all 4 sample loc blocks (no stale 4x)");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028BD8_PA_SC_CENTROID_PRIORITY_1, &val) && val == 0u,
          "1x restore clears centroid priority");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028C74_CB_COLOR0_ATTRIB, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3, &val) && val == 0x01000001u,
          "1x restore CB attrib 1x + linear 2D");
    CHECK(ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028040_DB_Z_INFO, &val) && val == 0u &&
          ib_ctx_reg_value(buf, ib.ndw, NVMTL_R_028044_DB_STENCIL_INFO, &val) && val == 0u,
          "1x restore DB_Z_INFO=0 (no stale NUM_SAMPLES) and stencil 0");
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(buf, ib.ndw, &st1, &vi) == NVMTL_GFX11_EXT_OK &&
          vi.sample_count == 1u && vi.saw_msaa_1x_state == 1 && vi.saw_msaa_4x == 0,
          "validate 1x restore IB OK + saw_msaa_1x_state");

    /* 4x -> 1x concatenated state validates and ends in clean 1x baseline. */
    uint32_t comb[128];
    nvmtl_gfx11_ib cib;
    nvmtl_gfx11_ib_init(&cib, comb, 128u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&cib, &st4) == NVMTL_GFX11_EXT_OK &&
          nvmtl_gfx11_ext_emit_msaa_restore_1x(&cib) == NVMTL_GFX11_EXT_OK && cib.ndw == 84u,
          "4x + 1x restore concatenated 84 dw");
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(comb, cib.ndw, NULL, &vi) == NVMTL_GFX11_EXT_OK,
          "validate concatenated 4x -> 1x OK");
    CHECK(vi.saw_msaa_4x == 1 && vi.saw_msaa_1x_state == 1 && vi.sample_count == 1u, "combined flags reflect final 1x");
    CHECK(vi.last_sample_locs_x0y0 == 0u && vi.last_cb_color0_attrib == 0u, "combined final state 1x");

    /* Tamper the 1x restore in the second half so stale 4x sample locs remain -> rejected. */
    size_t slpos = SIZE_MAX;
    {
        size_t pos = 42u;
        while (pos < cib.ndw) {
            uint32_t op = 0u, payload = 0u;
            size_t next = ib_next_packet(comb, cib.ndw, pos, &op, &payload);
            if (next > cib.ndw) break;
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload >= 2u) {
                uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((comb[pos + 1u] & 0xFFFFu) << 2);
                for (uint32_t i = 0u; i + 1u < payload; i++) {
                    if (base + i * 4u == NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0)
                        slpos = pos + 2u + i;
                }
            }
            pos = next;
        }
    }
    CHECK(slpos != SIZE_MAX && slpos >= 42u, "found 1x restore sample-loc register write");
    if (slpos != SIZE_MAX && slpos >= 42u) {
        uint32_t tcomb[128];
        memcpy(tcomb, comb, cib.ndw * sizeof(uint32_t));
        tcomb[slpos] = 0x622AE6AEu; /* stale 4x sample locs in 1x restore */
        CHECK(nvmtl_gfx11_ext_validate_msaa_ib(tcomb, cib.ndw, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "stale 4x sample locs in 1x restore rejected");
    }

    /* validate_msaa_ib tamper matrix on the single 4x IB. */
    uint32_t base4[42];
    memcpy(base4, buf /* currently 1x restore! rebuild below */, 0);
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&ib, &st4) == NVMTL_GFX11_EXT_OK && ib.ndw == 42u, "re-emit 4x base");
    memcpy(base4, buf, sizeof(base4));
    uint32_t t[64];

    memcpy(t, base4, sizeof(base4));
    t[2] = 0x22u; /* MODE_CNTL_0 MSAA bit off while 4x */
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(t, 42u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper 4x MODE_CNTL_0 rejected");

    memcpy(t, base4, sizeof(base4));
    size_t aapos = ib_find_ctx_reg_last_pos(t, 42u, NVMTL_R_028BE0_PA_SC_AA_CONFIG);
    CHECK(aapos != SIZE_MAX, "located AA_CONFIG in 4x IB");
    if (aapos != SIZE_MAX) {
        t[aapos] = 1u;
        CHECK(nvmtl_gfx11_ext_validate_msaa_ib(t, 42u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper 4x AA_CONFIG rejected");
    }

    memcpy(t, base4, sizeof(base4));
    size_t locpos = ib_find_ctx_reg_last_pos(t, 42u, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0);
    CHECK(locpos != SIZE_MAX, "located sample locs in 4x IB");
    if (locpos != SIZE_MAX) {
        t[locpos] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_msaa_ib(t, 42u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper 4x sample locs zero rejected");
    }

    memcpy(t, base4, sizeof(base4));
    size_t attpos = ib_find_ctx_reg_last_pos(t, 42u, NVMTL_R_028C74_CB_COLOR0_ATTRIB);
    CHECK(attpos != SIZE_MAX, "located CB attrib in 4x IB");
    if (attpos != SIZE_MAX) {
        t[attpos] = 1u; /* NUM_FRAGMENTS = 1 unsupported */
        CHECK(nvmtl_gfx11_ext_validate_msaa_ib(t, 42u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper CB attrib NUM_FRAGMENTS=1 rejected");
    }

    memcpy(t, base4, sizeof(base4));
    size_t zpos = ib_find_ctx_reg_last_pos(t, 42u, NVMTL_R_028040_DB_Z_INFO);
    CHECK(zpos != SIZE_MAX, "located DB_Z_INFO in 4x IB");
    if (zpos != SIZE_MAX) {
        t[zpos] = 0u; /* null DS NUM_SAMPLES cleared while 4x */
        CHECK(nvmtl_gfx11_ext_validate_msaa_ib(t, 42u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper 4x null DS DB_Z_INFO rejected");
    }

    memcpy(t, base4, sizeof(base4));
    size_t stpos = ib_find_ctx_reg_last_pos(t, 42u, NVMTL_R_028044_DB_STENCIL_INFO);
    CHECK(stpos != SIZE_MAX, "located DB_STENCIL_INFO in 4x IB");
    if (stpos != SIZE_MAX) {
        t[stpos] = 1u;
        CHECK(nvmtl_gfx11_ext_validate_msaa_ib(t, 42u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper DB_STENCIL_INFO rejected");
    }

    /* Length mismatch / expected-state mismatch. */
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(base4, 41u, &st4, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "truncated 4x IB with expect_state rejected");
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(base4, 42u, &st1, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "4x IB vs expected 1x state rejected");
    nvmtl_gfx11_ext_msaa_state badst = st4;
    badst.pa_sc_aa_config = 0u;
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(base4, 42u, &badst, &vi) == NVMTL_GFX11_EXT_ERR_MSAA,
          "validate_msaa_ib invalid expect_state rejected");
    CHECK(nvmtl_gfx11_ext_validate_msaa_ib(NULL, 0u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate_msaa_ib empty IB rejected");

    /* Emit overflow / rollback. */
    uint32_t sbuf[96];
    nvmtl_gfx11_ib sib;
    nvmtl_gfx11_ib_init(&sib, sbuf, 41u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&sib, &st4) == NVMTL_GFX11_EXT_ERR_OVERFLOW && sib.ndw == 0u,
          "emit 4x overflow at cap 41");
    nvmtl_gfx11_ib_init(&sib, sbuf, 41u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_restore_1x(&sib) == NVMTL_GFX11_EXT_ERR_OVERFLOW && sib.ndw == 0u,
          "emit 1x restore overflow at cap 41");
    nvmtl_gfx11_ib_init(&sib, sbuf, 43u);
    sbuf[0] = 0x9999AAAAu;
    sib.ndw = 2u;
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&sib, &st4) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          sib.ndw == 2u && sbuf[0] == 0x9999AAAAu, "emit 4x overflow rollback preserves prefix");
    nvmtl_gfx11_ib_init(&sib, sbuf, 79u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(&sib, &sd4) == NVMTL_GFX11_EXT_OK && sib.ndw == 79u,
          "emit depth 4x fits exact cap 79");
    CHECK(nvmtl_gfx11_ext_emit_msaa_state(NULL, &st4) == NVMTL_GFX11_EXT_ERR_ARG &&
          nvmtl_gfx11_ext_emit_msaa_state(&sib, NULL) == NVMTL_GFX11_EXT_ERR_ARG &&
          nvmtl_gfx11_ext_emit_msaa_restore_1x(NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "MSAA emit NULL guards");
}

static nvmtl_gfx11_ext_resolve_desc resolve_base_desc(void)
{
    nvmtl_gfx11_ext_resolve_desc rd;
    memset(&rd, 0, sizeof(rd));
    rd.src.gpu_va = T_RT_VA;
    rd.src.width = 128u;
    rd.src.height = 64u;
    rd.src.pitch_bytes = 128u * 8u; /* 1024 for RGBA16F */
    rd.src.format = NVMTL_GFX11_FMT_RGBA16_FLOAT;
    rd.src.sample_count = 4u;
    rd.src.write_mask = 0u;
    rd.dst.gpu_va = T_RT2_VA;
    rd.dst.width = 128u;
    rd.dst.height = 64u;
    rd.dst.pitch_bytes = 128u * 8u;
    rd.dst.format = NVMTL_GFX11_FMT_RGBA16_FLOAT;
    rd.dst.sample_count = 1u;
    rd.dst.write_mask = 0u;
    rd.src_span_bytes = (uint64_t)rd.src.pitch_bytes * rd.src.height * 4ull; /* 262144 */
    rd.dst_span_bytes = (uint64_t)rd.dst.pitch_bytes * rd.dst.height;        /* 65536 */
    return rd;
}

static void test_resolve(void)
{
    nvmtl_gfx11_ext_resolve_desc rd = resolve_base_desc();
    CHECK(nvmtl_gfx11_ext_validate_resolve(&rd) == NVMTL_GFX11_EXT_OK, "resolve base desc valid");

    CHECK(nvmtl_gfx11_ext_validate_resolve(NULL) == NVMTL_GFX11_EXT_ERR_ARG, "resolve NULL rejected");

    nvmtl_gfx11_ext_resolve_desc x = rd;
    x.src.sample_count = 1u;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_MSAA, "resolve src must be 4x");
    x = rd;
    x.dst.sample_count = 4u;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_MSAA, "resolve dst must be 1x");

    x = rd;
    x.dst.format = NVMTL_GFX11_FMT_RGBA8_UNORM;
    x.dst.pitch_bytes = 128u * 4u;
    x.dst_span_bytes = 128u * 4u * 64u;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve format mismatch rejected");

    x = rd;
    x.dst.width = 64u;
    x.dst.pitch_bytes = 64u * 8u;
    x.dst_span_bytes = 64u * 8u * 64u;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve width mismatch rejected");

    x = rd;
    x.dst.height = 32u;
    x.dst_span_bytes = x.dst.pitch_bytes * 32u;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve height mismatch rejected");

    x = rd;
    x.src_span_bytes = 262143ull;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve src span too small rejected");
    x = rd;
    x.dst_span_bytes = 65535ull;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve dst span too small rejected");

    x = rd;
    x.dst.gpu_va = x.src.gpu_va;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve same VA rejected");

    x = rd;
    x.dst.gpu_va = x.src.gpu_va + 0x10000ull; /* partial overlap inside src range */
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve partial overlap rejected");

    /* Half-open non-overlapping boundaries are accepted. */
    x = rd;
    x.dst.gpu_va = x.src.gpu_va + x.src_span_bytes; /* starts exactly at src end */
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_OK, "resolve adjacent dst after src accepted");
    x = rd;
    x.dst.gpu_va = x.src.gpu_va - x.dst_span_bytes; /* ends exactly before src start */
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_OK, "resolve adjacent dst before src accepted");

    x = rd;
    x.src.gpu_va = 0x0001000000000000ull;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RT_VA, "resolve non-canonical src propagates");

    x = rd;
    x.src.gpu_va = 0xFFFF800000400000ull;
    x.src_span_bytes = 0x800000000000ull; /* wraps past UINT64_MAX */
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve span wrap rejected");

    x = rd;
    x.src.gpu_va = 0x00007FFFFFFF0000ull;
    x.src_span_bytes = 0x20000ull; /* crosses bit 47 canonical boundary */
    CHECK(nvmtl_gfx11_ext_validate_resolve(&x) == NVMTL_GFX11_EXT_ERR_RESOLVE, "resolve canonical boundary crossing rejected");

    /* Emit resolve (139 dw) and verify structural anchors. */
    uint32_t buf[256];
    nvmtl_gfx11_ib ib;
    uint32_t ndw = 999u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_emit_resolve(&ib, &rd, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK, "emit resolve OK");
    CHECK(ndw == NVMTL_EXT_RESOLVE_DW && ndw == 139u && ib.ndw == 139u, "resolve 139 dw");

    /* First 42 dw must equal the 1x cold-state restore byte-for-byte. */
    uint32_t restore[64];
    nvmtl_gfx11_ib rib;
    nvmtl_gfx11_ib_init(&rib, restore, 64u);
    CHECK(nvmtl_gfx11_ext_emit_msaa_restore_1x(&rib) == NVMTL_GFX11_EXT_OK && rib.ndw == 42u, "temp 1x restore");
    CHECK(memcmp(buf, restore, 42u * sizeof(uint32_t)) == 0, "resolve starts with exact 1x restore block");
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
          buf[1] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028A48_PA_SC_MODE_CNTL_0) && buf[2] == 0x22u,
          "resolve dw0-2 1x MODE_CNTL_0");

    /* Last 18 dw must equal nvmtl_gfx11_emit_cb_flush. */
    uint32_t flushref[32];
    nvmtl_gfx11_ib fib;
    nvmtl_gfx11_ib_init(&fib, flushref, 32u);
    CHECK(nvmtl_gfx11_emit_cb_flush(&fib) == NVMTL_GFX11_RENDER_OK && fib.ndw == 18u, "temp cb flush");
    CHECK(memcmp(buf + (139u - 18u), flushref, 18u * sizeof(uint32_t)) == 0, "resolve ends with CB/GL2 flush block");

    uint32_t val = 0u;
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028C60_CB_COLOR0_BASE, &val) &&
          val == (uint32_t)((T_RT2_VA >> 8) & 0xFFFFFFFFull), "resolve CB0 bound to dst VA base");
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028E40_CB_COLOR0_BASE_EXT, &val) &&
          val == (uint32_t)((T_RT2_VA >> 40) & 0xFFull), "resolve CB0 bound to dst VA base ext");
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028C70_CB_COLOR0_INFO, &val) && val == 0x0006070Cu,
          "resolve CB0 dst format RGBA16F");
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028C74_CB_COLOR0_ATTRIB, &val) && val == 0u,
          "resolve CB0 dst 1x attrib");
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028BE0_PA_SC_AA_CONFIG, &val) && val == 0u,
          "resolve final AA_CONFIG 0");
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028040_DB_Z_INFO, &val) && val == 0u,
          "resolve final DB_Z_INFO 0");

    nvmtl_gfx11_ext_draw_validate_info vi;
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(buf, 139u, &rd, &vi) == NVMTL_GFX11_EXT_OK,
          "validate resolve IB with desc OK");
    CHECK(vi.saw_draw == 1 && vi.draw_count == 1u && vi.direct_draw_count == 1u &&
          vi.indirect_draw_count == 0u && vi.draw_index2_count == 0u, "resolve draw counts");
    CHECK(vi.direct_vertex_count == 3u && vi.direct_initiator == NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX,
          "resolve 3-vertex AUTO_INDEX fullscreen triangle");
    CHECK(vi.num_instances_count == 1u && vi.last_num_instances == 1u, "resolve NUM_INSTANCES(1)");
    CHECK(vi.last_prim_type == 4u && vi.last_out_prim_type == 2u, "resolve TRILIST / TRISTRIP out prim");
    CHECK(vi.sample_count == 1u && vi.saw_msaa_1x_state == 1 && vi.saw_msaa_4x == 0, "resolve final 1x state");
    CHECK(vi.saw_cb0 == 1 && vi.last_cb_color0_info == 0x0006070Cu &&
          vi.last_cb_color0_attrib == 0u && vi.last_cb_color0_attrib3 == 0x01000001u, "resolve final CB0 state");
    CHECK(vi.last_pa_sc_aa_config == 0u && vi.last_pa_sc_mode_cntl_0 == 0x22u &&
          vi.last_db_eqaa == 0x00130000u && vi.last_db_alpha_to_mask == 0u, "resolve final AA/DB state");
    CHECK(vi.last_sample_locs_x0y0 == 0u && vi.last_sample_locs_x1y1 == 0u &&
          vi.last_centroid_priority_0 == 0u && vi.last_centroid_priority_1 == 0u,
          "resolve final sample locs/centroid clean");
    CHECK(vi.last_db_z_info == 0u && vi.last_db_stencil_info == 0u, "resolve final null DS");
    CHECK(vi.saw_pws_release == 1 && vi.saw_pws_acquire == 1 && vi.saw_pws_gl2_wb == 1 &&
          vi.saw_cb_meta_flush == 1 && vi.saw_ts_flush == 1, "resolve post-draw flush witnesses");
    CHECK(vi.error_reason == NULL && vi.first_bad_dw == 0u, "resolve validation info clean");
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(buf, 139u, NULL, &vi) == NVMTL_GFX11_EXT_OK,
          "validate resolve IB without desc OK");

    /* BGRA8_UNORM resolve applies SX FP16 downconvert. */
    nvmtl_gfx11_ext_resolve_desc brd = resolve_base_desc();
    brd.src.format = NVMTL_GFX11_FMT_BGRA8_UNORM;
    brd.src.pitch_bytes = 128u * 4u;
    brd.src_span_bytes = 128u * 4u * 64u * 4u;
    brd.dst.format = NVMTL_GFX11_FMT_BGRA8_UNORM;
    brd.dst.pitch_bytes = 128u * 4u;
    brd.dst_span_bytes = 128u * 4u * 64u;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&brd) == NVMTL_GFX11_EXT_OK, "BGRA8 resolve desc valid");
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_resolve(&ib, &brd, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 139u,
          "emit BGRA8 resolve 139 dw");
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028C70_CB_COLOR0_INFO, &val) && val == 0x0002880Au &&
          ib_ctx_reg_value(buf, 139u, NVMTL_R_028754_SX_PS_DOWNCONVERT, &val) && val == 5u &&
          ib_ctx_reg_value(buf, 139u, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, &val) && val == 6u,
          "BGRA8 resolve dst CB0 SX downconvert");
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(buf, 139u, &brd, &vi) == NVMTL_GFX11_EXT_OK,
          "validate BGRA8 resolve OK");

    /* R8 resolve propagates FORCE_DST_ALPHA_1. */
    nvmtl_gfx11_ext_resolve_desc rrd = resolve_base_desc();
    rrd.src.format = NVMTL_GFX11_FMT_R8_UNORM;
    rrd.src.width = 128u;
    rrd.src.height = 64u;
    rrd.src.pitch_bytes = 256u;
    rrd.src_span_bytes = 256ull * 64ull * 4ull;
    rrd.dst.format = NVMTL_GFX11_FMT_R8_UNORM;
    rrd.dst.width = 128u;
    rrd.dst.height = 64u;
    rrd.dst.pitch_bytes = 256u;
    rrd.dst_span_bytes = 256ull * 64ull;
    CHECK(nvmtl_gfx11_ext_validate_resolve(&rrd) == NVMTL_GFX11_EXT_OK, "R8 resolve desc valid");
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_resolve(&ib, &rrd, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 139u,
          "emit R8 resolve 139 dw");
    CHECK(ib_ctx_reg_value(buf, 139u, NVMTL_R_028C74_CB_COLOR0_ATTRIB, &val) && val == 4u &&
          ib_ctx_reg_value(buf, 139u, NVMTL_R_028C70_CB_COLOR0_INFO, &val) && val == 0x00028001u,
          "R8 resolve CB0 force alpha 1 + info");
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(buf, 139u, &rrd, &vi) == NVMTL_GFX11_EXT_OK,
          "validate R8 resolve OK");

    /* Error and overflow paths. */
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    ndw = 999u;
    CHECK(nvmtl_gfx11_ext_emit_resolve(&ib, NULL, &ndw) == NVMTL_GFX11_EXT_ERR_ARG && ndw == 0u && ib.ndw == 0u,
          "resolve NULL desc ERR_ARG resets ndw_out");
    CHECK(nvmtl_gfx11_ext_emit_resolve(NULL, &rd, &ndw) == NVMTL_GFX11_EXT_ERR_ARG, "resolve NULL ib ERR_ARG");

    uint32_t sbuf[160];
    nvmtl_gfx11_ib sib;
    nvmtl_gfx11_ib_init(&sib, sbuf, 138u);
    ndw = 777u;
    CHECK(nvmtl_gfx11_ext_emit_resolve(&sib, &rd, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW && ndw == 0u && sib.ndw == 0u,
          "resolve overflow at cap 138");
    nvmtl_gfx11_ib_init(&sib, sbuf, 140u);
    sbuf[0] = 0x0BADC0DEu;
    sib.ndw = 2u;
    CHECK(nvmtl_gfx11_ext_emit_resolve(&sib, &rd, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          sib.ndw == 2u && sbuf[0] == 0x0BADC0DEu, "resolve overflow rollback preserves prefix");
    nvmtl_gfx11_ib_init(&sib, sbuf, 139u);
    CHECK(nvmtl_gfx11_ext_emit_resolve(&sib, &rd, &ndw) == NVMTL_GFX11_EXT_OK && sib.ndw == 139u,
          "resolve fits exact cap 139");

    /* Tamper matrix for validate_resolve_ib. */
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_resolve(&ib, &rd, &ndw) == NVMTL_GFX11_EXT_OK && ib.ndw == 139u, "re-emit resolve base");
    uint32_t t[160];
    memcpy(t, buf, 139u * sizeof(uint32_t));

    /* 1. CB_COLOR0_ATTRIB patched to 4x (last write lives in dst CB0 block after 1x restore). */
    size_t p = ib_find_ctx_reg_last_pos(t, 139u, NVMTL_R_028C74_CB_COLOR0_ATTRIB);
    CHECK(p != SIZE_MAX && p >= 42u && p < 86u, "resolve dst CB attrib position");
    if (p != SIZE_MAX) {
        uint32_t save = t[p];
        t[p] = 2u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve dst CB attrib 4x rejected");
        t[p] = save;
    }

    /* 2. 1x restore sample locs left at 4x. */
    p = ib_find_ctx_reg_last_pos(t, 139u, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0);
    CHECK(p != SIZE_MAX && p < 42u, "resolve restore sample locs position");
    if (p != SIZE_MAX) {
        uint32_t save = t[p];
        t[p] = 0x622AE6AEu;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve restore stale sample locs rejected");
        t[p] = save;
    }

    /* 3. DRAW_INDEX_AUTO vertex count 2 / 0. */
    size_t dpos = ib_find_packet_by_op(t, 139u, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO, 0u);
    CHECK(dpos != SIZE_MAX, "resolve DRAW_INDEX_AUTO packet position");
    if (dpos != SIZE_MAX) {
        t[dpos + 1u] = 2u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve vertex count 2 rejected");
        t[dpos + 1u] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve vertex count 0 rejected");
        t[dpos + 1u] = 3u;
    }

    /* 4. NUM_INSTANCES 0 / 2. */
    size_t nipos = ib_find_packet_by_op(t, 139u, NVMTL_GFX11_PKT3_NUM_INSTANCES, 0u);
    CHECK(nipos != SIZE_MAX, "resolve NUM_INSTANCES position");
    if (nipos != SIZE_MAX) {
        t[nipos + 1u] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve NUM_INSTANCES 0 rejected");
        t[nipos + 1u] = 2u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve NUM_INSTANCES 2 rejected");
        t[nipos + 1u] = 1u;
    }

    /* 5. PWS release merged with memory write. */
    uint32_t w1tmp = 0u;
    size_t relpos = ib_find_release_pos(t, 139u, 1, 0u, &w1tmp);
    CHECK(relpos != SIZE_MAX && w1tmp == 0x8070352Du, "resolve PWS release packet found");
    if (relpos != SIZE_MAX) {
        t[relpos + 2u] = 1u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve merged PWS w2 rejected");
        t[relpos + 2u] = 0u;
    }

    /* 6. ACQUIRE GCR_CNTL without GL2 writeback. */
    size_t acqpos = ib_find_acquire_pos(t, 139u, 0u);
    CHECK(acqpos != SIZE_MAX, "resolve acquire packet found");
    if (acqpos != SIZE_MAX) {
        t[acqpos + 7u] = 0x00010000u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve acquire GCR missing GL2_WB rejected");
        t[acqpos + 7u] = 0u;
    }

    /* 7. CB0 base / info mismatch vs expected desc. */
    memcpy(t, buf, 139u * sizeof(uint32_t));
    p = ib_find_ctx_reg_last_pos(t, 139u, NVMTL_R_028C60_CB_COLOR0_BASE);
    CHECK(p != SIZE_MAX, "resolve CB base position");
    if (p != SIZE_MAX) {
        t[p] ^= 0x100u;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, &rd, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve CB base vs desc rejected");
        t[p] ^= 0x100u;
    }
    p = ib_find_ctx_reg_last_pos(t, 139u, NVMTL_R_028C70_CB_COLOR0_INFO);
    CHECK(p != SIZE_MAX, "resolve CB info position");
    if (p != SIZE_MAX) {
        t[p] = 0x0002880Au;
        CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, &rd, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper resolve CB info vs desc rejected");
        t[p] = 0x0006070Cu;
    }

    /* 8. Removing the 1x restore block (zeroed -> last write becomes 0 but restore_mask not satisfied when
     *    preceded by explicit 4x state). Build a 4x+139 stream and validate slice: easier - patch restore
     *    PA_SC_AA_CONFIG to 0 is already default; ensure restored mask fails when restore values patched. */
    /* 9. Length mismatch / trailing / truncated. */
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 138u, &rd, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "resolve truncated vs desc rejected");
    t[139u] = 0u;
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 140u, &rd, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "resolve trailing vs desc rejected");
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(NULL, 139u, &rd, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "resolve NULL IB rejected");
    nvmtl_gfx11_ext_resolve_desc badrd = rd;
    badrd.dst.gpu_va = badrd.src.gpu_va;
    CHECK(nvmtl_gfx11_ext_validate_resolve_ib(t, 139u, &badrd, &vi) == NVMTL_GFX11_EXT_ERR_RESOLVE,
          "resolve validator invalid expect_desc propagates");
}

/* ================================================================================================================ */
/* Section 4: Instanced & indirect draw PM4                                                                         */
/* ================================================================================================================ */

static void test_num_instances_and_offsets(void)
{
    uint32_t buf[128];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    buf[0] = 0x11111111u;
    buf[1] = 0x22222222u;
    buf[2] = 0x33333333u;
    ib.ndw = 3u;
    uint32_t ndw = 99u;

    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_emit_num_instances(&ib, 0u, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 0u && ib.ndw == 3u,
          "NUM_INSTANCES 0 is a clean no-op (0 dw, IB untouched)");
    CHECK(buf[0] == 0x11111111u && buf[1] == 0x22222222u && buf[2] == 0x33333333u, "NUM_INSTANCES 0 no corruption");

    st = nvmtl_gfx11_ext_emit_num_instances(&ib, 1u, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 2u && ib.ndw == 5u, "NUM_INSTANCES 1 emits 2 dw");
    CHECK(buf[3] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u) && buf[4] == 1u,
          "NUM_INSTANCES(1) packet exact (never rewritten from 0)");

    st = nvmtl_gfx11_ext_emit_num_instances(&ib, 0xFFFFFFFFu, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 2u && ib.ndw == 7u &&
          buf[5] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u) && buf[6] == 0xFFFFFFFFu,
          "NUM_INSTANCES max payload preserved");

    CHECK(nvmtl_gfx11_ext_emit_num_instances(NULL, 1u, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "NUM_INSTANCES NULL ib rejected");
    nvmtl_gfx11_ib nullib;
    nullib.buf = NULL; nullib.cap_dw = 8u; nullib.ndw = 0u;
    CHECK(nvmtl_gfx11_ext_emit_num_instances(&nullib, 1u, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "NUM_INSTANCES NULL buf rejected");

    nvmtl_gfx11_ib_init(&ib, buf, 1u);
    ndw = 99u;
    CHECK(nvmtl_gfx11_ext_emit_num_instances(&ib, 5u, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          ndw == 0u && ib.ndw == 0u, "NUM_INSTANCES overflow at cap 1");

    /* baseVertex / baseInstance offsets. */
    CHECK(NVMTL_EXT_GS_USER_DATA0_LOC == 0x8Cu, "GS USER_DATA_0 loc is 0x8C (s8 with s[0:1] ring_offsets)");
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    ndw = 0u;
    st = nvmtl_gfx11_ext_emit_draw_offsets(&ib, 0x1234u, 7u, 0u, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 10u && ib.ndw == 10u, "draw offsets emit 10 dw");
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u) &&
          buf[1] == NVMTL_GFX11_UCFG_IDX(NVMTL_R_030928_GE_INDX_OFFSET) && buf[2] == 0x1234u,
          "draw offsets GE_INDX_OFFSET packet");
    CHECK(buf[3] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u) &&
          buf[4] == NVMTL_GFX11_UCFG_IDX(NVMTL_R_030968_VGT_INSTANCE_BASE_ID) && buf[5] == 7u,
          "draw offsets VGT_INSTANCE_BASE_ID packet");
    CHECK(buf[6] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 3u) &&
          buf[7] == NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0) &&
          buf[8] == 0x1234u && buf[9] == 7u, "draw offsets GS USER_DATA pair packet");
    CHECK(buf[7] == 0x8Cu, "GS USER_DATA pair raw index is 0x8C");

    /* Slot 14 fits within 16 SGPR budget; slot 15 rejected. */
    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    st = nvmtl_gfx11_ext_emit_draw_offsets(&ib, 11u, 22u, 14u, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 10u && buf[7] == (NVMTL_EXT_GS_USER_DATA0_LOC + 14u) &&
          buf[7] == 0x9Au && buf[8] == 11u && buf[9] == 22u, "draw offsets slot 14 maps to GS loc 0x9A");

    nvmtl_gfx11_ib_init(&ib, buf, 128u);
    buf[0] = 0xABCD1234u;
    ib.ndw = 1u;
    ndw = 99u;
    CHECK(nvmtl_gfx11_ext_emit_draw_offsets(&ib, 11u, 22u, 15u, &ndw) == NVMTL_GFX11_EXT_ERR_ARG &&
          ndw == 0u && ib.ndw == 1u && buf[0] == 0xABCD1234u, "draw offsets slot 15 rejected (16-SGPR cap)");
    CHECK(nvmtl_gfx11_ext_emit_draw_offsets(&ib, 1u, 2u, 0xFFFFFFFFu, &ndw) == NVMTL_GFX11_EXT_ERR_ARG,
          "draw offsets huge slot rejected");
    CHECK(nvmtl_gfx11_ext_emit_draw_offsets(NULL, 1u, 2u, 0u, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "draw offsets NULL ib rejected");

    nvmtl_gfx11_ib_init(&ib, buf, 9u);
    CHECK(nvmtl_gfx11_ext_emit_draw_offsets(&ib, 1u, 2u, 0u, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          ib.ndw == 0u && ndw == 0u, "draw offsets overflow at cap 9");
    nvmtl_gfx11_ib_init(&ib, buf, 12u);
    buf[0] = 0x55555555u;
    ib.ndw = 3u;
    CHECK(nvmtl_gfx11_ext_emit_draw_offsets(&ib, 1u, 2u, 0u, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          ib.ndw == 3u && buf[0] == 0x55555555u, "draw offsets overflow preserves prefix");
}

static nvmtl_gfx11_ext_indirect_desc indirect_base_desc(void)
{
    nvmtl_gfx11_ext_indirect_desc d;
    memset(&d, 0, sizeof(d));
    d.buffer_va = T_ARG_VA;
    d.buffer_size = 4096ull;
    d.offset_bytes = 0u;
    d.stride_bytes = 16u;
    d.draw_count = 1u;
    d.index_type = NVMTL_GFX11_INDEX_NONE;
    d.vs_user_data_slot = 0u;
    d.index_buffer_va = 0ull;
    d.index_buffer_size = 0ull;
    return d;
}

static void test_indirect_nonindexed(void)
{
    uint32_t buf[256];
    nvmtl_gfx11_ib ib;
    uint32_t ndw = 0u;
    nvmtl_gfx11_ext_indirect_desc d = indirect_base_desc();

    /* Single non-indexed indirect draw: 4 (SET_BASE) + 5 (DRAW_INDIRECT) = 9 dw. */
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 9u && ib.ndw == 9u, "indirect non-indexed 1 draw 9 dw");
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_SET_BASE, 3u) && buf[1] == 1u &&
          buf[2] == (uint32_t)(T_ARG_VA & 0xFFFFFFFFull) && buf[3] == (uint32_t)(T_ARG_VA >> 32),
          "SET_BASE base_index=1 + 8B-aligned buffer VA");
    CHECK(buf[4] == NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_DRAW_INDIRECT, 4u), "DRAW_INDIRECT header 4 payload");
    CHECK(buf[5] == 0u && buf[6] == 0x8Cu && buf[7] == 0x8Du &&
          buf[8] == NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX, "DRAW_INDIRECT words offset/locs/initiator");

    nvmtl_gfx11_ext_draw_validate_info vi;
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 9u, &d, &vi) == NVMTL_GFX11_EXT_OK,
          "validate non-indexed indirect IB with desc OK");
    CHECK(vi.indirect_draw_count == 1u && vi.draw_count == 1u && vi.direct_draw_count == 0u &&
          vi.draw_index2_count == 0u, "indirect validation draw counts");
    CHECK(vi.saw_set_base == 1 && vi.last_base_index == 1u && vi.direct_base_va == T_ARG_VA,
          "indirect validation SET_BASE decode");
    CHECK(vi.indirect_data_offset == 0u && vi.indirect_vtx_loc == 0x8Cu && vi.indirect_inst_loc == 0x8Du &&
          vi.indirect_initiator == NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX, "indirect validation packet decode");
    CHECK(vi.last_vgt_index_type == 0xFFFFFFFFu && vi.saw_vgt_index_type == 0, "non-indexed has no VGT_INDEX_TYPE");
    CHECK(vi.error_reason == NULL && vi.first_bad_dw == 0u, "non-indexed validation info clean");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 9u, NULL, &vi) == NVMTL_GFX11_EXT_OK,
          "validate non-indexed indirect without desc OK");

    /* 3 draws, offset 8, stride 16, slot 2 -> 4 + 15 = 19 dw; offsets 8, 24, 40; locs 0x8E/0x8F. */
    d = indirect_base_desc();
    d.draw_count = 3u;
    d.offset_bytes = 8u;
    d.vs_user_data_slot = 2u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    st = nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 19u && ib.ndw == 19u, "indirect non-indexed 3 draws 19 dw");
    for (uint32_t i = 0u; i < 3u; i++) {
        const size_t p = 4u + (size_t)i * 5u;
        const uint32_t expect_off = 8u + i * 16u;
        CHECK(buf[p] == NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_DRAW_INDIRECT, 4u) &&
              buf[p + 1u] == expect_off && buf[p + 2u] == 0x8Eu && buf[p + 3u] == 0x8Fu &&
              buf[p + 4u] == NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX,
              "DRAW_INDIRECT record stride/offset/slot pair");
    }
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 19u, &d, &vi) == NVMTL_GFX11_EXT_OK &&
          vi.indirect_draw_count == 3u && vi.indirect_data_offset == 40u &&
          vi.indirect_vtx_loc == 0x8Eu && vi.indirect_inst_loc == 0x8Fu,
          "validate 3-draw indirect IB last record fields");

    /* 4 draws with stride 32 -> 4 + 20 = 24 dw; offsets 0,32,64,96. */
    d = indirect_base_desc();
    d.draw_count = 4u;
    d.stride_bytes = 32u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    st = nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 24u, "indirect non-indexed 4 draws stride 32 -> 24 dw");
    CHECK(buf[4 + 1u] == 0u && buf[4 + 5u + 1u] == 32u && buf[4 + 10u + 1u] == 64u && buf[4 + 15u + 1u] == 96u,
          "stride 32 data offsets 0/32/64/96");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 24u, &d, &vi) == NVMTL_GFX11_EXT_OK &&
          vi.indirect_draw_count == 4u && vi.indirect_data_offset == 96u, "validate 4-draw stride 32 OK");

    /* stride 20 (>=16, 4B aligned) is accepted for non-indexed. */
    d = indirect_base_desc();
    d.stride_bytes = 20u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 9u,
          "non-indexed stride 20 accepted");

    /* draw_count == 0: clean no-op, 0 dw, IB untouched, validator OK on empty slice. */
    d = indirect_base_desc();
    d.draw_count = 0u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    buf[0] = 0xDEADBEEFu;
    ib.ndw = 1u;
    ndw = 99u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK &&
          ndw == 0u && ib.ndw == 1u && buf[0] == 0xDEADBEEFu, "indirect draw_count 0 is a clean no-op");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(NULL, 0u, &d, &vi) == NVMTL_GFX11_EXT_OK,
          "validate draw_count 0 expects empty IB OK");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 1u, &d, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate draw_count 0 rejects non-empty IB");

    /* 4-byte aligned buffer_va residual folded into data_offset; SET_BASE stays 8B aligned. */
    d = indirect_base_desc();
    d.buffer_va = T_ARG_VA + 4ull;
    d.offset_bytes = 8u;
    d.draw_count = 2u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    st = nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 14u, "indirect 4B-aligned buffer VA accepted (14 dw)");
    CHECK(buf[2] == (uint32_t)(T_ARG_VA & 0xFFFFFFFFull) && buf[3] == (uint32_t)(T_ARG_VA >> 32),
          "SET_BASE emitted 8B-aligned base for 4B-aligned input");
    CHECK(buf[4 + 1u] == 12u && buf[9 + 1u] == 28u, "4B residual folded into data offsets 12/28");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 14u, &d, &vi) == NVMTL_GFX11_EXT_OK &&
          vi.direct_base_va == T_ARG_VA && vi.indirect_data_offset == 28u &&
          vi.indirect_draw_count == 2u, "validate 4B residual stream OK");

    /* data_offset > 4 GB rejected; exact 0xFFFFFFFF accepted. */
    d = indirect_base_desc();
    d.buffer_va = T_ARG_VA + 4ull;
    d.buffer_size = 0x100000010ull;
    d.offset_bytes = 0xFFFFFFFCu;
    d.draw_count = 1u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "folded data_offset exceeding 32-bit rejected");
    d.buffer_va = T_ARG_VA;
    d.buffer_size = 0x100000000ull;
    d.offset_bytes = 0xFFFFFFF0u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    st = nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 9u && buf[5] == 0xFFFFFFF0u,
          "data_offset 0xFFFFFFF0 within 32-bit accepted");

    /* Bounds & descriptor validation failures. */
    d = indirect_base_desc();
    d.stride_bytes = 12u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "non-indexed stride 12 (<16) rejected");
    d = indirect_base_desc();
    d.stride_bytes = 18u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "non-4B-aligned stride rejected");
    d = indirect_base_desc();
    d.offset_bytes = 2u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "non-4B-aligned offset rejected");
    d = indirect_base_desc();
    d.buffer_va = 0ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "zero buffer VA rejected");
    d = indirect_base_desc();
    d.buffer_va = T_ARG_VA + 2ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "2B-aligned buffer VA rejected");
    d = indirect_base_desc();
    d.buffer_va = 0x0001000000000000ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "non-canonical buffer VA rejected");
    d = indirect_base_desc();
    d.buffer_size = 0ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "zero buffer size rejected");
    d = indirect_base_desc();
    d.buffer_va = 0xFFFF800000400000ull;
    d.buffer_size = 0x800000000000ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "buffer VA + size 64-bit overflow rejected");
    d = indirect_base_desc();
    d.buffer_va = 0x00007FFFFFFF0000ull;
    d.buffer_size = 0x20000ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "buffer crossing canonical boundary rejected");
    d = indirect_base_desc();
    d.offset_bytes = 128u;
    d.buffer_size = 64ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "offset beyond buffer size rejected");
    d = indirect_base_desc();
    d.offset_bytes = 64u;
    d.buffer_size = 79ull; /* 15 bytes remain < 16B record */
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "record partially out of bounds rejected");
    d.buffer_size = 80ull;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 9u,
          "record ending exactly at buffer_size accepted");
    d = indirect_base_desc();
    d.draw_count = 2u;
    d.stride_bytes = 16u;
    d.buffer_size = 31ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "2-draw stride 16 buffer 31B rejected");
    d.buffer_size = 32ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK,
          "2-draw stride 16 buffer 32B accepted");
    d = indirect_base_desc();
    d.draw_count = NVMTL_EXT_MAX_INDIRECT_DRAWS + 1u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "draw_count > 64 rejected");
    d = indirect_base_desc();
    d.draw_count = NVMTL_EXT_MAX_INDIRECT_DRAWS;
    d.buffer_size = 64ull * 16ull;
    uint32_t bigbuf[512];
    nvmtl_gfx11_ib bigib;
    nvmtl_gfx11_ib_init(&bigib, bigbuf, 512u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&bigib, &d, &ndw) == NVMTL_GFX11_EXT_OK &&
          bigib.ndw == 4u + 64u * 5u && ndw == 4u + 64u * 5u,
          "draw_count 64 max accepted (324 dw)");
    d = indirect_base_desc();
    d.vs_user_data_slot = 15u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "indirect slot 15 rejected");
    d = indirect_base_desc();
    d.vs_user_data_slot = 14u;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK &&
          buf[6] == 0x9Au && buf[7] == 0x9Bu, "indirect slot 14 -> locs 0x9A/0x9B");
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(NULL, &d, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "indirect NULL ib rejected");
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, NULL, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "indirect NULL desc rejected");
    nvmtl_gfx11_ib nullib;
    nullib.buf = NULL; nullib.cap_dw = 16u; nullib.ndw = 0u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&nullib, &d, NULL) == NVMTL_GFX11_EXT_ERR_ARG,
          "indirect NULL buf rejected");

    /* Overflow & atomic rollback. */
    uint32_t sbuf[32];
    nvmtl_gfx11_ib sib;
    d = indirect_base_desc();
    nvmtl_gfx11_ib_init(&sib, sbuf, 8u);
    ndw = 55u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&sib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          ndw == 0u && sib.ndw == 0u, "indirect overflow at cap 8");
    nvmtl_gfx11_ib_init(&sib, sbuf, 10u);
    sbuf[0] = 0x77777777u;
    sib.ndw = 2u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&sib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          sib.ndw == 2u && sbuf[0] == 0x77777777u, "indirect overflow preserves prefix");

    /* Tamper matrix for non-indexed validate_indirect_ib. */
    d = indirect_base_desc();
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 9u, "emit base indirect");
    uint32_t t[32];
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[1] = 0u; /* SET_BASE base_index must be 1 */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper SET_BASE base_index 0 rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[2] |= 4u; /* SET_BASE reserved bits [2:0] */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper SET_BASE reserved low bits rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[3] = 0x00010000u; /* non-canonical SET_BASE high word */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper SET_BASE non-canonical VA rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[8] = 1u; /* DRAW_INDIRECT initiator IMMEDIATE */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper DRAW_INDIRECT initiator IMMEDIATE rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[6] = 0x8Bu; /* baseVertex loc below GS USER_DATA_0 */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper baseVertex loc below GS range rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[6] = 0x8Cu + 15u; /* pair would exceed 16-SGPR budget */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper baseVertex loc beyond slot 14 rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[7] = 0x8Fu; /* instance loc not contiguous pair */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper non-contiguous instance loc rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[6] |= 0x00010000u; /* reserved upper 16 bits on w2 */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper indirect w2 reserved bits rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[7] |= 0x10000000u; /* START_INDX_ENABLE reserved bit */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper indirect w3 start_indx_enable bit rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    t[5] |= 1u; /* unaligned data_offset */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 9u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper unaligned indirect data_offset rejected");
    memcpy(t, buf, 9u * sizeof(uint32_t));

    /* Missing SET_BASE: slice starting at DRAW_INDIRECT. */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf + 4u, 5u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "indirect draw without SET_BASE rejected");

    /* Desc mismatch / invalid desc propagation. */
    nvmtl_gfx11_ext_indirect_desc d2 = indirect_base_desc();
    d2.buffer_va = T_ARG_VA + 8ull;
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 9u, &d2, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate indirect desc base VA mismatch rejected");
    d2 = indirect_base_desc();
    d2.stride_bytes = 12u;
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 9u, &d2, &vi) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "validate indirect invalid desc propagates ERR_INDIRECT");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(NULL, 0u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate indirect empty IB rejected");
}

static void test_indirect_indexed(void)
{
    uint32_t buf[256];
    nvmtl_gfx11_ib ib;
    uint32_t ndw = 0u;

    nvmtl_gfx11_ext_indirect_desc d = indirect_base_desc();
    d.index_type = NVMTL_GFX11_INDEX_UINT16;
    d.stride_bytes = 20u;
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 2048ull;

    /* Single indexed UINT16 indirect draw: 8 (VGT_INDEX_TYPE+INDEX_BASE+SIZE) + 4 (SET_BASE) + 5 = 17 dw. */
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 17u && ib.ndw == 17u, "indirect indexed UINT16 1 draw 17 dw");
    CHECK(buf[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u), "VGT_INDEX_TYPE pkt header");
    CHECK(buf[1] == 0x20000243u, "VGT_INDEX_TYPE raw index = idx 2 | UCFG idx 0x243");
    CHECK(buf[1] == (NVMTL_GFX11_UCFG_IDX(NVMTL_EXT_R_03090C_VGT_INDEX_TYPE) | (2u << 28)), "VGT_INDEX_TYPE idx=2 exact");
    CHECK(buf[2] == NVMTL_EXT_V_03090C_VGT_INDEX_16 && buf[2] == 0u, "UINT16 -> VGT_INDEX_16");
    CHECK(buf[3] == NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_INDEX_BASE, 2u) &&
          buf[4] == (uint32_t)(T_IBO_VA & 0xFFFFFFFFull) && buf[5] == (uint32_t)(T_IBO_VA >> 32),
          "INDEX_BASE packet exact");
    CHECK(buf[6] == NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_INDEX_BUFFER_SIZE, 1u) && buf[7] == 1024u,
          "INDEX_BUFFER_SIZE packet (2048B / 2 = 1024 indices)");
    CHECK(buf[8] == NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_SET_BASE, 3u) && buf[9] == 1u &&
          buf[10] == (uint32_t)(T_ARG_VA & 0xFFFFFFFFull) && buf[11] == (uint32_t)(T_ARG_VA >> 32),
          "indexed SET_BASE packet");
    CHECK(buf[12] == NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_DRAW_INDEX_INDIRECT, 4u) &&
          buf[13] == 0u && buf[14] == 0x8Cu && buf[15] == 0x8Du &&
          buf[16] == NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA,
          "DRAW_INDEX_INDIRECT packet words");

    nvmtl_gfx11_ext_draw_validate_info vi;
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 17u, &d, &vi) == NVMTL_GFX11_EXT_OK,
          "validate indexed UINT16 indirect IB OK");
    CHECK(vi.saw_vgt_index_type == 1 && vi.last_vgt_index_type == NVMTL_EXT_V_03090C_VGT_INDEX_16,
          "validated VGT_INDEX_TYPE UINT16");
    CHECK(vi.saw_index_base == 1 && vi.index_base_va == T_IBO_VA, "validated INDEX_BASE VA");
    CHECK(vi.saw_index_buffer_size == 1 && vi.index_buffer_size == 1024u, "validated INDEX_BUFFER_SIZE count");
    CHECK(vi.indirect_draw_count == 1u && vi.indirect_initiator == NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA &&
          vi.indirect_vtx_loc == 0x8Cu && vi.indirect_inst_loc == 0x8Du, "validated indexed indirect draw info");
    CHECK(vi.error_reason == NULL && vi.first_bad_dw == 0u, "indexed validation info clean");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 17u, NULL, &vi) == NVMTL_GFX11_EXT_OK,
          "validate indexed indirect without desc OK");

    /* UINT32, 2 draws, stride 24, offset 8, slot 3 -> 12 + 10 = 22 dw. */
    d = indirect_base_desc();
    d.index_type = NVMTL_GFX11_INDEX_UINT32;
    d.stride_bytes = 24u;
    d.offset_bytes = 8u;
    d.draw_count = 2u;
    d.vs_user_data_slot = 3u;
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 4096ull;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    st = nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw);
    CHECK(st == NVMTL_GFX11_EXT_OK && ndw == 22u && ib.ndw == 22u, "indirect indexed UINT32 2 draws 22 dw");
    CHECK(buf[2] == NVMTL_EXT_V_03090C_VGT_INDEX_32 && buf[2] == 1u, "UINT32 -> VGT_INDEX_32");
    CHECK(buf[7] == 1024u, "INDEX_BUFFER_SIZE (4096B / 4 = 1024 indices)");
    CHECK(buf[12 + 1u] == 8u && buf[12 + 2u] == 0x8Fu && buf[12 + 3u] == 0x90u && buf[12 + 4u] == 0u,
          "first indexed record offset 8 slots 0x8F/0x90");
    CHECK(buf[17 + 1u] == 32u && buf[17 + 2u] == 0x8Fu && buf[17 + 3u] == 0x90u && buf[17 + 4u] == 0u,
          "second indexed record offset 32 slots 0x8F/0x90");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 22u, &d, &vi) == NVMTL_GFX11_EXT_OK &&
          vi.indirect_draw_count == 2u && vi.indirect_data_offset == 32u &&
          vi.last_vgt_index_type == NVMTL_EXT_V_03090C_VGT_INDEX_32 &&
          vi.index_buffer_size == 1024u && vi.indirect_vtx_loc == 0x8Fu &&
          vi.indirect_inst_loc == 0x90u, "validate UINT32 2-draw indexed IB OK");

    /* draw_count 0 indexed: clean no-op. */
    d = indirect_base_desc();
    d.index_type = NVMTL_GFX11_INDEX_UINT16;
    d.stride_bytes = 20u;
    d.draw_count = 0u;
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 2048ull;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    buf[0] = 0x12345678u;
    ib.ndw = 1u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK &&
          ndw == 0u && ib.ndw == 1u && buf[0] == 0x12345678u, "indexed draw_count 0 clean no-op");
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(NULL, 0u, &d, &vi) == NVMTL_GFX11_EXT_OK,
          "validate indexed draw_count 0 OK");

    /* Non-indexed descriptor ignores stale IBO fields. */
    d = indirect_base_desc();
    d.index_buffer_va = 1ull;
    d.index_buffer_size = 1ull;
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 9u,
          "non-indexed ignores IBO fields");

    /* Invalid indexed descriptors. */
    d = indirect_base_desc();
    d.index_type = NVMTL_GFX11_INDEX_UINT8_UNSUPPORTED;
    d.stride_bytes = 20u;
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 2048ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "UINT8 index type rejected");
    d.index_type = (nvmtl_gfx11_ext_index_type)99;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "unknown index type rejected");

    d = indirect_base_desc();
    d.index_type = NVMTL_GFX11_INDEX_UINT16;
    d.stride_bytes = 16u; /* < 20 indexed record */
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 2048ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "indexed stride 16 (<20) rejected");
    d.stride_bytes = 19u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "indexed stride 19 (unaligned) rejected");
    d.stride_bytes = 24u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK,
          "indexed stride 24 accepted");

    d.stride_bytes = 20u;
    d.index_buffer_va = T_IBO_VA + 1ull; /* odd VA for UINT16 */
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "UINT16 IBO odd VA rejected");
    d.index_buffer_va = T_IBO_VA + 2ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK,
          "UINT16 IBO 2B-aligned VA accepted");
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 0ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "IBO size 0 rejected");
    d.index_buffer_size = 3ull; /* odd for UINT16 */
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "UINT16 odd IBO size rejected");
    d.index_buffer_size = 2048ull;
    d.index_buffer_va = 0x0001000000000000ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "IBO non-canonical VA rejected");
    d.index_buffer_va = 0xFFFF800000400000ull;
    d.index_buffer_size = 0x800000000000ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "IBO VA + size overflow rejected");
    d.index_buffer_va = 0x00007FFFFFFF0000ull;
    d.index_buffer_size = 0x20000ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "IBO crossing canonical boundary rejected");
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 0x200000000ull; /* > 0xFFFFFFFF * 2 */
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "UINT16 IBO size exceeding 32-bit index count rejected");
    d.index_type = NVMTL_GFX11_INDEX_UINT32;
    d.index_buffer_va = T_IBO_VA + 2ull; /* not 4B aligned for UINT32 */
    d.index_buffer_size = 2048ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "UINT32 IBO 2B-aligned VA rejected");
    d.index_buffer_va = T_IBO_VA + 4ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK,
          "UINT32 IBO 4B-aligned VA accepted");
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 4098ull; /* not multiple of 4 */
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "UINT32 non-4B-multiple IBO size rejected");
    d.index_buffer_size = 0x400000000ull; /* > 0xFFFFFFFF * 4 */
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "UINT32 IBO size exceeding 32-bit index count rejected");

    /* 2-draw indexed bounds. */
    d = indirect_base_desc();
    d.index_type = NVMTL_GFX11_INDEX_UINT16;
    d.stride_bytes = 20u;
    d.draw_count = 2u;
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 2048ull;
    d.buffer_size = 39ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_INDIRECT,
          "2-draw indexed stride 20 buffer 39B rejected");
    d.buffer_size = 40ull;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 22u,
          "2-draw indexed stride 20 buffer 40B accepted");

    /* Overflow rollback for indexed (need 17 dw). */
    uint32_t sbuf[32];
    nvmtl_gfx11_ib sib;
    d.draw_count = 1u;
    nvmtl_gfx11_ib_init(&sib, sbuf, 16u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&sib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          sib.ndw == 0u && ndw == 0u, "indexed overflow at cap 16");
    nvmtl_gfx11_ib_init(&sib, sbuf, 18u);
    sbuf[0] = 0x0F0F0F0Fu;
    sib.ndw = 2u;
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&sib, &d, &ndw) == NVMTL_GFX11_EXT_ERR_OVERFLOW &&
          sib.ndw == 2u && sbuf[0] == 0x0F0F0F0Fu, "indexed overflow preserves prefix");

    /* Tamper matrix for indexed validate_indirect_ib. */
    nvmtl_gfx11_ib_init(&ib, buf, 256u);
    CHECK(nvmtl_gfx11_ext_emit_indirect_draw(&ib, &d, &ndw) == NVMTL_GFX11_EXT_OK && ndw == 17u,
          "re-emit indexed UINT16 base 17 dw");
    uint32_t t[32];
    memcpy(t, buf, 17u * sizeof(uint32_t));

    /* VGT_INDEX_TYPE packet must use SET_UCONFIG_REG_INDEX (0x7A), not plain SET_UCONFIG_REG (0x79). */
    t[0] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u);
    t[1] = NVMTL_GFX11_UCFG_IDX(NVMTL_EXT_R_03090C_VGT_INDEX_TYPE);
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 17u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper VGT_INDEX_TYPE via plain SET_UCONFIG_REG rejected");
    memcpy(t, buf, 17u * sizeof(uint32_t));

    t[1] = NVMTL_GFX11_UCFG_IDX(NVMTL_EXT_R_03090C_VGT_INDEX_TYPE) | (1u << 28); /* wrong idx_sel */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 17u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper VGT_INDEX_TYPE idx=1 rejected");
    memcpy(t, buf, 17u * sizeof(uint32_t));

    t[2] = NVMTL_EXT_V_03090C_VGT_INDEX_8; /* UINT8 unsupported */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 17u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper VGT_INDEX_TYPE UINT8 rejected");
    memcpy(t, buf, 17u * sizeof(uint32_t));

    t[4] |= 1u; /* INDEX_BASE reserved bit0 */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 17u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper INDEX_BASE reserved bit0 rejected");
    memcpy(t, buf, 17u * sizeof(uint32_t));

    t[5] = 0x00010000u; /* INDEX_BASE non-canonical */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 17u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper INDEX_BASE non-canonical VA rejected");
    memcpy(t, buf, 17u * sizeof(uint32_t));

    t[7] = 0u; /* INDEX_BUFFER_SIZE zero */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 17u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper INDEX_BUFFER_SIZE 0 rejected");
    memcpy(t, buf, 17u * sizeof(uint32_t));

    t[16] = NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX; /* wrong initiator for indexed */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(t, 17u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper DRAW_INDEX_INDIRECT initiator AUTO_INDEX rejected");
    memcpy(t, buf, 17u * sizeof(uint32_t));

    /* Missing prerequisite packets by slicing. */
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf + 3u, 14u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "indexed draw without VGT_INDEX_TYPE rejected");
    {
        uint32_t sub[17];
        /* [0..2] VGT_INDEX_TYPE, then [8..16] SET_BASE + DRAW_INDEX_INDIRECT (no INDEX_BASE/SIZE). */
        memcpy(sub, buf, 3u * sizeof(uint32_t));
        memcpy(sub + 3u, buf + 8u, 9u * sizeof(uint32_t));
        CHECK(nvmtl_gfx11_ext_validate_indirect_ib(sub, 12u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "indexed draw without INDEX_BASE rejected");
        /* [0..5] VGT_INDEX_TYPE + INDEX_BASE, then [8..16] SET_BASE + DRAW_INDEX_INDIRECT (no SIZE). */
        memcpy(sub, buf, 6u * sizeof(uint32_t));
        memcpy(sub + 6u, buf + 8u, 9u * sizeof(uint32_t));
        CHECK(nvmtl_gfx11_ext_validate_indirect_ib(sub, 15u, NULL, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "indexed draw without INDEX_BUFFER_SIZE rejected");
    }

    /* Desc mismatch checks. */
    d = indirect_base_desc();
    d.index_type = NVMTL_GFX11_INDEX_UINT16;
    d.stride_bytes = 20u;
    d.index_buffer_va = T_IBO_VA;
    d.index_buffer_size = 2048ull;
    nvmtl_gfx11_ext_indirect_desc d2 = d;
    d2.index_buffer_va = T_IBO_VA + 0x1000ull;
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 17u, &d2, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate indexed IBO VA mismatch vs desc rejected");
    d2 = d;
    d2.index_type = NVMTL_GFX11_INDEX_UINT32;
    d2.index_buffer_size = 4096ull;
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 17u, &d2, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate indexed index-type mismatch vs desc rejected");
    d2 = d;
    d2.vs_user_data_slot = 1u;
    CHECK(nvmtl_gfx11_ext_validate_indirect_ib(buf, 17u, &d2, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate indexed user data slot mismatch vs desc rejected");
}

/* ================================================================================================================ */
/* Section 5: Combined full-pipeline validate_draw_ib integration + tamper                                          */
/* ================================================================================================================ */

typedef struct {
    uint32_t buf[4096];
    nvmtl_gfx11_ib ib;
    size_t draw_end; /* ndw immediately after DRAW_INDEX_INDIRECT */
} combined_fixture;

static int emit_prim_topology_ucfg(nvmtl_gfx11_ib *ib)
{
    if (ib->ndw + 6u > ib->cap_dw)
        return 0;
    ib->buf[ib->ndw++] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u);
    ib->buf[ib->ndw++] = NVMTL_GFX11_UCFG_IDX(NVMTL_R_030908_VGT_PRIMITIVE_TYPE) | (1u << 28);
    ib->buf[ib->ndw++] = NVMTL_EXT_V_008958_DI_PT_TRILIST;
    ib->buf[ib->ndw++] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u);
    ib->buf[ib->ndw++] = NVMTL_GFX11_UCFG_IDX(NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE);
    ib->buf[ib->ndw++] = NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_V_030998_TRISTRIP);
    return 1;
}

static int build_combined_fixture(combined_fixture *cf,
                                  int with_ngg, int with_ps, int with_offsets,
                                  int with_flush, int with_present,
                                  nvmtl_gfx11_ext_indirect_desc *id_out)
{
    memset(cf, 0, sizeof(*cf));
    nvmtl_gfx11_ib_init(&cf->ib, cf->buf, 4096u);
    nvmtl_gfx11_ib *ib = &cf->ib;

    nvmtl_gfx11_ext_rt_desc rt;
    memset(&rt, 0, sizeof(rt));
    rt.gpu_va = T_HIGH_RT_VA; /* exercise 48-bit high canonical VA through CB base encoding */
    rt.width = 128u;
    rt.height = 64u;
    rt.pitch_bytes = 128u * 8u;
    rt.format = NVMTL_GFX11_FMT_RGBA16_FLOAT;
    rt.sample_count = 4u;
    rt.write_mask = 0u;

    if (nvmtl_gfx11_ext_rt_validate(&rt) != NVMTL_GFX11_EXT_OK) return 0;
    if (nvmtl_gfx11_emit_preamble(ib) != NVMTL_GFX11_RENDER_OK) return 0;
    if (nvmtl_gfx11_emit_viewport_scissor(ib, rt.width, rt.height) != NVMTL_GFX11_RENDER_OK) return 0;
    if (nvmtl_gfx11_ext_emit_cb0(ib, &rt, NVMTL_GFX11_BLEND_PREMUL_SRCOVER,
                                 NVMTL_V_028714_SPI_SHADER_FP16_ABGR, NULL) != NVMTL_GFX11_EXT_OK) return 0;

    nvmtl_gfx11_ext_msaa_state ms;
    if (nvmtl_gfx11_ext_encode_msaa_state_for_rt(&rt, NULL, &ms) != NVMTL_GFX11_EXT_OK) return 0;
    if (nvmtl_gfx11_ext_emit_msaa_state(ib, &ms) != NVMTL_GFX11_EXT_OK) return 0;
    if (nvmtl_gfx11_ext_emit_num_instances(ib, 1u, NULL) != NVMTL_GFX11_EXT_OK) return 0;

    if (with_ngg) {
        nvmtl_gfx11_ref_shader vsref;
        nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vsref);
        nvmtl_gfx11_shader_binding vs;
        memset(&vs, 0, sizeof(vs));
        vs.gpu_va = T_VS_ISA_VA;
        vs.rsrc1 = vsref.rsrc1;
        vs.rsrc2 = vsref.rsrc2;
        vs.rsrc3 = vsref.rsrc3;
        vs.rsrc4 = vsref.rsrc4;
        vs.user_data_count = 0u; /* keep GS_0/GS_1 free for baseVertex/baseInstance pair */
        if (nvmtl_gfx11_emit_ngg_vs(ib, &vs) != NVMTL_GFX11_RENDER_OK) return 0;
    }
    if (with_ps) {
        nvmtl_gfx11_ref_shader psref;
        nvmtl_gfx11_get_ref_solid_ps(&psref);
        nvmtl_gfx11_shader_binding ps;
        memset(&ps, 0, sizeof(ps));
        ps.gpu_va = T_PS_ISA_VA;
        ps.rsrc1 = psref.rsrc1;
        ps.rsrc2 = psref.rsrc2;
        ps.rsrc3 = psref.rsrc3;
        ps.rsrc4 = psref.rsrc4;
        ps.user_data[0] = 0x3F800000u;
        ps.user_data[1] = 0x00000000u;
        ps.user_data[2] = 0x00000000u;
        ps.user_data[3] = 0x3F800000u;
        ps.user_data_count = 4u;
        if (nvmtl_gfx11_emit_ps(ib, &ps, psref.spi_ps_input_ena, psref.spi_ps_input_addr,
                                NVMTL_V_028714_SPI_SHADER_FP16_ABGR) != NVMTL_GFX11_RENDER_OK) return 0;
    }

    if (with_offsets) {
        if (nvmtl_gfx11_ext_emit_draw_offsets(ib, 0x1111u, 0x2222u, 0u, NULL) != NVMTL_GFX11_EXT_OK) return 0;
    }
    if (!emit_prim_topology_ucfg(ib)) return 0;

    nvmtl_gfx11_ext_indirect_desc id;
    memset(&id, 0, sizeof(id));
    id.buffer_va = T_ARG_VA;
    id.buffer_size = 4096ull;
    id.offset_bytes = 0u;
    id.stride_bytes = 20u;
    id.draw_count = 2u;
    id.index_type = NVMTL_GFX11_INDEX_UINT16;
    id.vs_user_data_slot = 0u;
    id.index_buffer_va = T_IBO_VA;
    id.index_buffer_size = 2048ull;
    if (nvmtl_gfx11_ext_emit_indirect_draw(ib, &id, NULL) != NVMTL_GFX11_EXT_OK) return 0;
    cf->draw_end = ib->ndw;
    if (id_out) *id_out = id;

    if (with_flush) {
        if (nvmtl_gfx11_emit_cb_flush(ib) != NVMTL_GFX11_RENDER_OK) return 0;
    }
    if (with_present) {
        if (nvmtl_present_emit_flush_epilogue(ib, T_FENCE_VA, T_FENCE_SEQ, 0, NULL, NULL) != NVMTL_PRESENT_OK)
            return 0;
    }
    return 1;
}

static void test_combined_validate_draw_ib(void)
{
    combined_fixture cf;
    nvmtl_gfx11_ext_indirect_desc id;
    nvmtl_gfx11_ext_draw_validate_info vi;

    CHECK(build_combined_fixture(&cf, 1, 1, 1, 1, 1, &id) == 1, "build combined full-pipeline IB");
    CHECK(cf.draw_end > 0u && cf.ib.ndw > cf.draw_end, "combined IB draw_end within length");

    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_validate_draw_ib(cf.buf, cf.ib.ndw, &vi);
    CHECK(st == NVMTL_GFX11_EXT_OK, "combined full-pipeline validate_draw_ib OK");
    CHECK(vi.error_reason == NULL && vi.first_bad_dw == 0u, "combined validation info clean");
    CHECK(vi.draw_count == 2u && vi.indirect_draw_count == 2u && vi.direct_draw_count == 0u &&
          vi.draw_index2_count == 0u, "combined draw counts");
    CHECK(vi.num_instances_count == 1u && vi.last_num_instances == 1u, "combined NUM_INSTANCES(1)");
    CHECK(vi.indirect_data_offset == 20u && vi.indirect_vtx_loc == 0x8Cu && vi.indirect_inst_loc == 0x8Du &&
          vi.indirect_initiator == NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA, "combined indirect draw decoded");
    CHECK(vi.saw_set_base == 1 && vi.last_base_index == 1u && vi.direct_base_va == id.buffer_va,
          "combined SET_BASE decoded");
    CHECK(vi.saw_vgt_index_type == 1 && vi.last_vgt_index_type == NVMTL_EXT_V_03090C_VGT_INDEX_16,
          "combined VGT_INDEX_TYPE UINT16");
    CHECK(vi.saw_index_base == 1 && vi.index_base_va == id.index_buffer_va &&
          vi.saw_index_buffer_size == 1 && vi.index_buffer_size == 1024u, "combined IBO state");
    CHECK(vi.last_ge_indx_offset == 0x1111u && vi.last_instance_base_id == 0x2222u &&
          vi.last_gs_user_data0 == 0x1111u && vi.last_gs_user_data1 == 0x2222u,
          "combined baseVertex/baseInstance offsets + GS SGPR pair");
    CHECK(vi.last_prim_type == NVMTL_EXT_V_008958_DI_PT_TRILIST &&
          vi.last_out_prim_type == NVMTL_V_030998_TRISTRIP, "combined primitive topology");
    CHECK(vi.saw_cb0 == 1 && vi.last_cb_color0_info == 0x0006070Cu &&
          vi.last_cb_color0_attrib == 2u && vi.last_cb_color0_attrib3 == 0x01000001u,
          "combined RGBA16F 4x CB0 state");
    CHECK(vi.saw_msaa_4x == 1 && vi.sample_count == 4u &&
          vi.last_pa_sc_aa_config == 0x2020C002u && vi.last_pa_sc_mode_cntl_0 == 0x23u &&
          vi.last_db_eqaa == 0x00132202u && vi.last_db_alpha_to_mask == 0x00018700u,
          "combined 4x MSAA state");
    CHECK(vi.last_sample_locs_x0y0 == 0x622AE6AEu && vi.last_sample_locs_x1y1 == 0x622AE6AEu &&
          vi.last_centroid_priority_0 == 0x32103210u, "combined 4x sample pattern");
    CHECK(vi.last_db_z_info == 8u && vi.last_db_stencil_info == 0u, "combined 4x null DS parity");
    CHECK(vi.pws_release_count == 2u && vi.pws_acquire_count == 2u && vi.eop_fence_count == 1u,
          "combined dual PWS flush + single 64-bit EOP fence");
    CHECK(vi.saw_pws_release == 1 && vi.saw_pws_acquire == 1 && vi.saw_pws_gl2_wb == 1 &&
          vi.saw_eop_fence == 1, "combined flush flags");
    CHECK(vi.last_fence_va == T_FENCE_VA && vi.last_fence_seq == T_FENCE_SEQ, "combined Present fence witness");
    CHECK(vi.saw_vgt_flush == 1 && vi.saw_cb_meta_flush == 1 && vi.saw_ts_flush == 1, "combined Present events");
    CHECK(vi.saw_legacy_vs == 0, "combined no legacy VS register writes");

    /* Without present epilogue: single PWS flush from render.c is still accepted (legacy shape). */
    CHECK(build_combined_fixture(&cf, 1, 1, 1, 1, 0, NULL) == 1, "build combined IB without Present epilogue");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(cf.buf, cf.ib.ndw, &vi) == NVMTL_GFX11_EXT_OK &&
          vi.pws_release_count == 1u && vi.saw_eop_fence == 0,
          "combined without Present validates (legacy PWS release shape)");

    /* Backward compatibility: classic render.c G0 1x BGRA8 auto-draw IB validates with ext walker. */
    uint32_t bbuf[2048];
    nvmtl_gfx11_ib bib;
    nvmtl_gfx11_ib_init(&bib, bbuf, 2048u);
    nvmtl_gfx11_rt_desc g0rt;
    memset(&g0rt, 0, sizeof(g0rt));
    g0rt.gpu_va = T_RT_VA;
    g0rt.width = 128u;
    g0rt.height = 64u;
    g0rt.pitch_bytes = 128u * 4u;
    g0rt.format = NVMTL_GFX11_RT_BGRA8_UNORM;
    const float rgba[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    nvmtl_gfx11_render_draw_desc dd;
    CHECK(nvmtl_gfx11_init_solid_fullscreen_draw(&dd, &g0rt, NVMTL_GFX11_BLEND_OPAQUE,
                                                  T_VS_ISA_VA, T_PS_ISA_VA, rgba) == NVMTL_GFX11_RENDER_OK,
          "init classic G0 solid draw desc");
    CHECK(nvmtl_gfx11_encode_render_ib(&bib, &dd) == NVMTL_GFX11_RENDER_OK, "encode classic G0 render IB");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(bbuf, bib.ndw, &vi) == NVMTL_GFX11_EXT_OK,
          "classic G0 IB validates under ext walker");
    CHECK(vi.sample_count == 1u && vi.saw_msaa_4x == 0 && vi.draw_count == 1u &&
          vi.direct_draw_count == 1u && vi.direct_vertex_count == 3u &&
          vi.last_num_instances == 1u && vi.last_cb_color0_info == 0x0002880Au &&
          vi.saw_pws_release == 1 && vi.saw_pws_acquire == 1 && vi.saw_eop_fence == 0,
          "classic G0 validation decoded fields");

    CHECK(nvmtl_gfx11_ext_validate_draw_ib(NULL, 10u, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate_draw_ib NULL rejected");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(bbuf, 0u, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "validate_draw_ib empty rejected");
}

static void test_combined_tamper(void)
{
    combined_fixture cf;
    nvmtl_gfx11_ext_indirect_desc id;
    nvmtl_gfx11_ext_draw_validate_info vi;
    CHECK(build_combined_fixture(&cf, 1, 1, 1, 1, 1, &id) == 1, "rebuild combined fixture for tamper");
    const size_t base_n = cf.ib.ndw;
    uint32_t copy[4096 + 32];

    /* 1. Compute/MEC packet opcodes & reserved header bits. */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t n = base_n;
    CHECK(append_word(copy, 4128u, &n, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DISPATCH_DIRECT, 1u)) &&
          append_word(copy, 4128u, &n, 0u), "append DISPATCH_DIRECT");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE &&
          vi.error_reason != NULL, "tamper DISPATCH_DIRECT rejected");
    CHECK(vi.first_bad_dw == (uint32_t)base_n, "DISPATCH_DIRECT bad dw points at appended packet");

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    n = base_n;
    CHECK(append_word(copy, 4128u, &n, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DISPATCH_INDIRECT, 1u)) &&
          append_word(copy, 4128u, &n, 0u), "append DISPATCH_INDIRECT");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper DISPATCH_INDIRECT rejected");

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    n = base_n;
    CHECK(append_word(copy, 4128u, &n, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG_INDEX, 1u)) &&
          append_word(copy, 4128u, &n, 0u), "append SET_SH_REG_INDEX");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper SET_SH_REG_INDEX rejected");

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    n = base_n;
    CHECK(append_word(copy, 4128u, &n, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_CLEAR_STATE, 1u)) &&
          append_word(copy, 4128u, &n, 0u), "append CLEAR_STATE");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper CLEAR_STATE rejected");

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    copy[0] |= NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE;
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE &&
          vi.first_bad_dw == 0u, "tamper compute shader_type header bit rejected");

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    copy[0] = 0u; /* non-Type3 */
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper non-Type3 packet rejected");

    /* 2. Legacy HW VS SH register and GS user data > 16 SGPRs. */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    n = base_n;
    CHECK(append_word(copy, 4128u, &n, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 2u)) &&
          append_word(copy, 4128u, &n, NVMTL_GFX11_SH_IDX(NVMTL_R_00B120_SPI_SHADER_PGM_LO_VS_FORBIDDEN)) &&
          append_word(copy, 4128u, &n, 0u), "append legacy VS SH write");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE &&
          vi.saw_legacy_vs == 1, "tamper legacy VS 0xB120 rejected and flagged");

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    n = base_n;
    CHECK(append_word(copy, 4128u, &n, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 2u)) &&
          append_word(copy, 4128u, &n, NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 16u * 4u)) &&
          append_word(copy, 4128u, &n, 0u), "append GS user data slot 16");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper GS user data > 16 SGPRs rejected");

    /* 3. Legacy GFX6-8 PKT3_INDEX_TYPE opcode. */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    n = base_n;
    CHECK(append_word(copy, 4128u, &n, NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_INDEX_TYPE_LEGACY, 2u)) &&
          append_word(copy, 4128u, &n, 0u) && append_word(copy, 4128u, &n, 0u), "append legacy INDEX_TYPE");
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "tamper legacy INDEX_TYPE 0x2A rejected");

    /* 4. Merged PWS RELEASE_MEM + fence (w2 non-zero) and invalid PWS release w1. */
    uint32_t w1 = 0u;
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t rel1 = ib_find_release_pos(copy, base_n, 1, 0u, &w1);
    CHECK(rel1 != SIZE_MAX && w1 == 0x8070352Du, "first PWS release is render.c legacy shape 0x8070352D");
    if (rel1 != SIZE_MAX) {
        size_t rel2 = ib_find_release_pos(copy, base_n, 1, rel1 + 8u, &w1);
        CHECK(rel2 != SIZE_MAX && w1 == 0x8070F52Du, "second PWS release is Present full shape 0x8070F52D");
        copy[rel1 + 2u] = 0x11223344u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper merged PWS release w2 rejected");
        copy[rel1 + 2u] = 0u;
        if (rel2 != SIZE_MAX) {
            copy[rel2 + 1u] &= ~NVMTL_GFX11_S_491_GL2_WB(1u);
            CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
                  "tamper Present PWS release without GL2_WB rejected");
            copy[rel2 + 1u] = 0x8070F52Du;
        }
    }

    /* 5. ACQUIRE_MEM GCR_CNTL / word1 tamper on the Present acquire (second acquire). */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t acq1 = ib_find_acquire_pos(copy, base_n, 0u);
    size_t acq2 = (acq1 != SIZE_MAX) ? ib_find_acquire_pos(copy, base_n, acq1 + 8u) : SIZE_MAX;
    CHECK(acq2 != SIZE_MAX && copy[acq2 + 7u] == 0x00018000u, "located Present ACQUIRE_MEM with GL2_WB");
    if (acq2 != SIZE_MAX) {
        copy[acq2 + 7u] = 0x00001234u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper ACQUIRE_MEM GCR_CNTL rejected");
        copy[acq2 + 7u] = 0x00018000u;
        copy[acq2 + 1u] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper ACQUIRE_MEM word1 rejected");
    }

    /* 6. 64-bit EOP fence tamper: merge PWS bit, DATA_SEL, unaligned VA. */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t fpos = ib_find_release_pos(copy, base_n, 0, 0u, &w1);
    CHECK(fpos != SIZE_MAX && w1 == 0x00000528u && copy[fpos + 2u] == 0x40000000u, "located 64-bit EOP fence packet");
    if (fpos != SIZE_MAX) {
        copy[fpos + 1u] |= NVMTL_GFX11_S_491_PWS_ENABLE(1u);
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper EOP fence merged with PWS rejected");
        copy[fpos + 1u] = 0x00000528u;
        copy[fpos + 2u] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper EOP fence DATA_SEL=0 rejected");
        copy[fpos + 2u] = 0x40000000u;
        copy[fpos + 3u] = 4u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper EOP fence misaligned VA rejected");
        copy[fpos + 3u] = (uint32_t)(T_FENCE_VA & 0xFFFFFFFFull);
    }

    /* 7. NUM_INSTANCES 0 / 2 in IB, indirect data offset alignment, initiator, indices. */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t nipos = ib_find_packet_by_op(copy, base_n, NVMTL_GFX11_PKT3_NUM_INSTANCES, 0u);
    CHECK(nipos != SIZE_MAX, "located NUM_INSTANCES in combined IB");
    if (nipos != SIZE_MAX) {
        copy[nipos + 1u] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper combined NUM_INSTANCES 0 rejected");
        copy[nipos + 1u] = 2u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_OK &&
              vi.last_num_instances == 2u, "combined NUM_INSTANCES 2 accepted");
        copy[nipos + 1u] = 1u;
    }

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t dipos = ib_find_packet_by_op(copy, base_n, NVMTL_EXT_PKT3_DRAW_INDEX_INDIRECT, 0u);
    CHECK(dipos != SIZE_MAX, "located DRAW_INDEX_INDIRECT in combined IB");
    if (dipos != SIZE_MAX) {
        /* DRAW_INDEX_INDIRECT layout: hdr, data_offset (+1), vtx_loc (+2), inst_loc (+3), initiator (+4). */
        copy[dipos + 4u] = NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper combined indirect initiator rejected");
        copy[dipos + 4u] = NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA;
        copy[dipos + 1u] |= 1u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper combined indirect unaligned data_offset rejected");
        copy[dipos + 1u] &= ~1u;
        copy[dipos + 2u] = 0x8Bu;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "tamper combined indirect GS loc below range rejected");
        copy[dipos + 2u] = 0x8Cu;
    }

    /* 8. Missing GS SGPR pair for indirect (build without draw_offsets). */
    {
        combined_fixture cf2;
        CHECK(build_combined_fixture(&cf2, 1, 1, 0, 1, 1, NULL) == 1, "build combined IB without draw offsets");
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(cf2.buf, cf2.ib.ndw, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE &&
              vi.error_reason != NULL, "indirect draw without GS SGPR pair rejected");
    }

    /* 9. Missing NGG-VS / PS state. */
    {
        combined_fixture cf2;
        CHECK(build_combined_fixture(&cf2, 0, 1, 1, 1, 1, NULL) == 1, "build combined IB without NGG-VS");
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(cf2.buf, cf2.ib.ndw, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined IB missing NGG-VS rejected");
        CHECK(build_combined_fixture(&cf2, 1, 0, 1, 1, 1, NULL) == 1, "build combined IB without PS");
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(cf2.buf, cf2.ib.ndw, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined IB missing PS rejected");
    }

    /* 10. Missing post-draw PWS flush (truncate at draw end). */
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(cf.buf, cf.draw_end, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "combined IB without post-draw flush rejected");

    /* 11. Sample-count mismatch: 4x CB attrib with 1x DB_Z_INFO, stale locs, wrong 4x pattern. */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t zpos = ib_find_ctx_reg_last_pos(copy, base_n, NVMTL_R_028040_DB_Z_INFO);
    CHECK(zpos != SIZE_MAX, "located DB_Z_INFO in combined IB");
    if (zpos != SIZE_MAX) {
        copy[zpos] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined 4x CB + 1x DB_Z_INFO parity mismatch rejected");
        copy[zpos] = 8u;
    }

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t locpos = ib_find_ctx_reg_last_pos(copy, base_n, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0);
    CHECK(locpos != SIZE_MAX, "located sample locs in combined IB");
    if (locpos != SIZE_MAX) {
        copy[locpos] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined 4x sample locs zeroed rejected");
        copy[locpos] = 0x622AE6AEu;
    }

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t aa_pos = ib_find_ctx_reg_last_pos(copy, base_n, NVMTL_R_028BE0_PA_SC_AA_CONFIG);
    CHECK(aa_pos != SIZE_MAX, "located AA_CONFIG in combined IB");
    if (aa_pos != SIZE_MAX) {
        copy[aa_pos] = 0u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined 4x CB with AA_CONFIG 0 rejected");
        copy[aa_pos] = 0x2020C002u;
    }

    /* 12. CB0 format unsupported / DCC non-zero / ATTRIB3 wrong. */
    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t infopos = ib_find_ctx_reg_last_pos(copy, base_n, NVMTL_R_028C70_CB_COLOR0_INFO);
    CHECK(infopos != SIZE_MAX, "located CB0 info in combined IB");
    if (infopos != SIZE_MAX) {
        copy[infopos] = 0x00000000u; /* FORMAT=0 unsupported */
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined unsupported CB0 format rejected");
        copy[infopos] = 0x0006070Cu;
    }

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t dccpos = ib_find_ctx_reg_last_pos(copy, base_n, NVMTL_R_028C94_CB_COLOR0_DCC_BASE);
    CHECK(dccpos != SIZE_MAX, "located CB0 DCC base in combined IB");
    if (dccpos != SIZE_MAX) {
        copy[dccpos] = 0x1000u;
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined non-zero DCC base rejected");
        copy[dccpos] = 0u;
    }

    memcpy(copy, cf.buf, base_n * sizeof(uint32_t));
    size_t a3pos = ib_find_ctx_reg_last_pos(copy, base_n, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3);
    CHECK(a3pos != SIZE_MAX, "located CB0 ATTRIB3 in combined IB");
    if (a3pos != SIZE_MAX) {
        copy[a3pos] = 0x01000002u; /* wrong SW_MODE */
        CHECK(nvmtl_gfx11_ext_validate_draw_ib(copy, base_n, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
              "combined wrong CB0 ATTRIB3 rejected");
        copy[a3pos] = 0x01000001u;
    }

    /* 13. Truncated combined IB. */
    CHECK(nvmtl_gfx11_ext_validate_draw_ib(cf.buf, cf.ib.ndw - 1u, &vi) == NVMTL_GFX11_EXT_ERR_VALIDATE,
          "combined truncated IB rejected");
}

/* ---- Main -------------------------------------------------------------------------------------------------------- */


/* ---- Wave 7C / P10-3b (Item 206): Native Present Gate & Fence-Sync Glue Tests --------------------------------- */

typedef struct {
    int wait_calls;
    int present_calls;
    int order[4];
    int fail_wait;
} present_mock_ops;

static int present_mock_wait(void *ctx, uint64_t fence_seq)
{
    present_mock_ops *m = (present_mock_ops *)ctx;
    (void)fence_seq;
    m->wait_calls++;
    m->order[m->wait_calls + m->present_calls - 1] = 1; /* wait */
    return m->fail_wait ? -1 : 0;
}

static void present_mock_present(void *ctx)
{
    present_mock_ops *m = (present_mock_ops *)ctx;
    m->present_calls++;
    m->order[m->wait_calls + m->present_calls - 1] = 2; /* present */
}

static void test_present_native_gate_and_execute(void)
{
    nvmtl_present_desc d = present_base_desc();
    nvmtl_present_tracker tr;
    nvmtl_present_native_result res;
    nvmtl_present_native_stats st;
    char buf[512];

    /* 1. Gate default OFF: prepare/execute fall back cleanly to RADV with GATE_OFF telemetry. */
    nvmtl_present_gate_configure(NULL, 1);
    CHECK(nvmtl_present_gate_parse_env("1") == 1 && nvmtl_present_gate_parse_env("0") == 0 &&
          nvmtl_present_gate_parse_env("yes") == 0 && nvmtl_present_gate_parse_env(NULL) == 0,
          "present gate parser accepts exact 1 only");
    uint32_t rej = NVMTL_PRESENT_REJECT_NONE;
    CHECK(nvmtl_present_native_prepare(&d, &rej) == 0 && rej == NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF,
          "present gate OFF => RADV fallback");
    present_mock_ops mo;
    memset(&mo, 0, sizeof mo);
    nvmtl_present_native_ops ops;
    memset(&ops, 0, sizeof ops);
    ops.wait_native_fence = present_mock_wait;
    ops.present_drawable = present_mock_present;
    ops.ctx = &mo;
    nvmtl_present_tracker_init(&tr);
    CHECK(nvmtl_present_native_execute(&tr, &d, T_FENCE_VA, 7ull, 0, &ops, &res) == NVMTL_PRESENT_OK &&
          res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF &&
          mo.wait_calls == 0 && mo.present_calls == 0 && tr.state == NVMTL_PRESENT_STATE_IDLE,
          "present gate OFF executes zero native work and leaves tracker IDLE");

    /* 2. Gate ON: invalid descriptor / tiled drawable fall back cleanly. */
    nvmtl_present_gate_configure("1", 0);
    nvmtl_present_desc bad = d;
    bad.width = 0u;
    CHECK(nvmtl_present_native_prepare(&bad, &rej) == 0 &&
          (rej & NVMTL_PRESENT_REJECT_BAD_DIMENSIONS) != 0u,
          "gate ON + invalid descriptor falls back to RADV");
    bad = d;
    bad.tiling = (uint32_t)NVMTL_PRESENT_TILING_COMPRESSED;
    CHECK(nvmtl_present_native_prepare(&bad, &rej) == 0 &&
          rej == NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING,
          "gate ON + non-linear tiling falls back to RADV");
    CHECK(nvmtl_present_native_prepare(NULL, &rej) == 0 && rej == NVMTL_PRESENT_REJECT_BAD_ARG,
          "gate ON + null descriptor falls back to RADV");

    /* 3. Gate ON + valid linear IOSurface: epilogue emitted, native fence waited, then present. */
    nvmtl_present_gate_configure("1", 0);
    nvmtl_present_tracker_init(&tr);
    memset(&mo, 0, sizeof mo);
    const nvmtl_present_status est = nvmtl_present_native_execute(&tr, &d, T_FENCE_VA, 77ull, 0, &ops, &res);
    CHECK(est == NVMTL_PRESENT_OK && res.native_used == 1 && res.reject_mask == NVMTL_PRESENT_REJECT_NONE,
          "native present execute succeeds with valid linear drawable");
    CHECK(res.fence_va == T_FENCE_VA && res.fence_seq == 77ull,
          "native present result carries fence witness");
    CHECK(res.epilogue_dw == NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY &&
          res.epilogue.saw_pws_release && res.epilogue.saw_pws_acquire && res.epilogue.saw_eop_fence,
          "native present emits validated flush epilogue with EOP fence");
    CHECK(mo.wait_calls == 1 && mo.present_calls == 1 &&
          mo.order[0] == 1 && mo.order[1] == 2,
          "native present waits for GPU fence BEFORE presenting");
    CHECK(tr.state == NVMTL_PRESENT_STATE_RETIRED && tr.present_count == 1ull,
          "present tracker retires after native present");
    nvmtl_present_native_stats_get(&st);
    CHECK(st.attempts >= 1ull && st.native_presents == 1ull,
          "native present success telemetry");
    const size_t n = nvmtl_present_native_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf && strstr(buf, "present_native_ok=1") != NULL &&
          strstr(buf, "present_gate_off=") != NULL, "native present format_stats");

    /* 4. Missing/invalid fence VA fails closed (no wait, no present, RADV fallback). */
    nvmtl_present_tracker_init(&tr);
    memset(&mo, 0, sizeof mo);
    CHECK(nvmtl_present_native_execute(&tr, &d, 0ull, 1ull, 0, &ops, &res) == NVMTL_PRESENT_ERR_DESC &&
          res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_MISSING_FENCE &&
          mo.wait_calls == 0 && mo.present_calls == 0,
          "missing fence VA fails closed before any wait/present");
    CHECK(nvmtl_present_native_execute(&tr, &d, T_FENCE_VA + 4ull, 1ull, 0, &ops, &res) == NVMTL_PRESENT_ERR_DESC &&
          res.native_used == 0, "misaligned fence VA fails closed");

    /* 5. Native fence wait failure fails closed without presenting. */
    nvmtl_present_tracker_init(&tr);
    memset(&mo, 0, sizeof mo);
    mo.fail_wait = 1;
    CHECK(nvmtl_present_native_execute(&tr, &d, T_FENCE_VA, 9ull, 1, &ops, &res) == NVMTL_PRESENT_ERR_STATE &&
          res.native_used == 0 && mo.wait_calls == 1 && mo.present_calls == 0 &&
          tr.state == NVMTL_PRESENT_STATE_FLUSHED,
          "native fence wait failure fails closed with zero present");
    nvmtl_present_native_stats_get(&st);
    CHECK(st.fence_wait_failed == 1ull && st.bad_fence >= 1ull && st.invalid_desc >= 2ull &&
          st.non_linear >= 1ull && st.gate_off >= 1ull, "native present failure telemetry");

    /* 6. Deep-path epilogue lowering: 4x MSAA present still uses the same fence split. */
    nvmtl_present_gate_configure("1", 1);
    nvmtl_present_tracker_init(&tr);
    memset(&mo, 0, sizeof mo);
    CHECK(nvmtl_present_native_execute(&tr, &d, T_FENCE_VA, 11ull, 1, &ops, &res) == NVMTL_PRESENT_OK &&
          res.native_used == 1 && res.epilogue_dw == NVMTL_PRESENT_EPILOGUE_DW_DEPTH_ACTIVE,
          "depth-active native present epilogue validated");
    nvmtl_present_gate_configure(NULL, 1);
}

int main(void)
{
    test_present_format_and_names();
    test_present_desc_validation();
    test_present_epilogue();
    test_present_tracker();
    test_present_native_gate_and_execute();

    test_ext_formats_and_sx();
    test_ext_rt_and_cb0();

    test_msaa_state_and_emit();
    test_resolve();

    test_num_instances_and_offsets();
    test_indirect_nonindexed();
    test_indirect_indexed();

    test_combined_validate_draw_ib();
    test_combined_tamper();

    printf("test_native_render_ext: %d passed, %d failed (assertions=%d)\n",
           g_pass, g_fail, g_pass + g_fail);
    return g_fail == 0 ? 0 : 1;
}
