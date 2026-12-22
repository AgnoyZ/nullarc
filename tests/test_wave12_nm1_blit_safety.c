/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_wave12_nm1_blit_safety.c - Offline hardware-safety contract for the W12-NM1
 * VMID-B bus TAKEOVER hang fix (Item 239).
 *
 * Default (production) mode must NEVER emit SET_SH_REG / DISPATCH_DIRECT from the
 * blit engine: the 16-dword compute-blit plan has no verified blit shader ISA and no
 * COMPUTE_PGM_LO/HI/RSRC/RESOURCE_LIMITS/TMPRING setup, so submitting it wedged the
 * Radeon 780M MEC on the first Wave 11B Gate 4b TAKEOVER run. This suite verifies:
 *   - the probe's padded 16x16 RGBA8 (pitch 256, buffer bpr 256) b2t/t2b/t2t geometry
 *     runs as row-wise PKT3_DMA_DATA + EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM(0xC381);
 *   - every emitted IB passes nvmtl_nblit_verify_ib_safe();
 *   - unaligned fill, generateMipmaps, tiled/compressed/cross-format texture ops fail
 *     closed with NVMTL_NBLIT_ERR_UNSUPPORTED_OP and leave the IB untouched;
 *   - the verified row/chunk addresses, bytes and RAW_WAIT flags are exact;
 *   - the offline descriptor planner remains opt-in only (allow_unverified_compute_plan=1)
 *     and its IB is rejected by the hardware-safe verifier.
 *
 * Strictly offline: CPU only, zero GPU submissions, zero IOKit/Metal/Vulkan calls.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_blit.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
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

#define BUF_VA    0x0000000100010000ull
#define BUF2_VA   0x0000000100020000ull
#define TEX_VA    0x0000000100030000ull
#define TEX2_VA   0x0000000100040000ull
#define TEX_TILED 0x0000000100050000ull

static nvmtl_native_blit_buffer mk_buf(uint64_t va, uint64_t size)
{
    nvmtl_native_blit_buffer b;
    b.gpu_va = va;
    b.size_bytes = size;
    return b;
}

static nvmtl_native_blit_texture mk_tex(uint64_t va, uint64_t size, uint32_t w, uint32_t h,
                                        uint32_t bpr, nvmtl_native_blit_format fmt, uint32_t mips)
{
    nvmtl_native_blit_texture t;
    memset(&t, 0, sizeof t);
    t.gpu_va = va;
    t.size_bytes = size;
    t.width = w;
    t.height = h;
    t.depth = 1u;
    t.array_length = 1u;
    t.mip_levels = mips;
    t.sample_count = 1u;
    t.sw_mode = NVMTL_NBLIT_SW_MODE_LINEAR;
    t.bytes_per_row = bpr;
    t.format = fmt;
    t.type = NVMTL_NBLIT_TEX_TYPE_2D;
    return t;
}

/* Walk a Type-3 PM4 stream; returns total packets, fills counts for DMA / EVENT_WRITE /
 * ACQUIRE_MEM / forbidden compute ops, and optionally returns the first forbidden op. */
typedef struct {
    uint32_t packets;
    uint32_t dma_packets;
    uint32_t fill_dma_packets;
    uint32_t copy_dma_packets;
    uint32_t event_write_packets;
    uint32_t acquire_mem_packets;
    uint32_t set_sh_reg_packets;
    uint32_t dispatch_direct_packets;
    uint32_t other_packets;
    uint32_t forbidden_op;
} pm4_counts;

static pm4_counts walk_pm4(const uint32_t *ib, size_t dwords)
{
    pm4_counts c;
    memset(&c, 0, sizeof c);
    size_t pos = 0u;
    while (pos < dwords) {
        const uint32_t h = ib[pos];
        if (((h >> 30) & 3u) != 3u) { c.forbidden_op = 0xFFFFu; return c; }
        const uint32_t op = (h >> 8) & 0xFFu;
        const uint32_t payload = ((h >> 16) & 0x3FFFu) + 1u;
        const size_t pkt = 1u + (size_t)payload;
        if (pos + pkt > dwords) { c.forbidden_op = 0xFFFEu; return c; }
        c.packets++;
        switch (op) {
        case 0x50u:
            c.dma_packets++;
            if (payload == 6u) {
                if (ib[pos + 1u] == NVMTL_NBLIT_DMA_W1_MEC_FILL_L2) c.fill_dma_packets++;
                else if (ib[pos + 1u] == NVMTL_NBLIT_DMA_W1_MEC_COPY_L2) c.copy_dma_packets++;
            }
            break;
        case 0x46u: c.event_write_packets++; break;
        case 0x58u: c.acquire_mem_packets++; break;
        case 0x76u: c.set_sh_reg_packets++; if (!c.forbidden_op) c.forbidden_op = op; break;
        case 0x15u: c.dispatch_direct_packets++; if (!c.forbidden_op) c.forbidden_op = op; break;
        case 0x10u: c.other_packets++; break;
        default: c.other_packets++; if (!c.forbidden_op) c.forbidden_op = op; break;
        }
        pos += pkt;
    }
    return c;
}

static void check_dma_row(const uint32_t *ib, size_t dword_off, uint64_t src, uint64_t dst,
                          uint32_t bytes, int expect_raw_wait)
{
    const uint32_t *p = ib + dword_off;
    CHECK(p[0] == NVMTL_NBLIT_PKT3_DMA_DATA_HEADER);
    CHECK(p[1] == NVMTL_NBLIT_DMA_W1_MEC_COPY_L2);
    CHECK(p[2] == (uint32_t)(src & 0xFFFFFFFFu));
    CHECK(p[3] == (uint32_t)(src >> 32));
    CHECK(p[4] == (uint32_t)(dst & 0xFFFFFFFFu));
    CHECK(p[5] == (uint32_t)(dst >> 32));
    CHECK((p[6] & NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK) == bytes);
    CHECK(((p[6] & NVMTL_NBLIT_DMA_W6_RAW_WAIT_BIT) != 0u) == (expect_raw_wait != 0));
}

/* Probe-equivalent geometry: 16x16 RGBA8 (row_bytes 64) with 256-byte row pitch over an 8192-byte
 * backing buffer and 256-byte buffer bytesPerRow (exercises the padded row-wise path, not the
 * contiguous fast path). */
static void test_probe_geometry_row_dma(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t ib[1024];
    memset(ib, 0, sizeof ib);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 1024u), NVMTL_NBLIT_OK);
    CHECK(ctx.allow_unverified_compute_plan == 0);
    CHECK(ctx.force_raw_wait_first_dma == 0);

    nvmtl_native_blit_texture tex = mk_tex(TEX_VA, 8192u, 16u, 16u, 256u, NVMTL_NBLIT_FMT_RGBA8_UNORM, 1u);
    nvmtl_native_blit_texture tex2 = mk_tex(TEX2_VA, 8192u, 16u, 16u, 256u, NVMTL_NBLIT_FMT_RGBA8_UNORM, 1u);

    /* b2t: buffer (bpr 256) -> padded 16x16 RGBA8 texture. */
    nvmtl_native_blit_buffer buf = mk_buf(BUF_VA, 8192u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &buf, 0u, 256u, 4096u, &tex,
                                                    0u, 0u, 0u, 0u, 0u, 16u, 16u, 1u), NVMTL_NBLIT_OK);
    CHECK(ctx.ib_dwords == 16u * 7u + 20u);
    nvmtl_native_blit_ib_verify_info vi;
    memset(&vi, 0, sizeof vi);
    size_t bad = 0u;
    CHECK_STATUS(nvmtl_nblit_verify_ib_safe(ib, ctx.ib_dwords, &vi, &bad), NVMTL_NBLIT_OK);
    CHECK(vi.dispatch_direct_packets == 0u && vi.set_sh_reg_packets == 0u);
    CHECK(vi.dma_packets == 16u && vi.copy_dma_packets == 16u && vi.fill_dma_packets == 0u);
    CHECK(vi.barrier_pairs == 2u && vi.barriers_total == 2u);
    pm4_counts pc = walk_pm4(ib, ctx.ib_dwords);
    CHECK(pc.forbidden_op == 0u && pc.dma_packets == 16u && pc.event_write_packets == 2u &&
          pc.acquire_mem_packets == 2u);
    for (uint32_t y = 0u; y < 16u; y++)
        check_dma_row(ib, 10u + (size_t)y * 7u, BUF_VA + (uint64_t)y * 256u, TEX_VA + (uint64_t)y * 256u, 64u, 0);
    nvmtl_native_blit_telemetry tel;
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK(tel.buf_to_tex_ops == 1u && tel.dma_chunks_emitted == 16u &&
          tel.barriers_emitted == 2u && tel.bytes_transferred_total == 1024u);

    /* t2b: padded 16x16 RGBA8 texture -> buffer (bpr 256). */
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_buffer dst = mk_buf(BUF2_VA, 8192u);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &tex, 0u, 0u, 0u, 0u, 0u,
                                                    16u, 16u, 1u, &dst, 0u, 256u, 4096u), NVMTL_NBLIT_OK);
    CHECK(ctx.ib_dwords == 16u * 7u + 20u);
    CHECK_STATUS(nvmtl_nblit_verify_ib_safe(ib, ctx.ib_dwords, &vi, &bad), NVMTL_NBLIT_OK);
    CHECK(vi.dma_packets == 16u && vi.copy_dma_packets == 16u && vi.dispatch_direct_packets == 0u);
    for (uint32_t y = 0u; y < 16u; y++)
        check_dma_row(ib, 10u + (size_t)y * 7u, TEX_VA + (uint64_t)y * 256u, BUF2_VA + (uint64_t)y * 256u, 64u, 0);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK(tel.tex_to_buf_ops == 1u && tel.dma_chunks_emitted == 16u &&
          tel.barriers_emitted == 2u && tel.bytes_transferred_total == 1024u);

    /* t2t: identical-format padded 16x16 RGBA8 -> 16x16 RGBA8 (probe copyFromTexture:toTexture:). */
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &tex, 0u, 0u, 0u, 0u, 0u,
                                                    &tex2, 0u, 0u, 0u, 0u, 0u, 16u, 16u, 1u),
                 NVMTL_NBLIT_OK);
    CHECK(ctx.ib_dwords == 16u * 7u + 20u);
    CHECK_STATUS(nvmtl_nblit_verify_ib_safe(ib, ctx.ib_dwords, &vi, &bad), NVMTL_NBLIT_OK);
    CHECK(vi.dma_packets == 16u && vi.copy_dma_packets == 16u && vi.dispatch_direct_packets == 0u);
    for (uint32_t y = 0u; y < 16u; y++)
        check_dma_row(ib, 10u + (size_t)y * 7u, TEX_VA + (uint64_t)y * 256u, TEX2_VA + (uint64_t)y * 256u, 64u, 0);
    CHECK(nvmtl_nblit_get_telemetry(&ctx, &tel) == 1);
    CHECK(tel.tex_to_tex_ops == 1u && tel.dma_chunks_emitted == 16u &&
          tel.barriers_emitted == 2u && tel.bytes_transferred_total == 1024u);

    /* RAW_WAIT is applied to the first DMA chunk only when the bus sets force_raw_wait_first_dma. */
    nvmtl_nblit_reset(&ctx);
    ctx.force_raw_wait_first_dma = 1;
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &buf, 0u, 256u, 4096u, &tex,
                                                    0u, 0u, 0u, 0u, 0u, 16u, 16u, 1u), NVMTL_NBLIT_OK);
    for (uint32_t y = 0u; y < 16u; y++)
        check_dma_row(ib, 10u + (size_t)y * 7u, BUF_VA + (uint64_t)y * 256u, TEX_VA + (uint64_t)y * 256u, 64u,
                      y == 0u);
    CHECK_STATUS(nvmtl_nblit_verify_ib_safe(ib, ctx.ib_dwords, &vi, &bad), NVMTL_NBLIT_OK);
}

static void test_fail_closed_unsupported_ops(void)
{
    nvmtl_native_blit_ctx ctx;
    uint32_t ib[512];
    memset(ib, 0, sizeof ib);
    const uint32_t sentinel = 0xDEADBEEFu;
    ib[0] = sentinel;

    /* Unaligned fill requires the missing compute shader: fail closed, IB untouched. */
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 512u), NVMTL_NBLIT_OK);
    nvmtl_native_blit_buffer buf = mk_buf(BUF_VA, 8192u);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 1u, 4u, 0x5Au),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u && ib[0] == sentinel);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, 66u, 0x77u),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u && ib[0] == sentinel);

    /* Aligned fill remains on the verified CP-DMA path. */
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 0u, 8192u, 0xA5u), NVMTL_NBLIT_OK);
    CHECK(ctx.ib_dwords == 17u);
    nvmtl_native_blit_ib_verify_info vi;
    size_t bad = 0u;
    CHECK_STATUS(nvmtl_nblit_verify_ib_safe(ib, ctx.ib_dwords, &vi, &bad), NVMTL_NBLIT_OK);
    CHECK(ib[0] == NVMTL_NBLIT_PKT3_DMA_DATA_HEADER && ib[1] == NVMTL_NBLIT_DMA_W1_MEC_FILL_L2);
    CHECK((ib[6] & NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK) == 8192u);

    /* Tiled / compressed / cross-format texture copies fail closed. */
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_texture tiled = mk_tex(TEX_TILED, 131072u, 64u, 64u, 0u,
                                             NVMTL_NBLIT_FMT_RGBA8_UNORM, 1u);
    tiled.sw_mode = NVMTL_NBLIT_SW_MODE_64KB_Z_X;
    nvmtl_native_blit_buffer bigbuf = mk_buf(BUF_VA, 65536u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &bigbuf, 0u, 256u, 0u, &tiled,
                                                    0u, 0u, 0u, 0u, 0u, 64u, 64u, 1u),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_buffer(&ctx, &tiled, 0u, 0u, 0u, 0u, 0u,
                                                    64u, 64u, 1u, &bigbuf, 0u, 256u, 0u),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u);

    nvmtl_native_blit_texture bc = mk_tex(TEX_VA, 65536u, 16u, 16u, 0u,
                                          NVMTL_NBLIT_FMT_BC1_RGBA_UNORM, 1u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &buf, 0u, 32u, 0u, &bc,
                                                    0u, 0u, 0u, 0u, 0u, 16u, 16u, 1u),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u);

    nvmtl_native_blit_texture rgba = mk_tex(TEX_VA, 8192u, 16u, 16u, 256u,
                                            NVMTL_NBLIT_FMT_RGBA8_UNORM, 1u);
    nvmtl_native_blit_texture bgra = mk_tex(TEX2_VA, 8192u, 16u, 16u, 256u,
                                            NVMTL_NBLIT_FMT_BGRA8_UNORM, 1u);
    CHECK_STATUS(nvmtl_nblit_copy_texture_to_texture(&ctx, &rgba, 0u, 0u, 0u, 0u, 0u,
                                                     &bgra, 0u, 0u, 0u, 0u, 0u, 16u, 16u, 1u),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u);

    /* Non-4-byte-aligned linear rows (17x3 R8, row_bytes 17) also fail closed. */
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_texture odd = mk_tex(TEX_VA, 4096u, 17u, 3u, 256u,
                                            NVMTL_NBLIT_FMT_R8_UNORM, 1u);
    CHECK_STATUS(nvmtl_nblit_copy_buffer_to_texture(&ctx, &buf, 0u, 17u, 0u, &odd,
                                                    0u, 0u, 0u, 0u, 0u, 17u, 3u, 1u),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u);

    /* generateMipmaps needs a compute shader: valid requests fail closed unsupported. */
    nvmtl_nblit_reset(&ctx);
    nvmtl_native_blit_texture mips = mk_tex(TEX_VA, 65536u, 64u, 64u, 256u,
                                            NVMTL_NBLIT_FMT_RGBA8_UNORM, 4u);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &mips, NVMTL_NBLIT_MIP_FLAG_NONE),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(ctx.ib_dwords == 0u);
    /* Invalid mipmap inputs still retain their specific validation errors. */
    nvmtl_native_blit_texture mips1 = mk_tex(TEX_VA, 8192u, 16u, 16u, 256u,
                                             NVMTL_NBLIT_FMT_RGBA8_UNORM, 1u);
    CHECK_STATUS(nvmtl_nblit_generate_mipmaps(&ctx, &mips1, NVMTL_NBLIT_MIP_FLAG_NONE),
                 NVMTL_NBLIT_ERR_MIPMAP);
    CHECK(ctx.ib_dwords == 0u);
}

static void test_safe_verifier_rejects_compute_plan(void)
{
    /* The offline planner opt-in still produces the descriptor plan for tooling/tests, but the
     * hardware-safe verifier rejects any IB carrying SET_SH_REG / DISPATCH_DIRECT. */
    nvmtl_native_blit_ctx ctx;
    uint32_t ib[512];
    memset(ib, 0, sizeof ib);
    CHECK_STATUS(nvmtl_nblit_init(&ctx, ib, 512u), NVMTL_NBLIT_OK);
    ctx.allow_unverified_compute_plan = 1;
    nvmtl_native_blit_buffer buf = mk_buf(BUF_VA, 8192u);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 1u, 4u, 0x5Au), NVMTL_NBLIT_OK);
    CHECK(ctx.ib_dwords == 48u);
    pm4_counts pc = walk_pm4(ib, ctx.ib_dwords);
    CHECK(pc.set_sh_reg_packets == 2u && pc.dispatch_direct_packets == 1u);

    nvmtl_native_blit_ib_verify_info vi;
    size_t bad = 0u;
    CHECK_STATUS(nvmtl_nblit_verify_ib(ib, ctx.ib_dwords, &vi, &bad), NVMTL_NBLIT_OK);
    CHECK_STATUS(nvmtl_nblit_verify_ib_safe(ib, ctx.ib_dwords, &vi, &bad),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
    CHECK(vi.set_sh_reg_packets == 2u && vi.dispatch_direct_packets == 1u);

    /* Unaligned fill is refused again when the planner opt-in is off. */
    ctx.allow_unverified_compute_plan = 0;
    nvmtl_nblit_reset(&ctx);
    CHECK_STATUS(nvmtl_nblit_fill_buffer(&ctx, &buf, 1u, 4u, 0x5Au),
                 NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
}

int main(void)
{
    test_probe_geometry_row_dma();
    test_fail_closed_unsupported_ops();
    test_safe_verifier_rejects_compute_plan();
    printf("test_wave12_nm1_blit_safety: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
