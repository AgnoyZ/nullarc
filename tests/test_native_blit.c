/*
 * Offline ASan + UBSan unit tests for Native Compute P3: Standalone GFX11 MEC Native Blit Engine.
 *
 * CPU only. Zero GPU submissions, zero IOKit/Metal/Vulkan calls, zero live system edits.
 * Verifies:
 *   1. Exact GFX11 MEC PM4 bitfield constants pinned directly against mesa-min (PKT3_DMA_DATA,
 *      MEC word 1 DST_SEL/SRC_SEL/no-CP_SYNC, word 6 BYTE_COUNT/RAW_WAIT/DIS_WC, 32736-byte max chunk,
 *      MEC ACQUIRE_MEM GCR_CNTL, EVENT_WRITE CS_PARTIAL_FLUSH).
 *   2. Copy tests: 0 B (no-op), 1 B / 3 B / 7 B unaligned byte copy (supported on GFX11), 4 B, 16 B,
 *      4 KiB, 32736 B (exact boundary), 32737 B (2 chunks), 1 MiB, 128 MiB (multi-chunk!), and
 *      256 MiB + 16 B (multi-chunk remainder), verifying exact chunk VAs, byte counts, and estimate parity.
 *   3. Fill tests: 0 B, 4 B, 64 KiB, 100 MiB (multi-chunk, val=0x00, 0xA5, 0xFF), and fail-closed
 *      NVMTL_BLIT_ERR_UNALIGNED on every unaligned dst_va or non-4B-multiple length.
 *   4. Negative / fail-closed tests: overlapping copies (exact same VA, partial overlap left & right,
 *      contained range), uint64 VA wraparound, zero VA, unknown flags, IB buffer overflow (atomic no-op),
 *      VMID A poison interception, VMID B arena out-of-bounds rejection.
 *   5. Corrupted IB packet-walk validator tests: bad PKT3_DMA_DATA count, predicate bit set, PFP CP_SYNC
 *      bit 31 set on MEC, bad DST_SEL/SRC_SEL, reserved word 1 bits, SAS/DAS/SAIC/DAIC/DIS_WC set,
 *      zero byte_count, >32736 byte_count, fill src_hi != 0, fill unaligned dst/len, overlapping copy in IB,
 *      truncated IB, GFX-only opcodes (SET_BASE 0x11, PFP_SYNC_ME 0x42, SET_CONTEXT_REG 0x69), bad
 *      ACQUIRE_MEM word 1/3/7, bad EVENT_WRITE, misplaced/missing 0xFFFF1000 tail.
 *   6. Mixed blit -> acquire_mem -> compute-ready IB sequence validation, estimate_dwords == emitted_dwords
 *      exact parity, and P0 nvmtl_native_buf_coh.h state transitions (copy, fill, full overwrite,
 *      same-buffer copy, deferred BO free).
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_pm4_gfx11_blit.h"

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
        fprintf(stderr, "FAIL %s:%d: %s == 0x%08X, expected 0x%08X\n", __FILE__, __LINE__, #a, a_, b_); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
    g_checks++; \
    const uint64_t a_ = (uint64_t)(a), b_ = (uint64_t)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == %llu (0x%llx), expected %llu (0x%llx)\n", __FILE__, __LINE__, #a, \
                (unsigned long long)a_, (unsigned long long)a_, \
                (unsigned long long)b_, (unsigned long long)b_); \
        g_failures++; \
    } \
} while (0)

/* ---- 1. Mesa GFX11 Bitfield & Constant Pinning --------------------------------------------------------------- */

static void test_mesa_constants(void)
{
    /* sid.h:201, pm4_it_opcodes_gfx11.h:48,70 */
    CHECK_EQ_U32(NVMTL_PKT3_OP_DMA_DATA, 0x50u);
    CHECK_EQ_U32(NVMTL_PKT3_OP_DMA_DATA_FILL_MULTI, 0x9Au);
    CHECK_EQ_U32(NVMTL_PKT3_OP_ACQUIRE_MEM, 0x58u);
    CHECK_EQ_U32(NVMTL_PKT3_OP_EVENT_WRITE, 0x46u);

    /* PKT3(PKT3_DMA_DATA, 5, 0) = (3<<30) | (5<<16) | (0x50<<8) = 0xC0055000 (radv_cp_dma.c:85) */
    CHECK_EQ_U32(NVMTL_PKT3_DMA_DATA_HEADER, 0xC0055000u);
    CHECK_EQ_U32(NVMTL_GFX11_DMA_DATA_PAYLOAD_DWORDS, 6u);
    CHECK_EQ_U32(NVMTL_GFX11_DMA_DATA_DWORDS, 7u);

    /* amd_cp_packets_gfx11.h:3584-3611 (MEC word 1) */
    CHECK_EQ_U32(NVMTL_DMA_W1_SRC_CACHE_POLICY(3u), 3u << 13);
    CHECK_EQ_U32(NVMTL_DMA_W1_DST_SEL(3u), 3u << 20);
    CHECK_EQ_U32(NVMTL_DMA_W1_DST_CACHE_POLICY(3u), 3u << 25);
    CHECK_EQ_U32(NVMTL_DMA_W1_SRC_SEL(3u), 3u << 29);
    CHECK_EQ_U32(NVMTL_DMA_W1_MEC_COPY_L2, (3u << 20) | (3u << 29)); /* 0x60300000 */
    CHECK_EQ_U32(NVMTL_DMA_W1_MEC_FILL_L2, (3u << 20) | (2u << 29)); /* 0x40300000 */
    CHECK_EQ_U32(NVMTL_DMA_W1_MEC_COPY_L2, 0x60300000u);
    CHECK_EQ_U32(NVMTL_DMA_W1_MEC_FILL_L2, 0x40300000u);
    /* Bit 31 is reserved66 on MEC (radv_cp_dma.c:67-69) */
    CHECK_EQ_U32(NVMTL_DMA_W1_MEC_VALID_MASK & NVMTL_DMA_W1_PFP_CP_SYNC_BIT, 0u);

    /* amd_cp_packets_gfx11.h:3617-3646 (MEC word 6) */
    CHECK_EQ_U32(NVMTL_DMA_W6_BYTE_COUNT_MASK, 0x03FFFFFFu);
    CHECK_EQ_U32(NVMTL_DMA_W6_SAS_BIT, 1u << 26);
    CHECK_EQ_U32(NVMTL_DMA_W6_DAS_BIT, 1u << 27);
    CHECK_EQ_U32(NVMTL_DMA_W6_SAIC_BIT, 1u << 28);
    CHECK_EQ_U32(NVMTL_DMA_W6_DAIC_BIT, 1u << 29);
    CHECK_EQ_U32(NVMTL_DMA_W6_RAW_WAIT_BIT, 1u << 30);
    CHECK_EQ_U32(NVMTL_DMA_W6_DIS_WC_BIT, 1u << 31);

    /* GFX11 cp_dma_max_byte_count: 32767 & ~31 = 32736 (radv_cp_dma.c:32,38-41; si_cp_dma.c:27-31) */
    CHECK_EQ_U32(NVMTL_GFX11_CPDMA_ALIGNMENT, 32u);
    CHECK_EQ_U32(NVMTL_GFX11_CPDMA_RAW_MAX_BYTES, 32767u);
    CHECK_EQ_U32(NVMTL_GFX11_CPDMA_MAX_BYTES, 32736u);
    CHECK_EQ_U32(NVMTL_GFX11_CPDMA_FILL_ALIGN, 4u);

    /* amdgfxregs.h:1194-1250 & ac_cmdbuf_cp.c:412-429 (MEC ACQUIRE_MEM) */
    CHECK_EQ_U32(NVMTL_MEC_ACQUIRE_HEADER, 0xC0065800u);
    CHECK_EQ_U32(NVMTL_MEC_ACQUIRE_COHER_SIZE, 0xFFFFFFFFu);
    CHECK_EQ_U32(NVMTL_MEC_ACQUIRE_COHER_SIZE_HI, 0x000000FFu);
    CHECK_EQ_U32(NVMTL_BLIT_GCR_L0_L1_INV, (1u << 7) | (1u << 8) | (1u << 9)); /* 0x0380 */
    CHECK_EQ_U32(NVMTL_BLIT_GCR_FULL_COMPUTE, 0x0000C381u);
    CHECK_EQ_U32(NVMTL_BLIT_GCR_FULL_WITH_GLM, 0x0000C3B1u);

    /* Fill byte replication helper */
    CHECK_EQ_U32(nvmtl_pm4_gfx11_fill_pattern32(0x00u), 0x00000000u);
    CHECK_EQ_U32(nvmtl_pm4_gfx11_fill_pattern32(0xA5u), 0xA5A5A5A5u);
    CHECK_EQ_U32(nvmtl_pm4_gfx11_fill_pattern32(0xFFu), 0xFFFFFFFFu);

    /* Status names non-NULL */
    CHECK(strcmp(nvmtl_blit_status_name(NVMTL_BLIT_OK), "ok") == 0);
    CHECK(nvmtl_blit_status_name(NVMTL_BLIT_ERR_UNALIGNED) != NULL);
    CHECK(nvmtl_blit_status_name(NVMTL_BLIT_ERR_OVERLAP) != NULL);
}

/* ---- 2. Copy Tests (0B, unaligned bytes, 4B..256MiB+16B multi-chunk) ----------------------------------------- */

static void verify_copy_case(uint64_t src_va, uint64_t dst_va, uint64_t size, uint32_t flags)
{
    size_t est = 0;
    CHECK(nvmtl_pm4_gfx11_copy_estimate_dwords(src_va, dst_va, size, flags, &est) == NVMTL_BLIT_OK);

    const uint64_t expected_chunks = nvmtl_pm4_gfx11_blit_chunk_count(size);
    if (size == 0) {
        CHECK_EQ_U64(est, 0u);
        uint32_t dummy[8] = {0};
        nvmtl_pm4_cmd cmd;
        CHECK(nvmtl_pm4_begin(&cmd, dummy, 8) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, src_va, dst_va, 0, flags) == NVMTL_BLIT_OK);
        CHECK_EQ_U32(cmd.count_dwords, 0u);
        return;
    }

    uint32_t *buf = (uint32_t *)calloc(est, sizeof(uint32_t));
    CHECK(buf != NULL);
    if (!buf) return;

    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, buf, (uint32_t)est) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, src_va, dst_va, size, flags) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(cmd.count_dwords, est);

    /* Validate every packet with the strict CP packet-walk validator. */
    nvmtl_blit_ib_stats stats;
    size_t bad_at = 999999;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(buf, est, NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           NULL, NULL, &stats, &bad_at) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(stats.dma_packets, expected_chunks);
    CHECK_EQ_U64(stats.copy_packets, expected_chunks);
    CHECK_EQ_U64(stats.fill_packets, 0u);
    CHECK_EQ_U64(stats.total_dma_bytes, size);

    /* Verify exact dwords of first and last DMA chunk + continuous VA progression. */
    size_t off = 0;
    if (flags & NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE) {
        CHECK_EQ_U32(buf[0], 0xC0004600u);
        CHECK_EQ_U32(buf[1], 0x00000407u);
        CHECK_EQ_U32(buf[2], 0xC0065800u);
        CHECK_EQ_U32(buf[3], 0u);
        CHECK_EQ_U32(buf[4], 0xFFFFFFFFu);
        CHECK_EQ_U32(buf[5], 0x000000FFu);
        CHECK_EQ_U32(buf[8], 0x0000000Au);
        CHECK_EQ_U32(buf[9], 0x0000C381u);
        off += 10u;
    }

    uint64_t rem = size;
    uint64_t cur_src = src_va;
    uint64_t cur_dst = dst_va;
    for (uint64_t c = 0; c < expected_chunks; c++) {
        const uint32_t chunk = (rem > NVMTL_GFX11_CPDMA_MAX_BYTES)
                                   ? NVMTL_GFX11_CPDMA_MAX_BYTES
                                   : (uint32_t)rem;
        const uint32_t exp_cmd = chunk | ((c == 0 && (flags & NVMTL_BLIT_FLAG_RAW_WAIT))
                                              ? NVMTL_DMA_W6_RAW_WAIT_BIT
                                              : 0u);
        CHECK_EQ_U32(buf[off + 0], 0xC0055000u);
        CHECK_EQ_U32(buf[off + 1], 0x60300000u); /* DST_L2 | SRC_L2, CP_SYNC=0 on MEC */
        CHECK_EQ_U32(buf[off + 2], (uint32_t)(cur_src & 0xFFFFFFFFu));
        CHECK_EQ_U32(buf[off + 3], (uint32_t)(cur_src >> 32));
        CHECK_EQ_U32(buf[off + 4], (uint32_t)(cur_dst & 0xFFFFFFFFu));
        CHECK_EQ_U32(buf[off + 5], (uint32_t)(cur_dst >> 32));
        CHECK_EQ_U32(buf[off + 6], exp_cmd);
        off += 7u;
        cur_src += chunk;
        cur_dst += chunk;
        rem -= chunk;
    }
    CHECK_EQ_U64(rem, 0u);

    if (flags & NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE) {
        const uint32_t exp_gcr = (flags & NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER)
                                     ? NVMTL_BLIT_GCR_FULL_COMPUTE
                                     : NVMTL_BLIT_GCR_L0_L1_INV;
        CHECK_EQ_U32(buf[off + 0], 0xC0065800u);
        CHECK_EQ_U32(buf[off + 1], 0u);
        CHECK_EQ_U32(buf[off + 2], 0xFFFFFFFFu);
        CHECK_EQ_U32(buf[off + 3], 0x000000FFu);
        CHECK_EQ_U32(buf[off + 6], 0x0000000Au);
        CHECK_EQ_U32(buf[off + 7], exp_gcr);
        off += 8u;
    }
    CHECK_EQ_U64(off, est);

    free(buf);
}

static void test_copy_buffers(void)
{
    const uint64_t src = 0x0000000100000000ull;
    const uint64_t dst = 0x0000000200000000ull;

    /* Zero-byte copy: clean no-op */
    verify_copy_case(src, dst, 0, NVMTL_BLIT_FLAG_NONE);
    verify_copy_case(src, dst, 0, NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE | NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);

    /* Unaligned byte copy (supported on GFX11 CP-DMA without Carrizo/Stoney realign WA) */
    verify_copy_case(src + 1u, dst + 3u, 1u, NVMTL_BLIT_FLAG_NONE);
    verify_copy_case(src + 5u, dst + 2u, 13u, NVMTL_BLIT_FLAG_RAW_WAIT);

    /* Standard sizes & exact chunk boundaries */
    verify_copy_case(src, dst, 4u, NVMTL_BLIT_FLAG_NONE);
    verify_copy_case(src, dst, 16u, NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);
    verify_copy_case(src, dst, 4096u, NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE | NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);
    verify_copy_case(src, dst, 32736u, NVMTL_BLIT_FLAG_NONE); /* exact 1 chunk */
    verify_copy_case(src, dst, 32737u, NVMTL_BLIT_FLAG_RAW_WAIT); /* 2 chunks: 32736 + 1 */
    verify_copy_case(src, dst, 1ull << 20, NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE | NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER);

    /* Multi-chunk large copies: 128 MiB and 256 MiB + 16 B */
    verify_copy_case(src, dst, 128ull << 20, NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE | NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);
    verify_copy_case(src, dst, (256ull << 20) + 16ull, NVMTL_BLIT_FLAG_RAW_WAIT | NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);

    /* Adjacent non-overlapping ranges in same buffer: [src, src+1024) -> [src+1024, src+2048) */
    verify_copy_case(src, src + 1024u, 1024u, NVMTL_BLIT_FLAG_NONE);
    verify_copy_case(src + 1024u, src, 1024u, NVMTL_BLIT_FLAG_NONE);
}

/* ---- 3. Fill Tests (0B, 4B, 64KiB, 100MiB multi-chunk, unaligned fail-closed) -------------------------------- */

static void verify_fill_case(uint64_t dst_va, uint64_t size, uint8_t value, uint32_t flags)
{
    size_t est = 0;
    CHECK(nvmtl_pm4_gfx11_fill_estimate_dwords(dst_va, size, flags, &est) == NVMTL_BLIT_OK);

    if (size == 0) {
        CHECK_EQ_U64(est, 0u);
        uint32_t dummy[8] = {0};
        nvmtl_pm4_cmd cmd;
        CHECK(nvmtl_pm4_begin(&cmd, dummy, 8) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, dst_va, 0, value, flags) == NVMTL_BLIT_OK);
        CHECK_EQ_U32(cmd.count_dwords, 0u);
        return;
    }

    const uint64_t expected_chunks = nvmtl_pm4_gfx11_blit_chunk_count(size);
    uint32_t *buf = (uint32_t *)calloc(est, sizeof(uint32_t));
    CHECK(buf != NULL);
    if (!buf) return;

    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, buf, (uint32_t)est) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, dst_va, size, value, flags) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(cmd.count_dwords, est);

    nvmtl_blit_ib_stats stats;
    size_t bad_at = 999999;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(buf, est, NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           NULL, NULL, &stats, &bad_at) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(stats.dma_packets, expected_chunks);
    CHECK_EQ_U64(stats.copy_packets, 0u);
    CHECK_EQ_U64(stats.fill_packets, expected_chunks);
    CHECK_EQ_U64(stats.total_dma_bytes, size);

    size_t off = (flags & NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE) ? 10u : 0u;
    const uint32_t exp_pat = (uint32_t)value * 0x01010101u;
    uint64_t rem = size;
    uint64_t cur_dst = dst_va;
    for (uint64_t c = 0; c < expected_chunks; c++) {
        const uint32_t chunk = (rem > NVMTL_GFX11_CPDMA_MAX_BYTES)
                                   ? NVMTL_GFX11_CPDMA_MAX_BYTES
                                   : (uint32_t)rem;
        const uint32_t exp_cmd = chunk | ((c == 0 && (flags & NVMTL_BLIT_FLAG_RAW_WAIT))
                                              ? NVMTL_DMA_W6_RAW_WAIT_BIT
                                              : 0u);
        CHECK_EQ_U32(buf[off + 0], 0xC0055000u);
        CHECK_EQ_U32(buf[off + 1], 0x40300000u); /* DST_L2 | SRC_DATA, CP_SYNC=0 on MEC */
        CHECK_EQ_U32(buf[off + 2], exp_pat);
        CHECK_EQ_U32(buf[off + 3], 0u);          /* SRC_ADDR_HI == 0 for fill */
        CHECK_EQ_U32(buf[off + 4], (uint32_t)(cur_dst & 0xFFFFFFFFu));
        CHECK_EQ_U32(buf[off + 5], (uint32_t)(cur_dst >> 32));
        CHECK_EQ_U32(buf[off + 6], exp_cmd);
        off += 7u;
        cur_dst += chunk;
        rem -= chunk;
    }
    CHECK_EQ_U64(rem, 0u);

    free(buf);
}

static void test_fill_buffers(void)
{
    const uint64_t dst = 0x0000000300000000ull;

    verify_fill_case(dst, 0u, 0x00u, NVMTL_BLIT_FLAG_NONE);
    verify_fill_case(dst, 4u, 0x00u, NVMTL_BLIT_FLAG_NONE);
    verify_fill_case(dst + 4u, 65536u, 0xA5u, NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE | NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);
    verify_fill_case(dst, 100ull << 20, 0x00u, NVMTL_BLIT_FLAG_RAW_WAIT);
    verify_fill_case(dst, 100ull << 20, 0xA5u, NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);
    verify_fill_case(dst, 100ull << 20, 0xFFu, NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE | NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE);

    /* Fail-closed unaligned fill checks (Mesa radv_cp_dma.c:339: va % 4 == 0 && size % 4 == 0) */
    uint32_t buf[64];
    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, buf, 64) == NVMTL_PM4_OK);

    size_t est = 123;
    for (uint64_t off = 1; off <= 3; off++) {
        CHECK(nvmtl_pm4_gfx11_fill_estimate_dwords(dst + off, 16u, 0, &est) == NVMTL_BLIT_ERR_UNALIGNED);
        CHECK_EQ_U64(est, 0u);
        CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, dst + off, 16u, 0x5Au, 0) == NVMTL_BLIT_ERR_UNALIGNED);
        CHECK_EQ_U32(cmd.count_dwords, 0u);
    }
    for (uint64_t len = 1; len <= 3; len++) {
        CHECK(nvmtl_pm4_gfx11_fill_estimate_dwords(dst, len, 0, &est) == NVMTL_BLIT_ERR_UNALIGNED);
        CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, dst, len, 0x5Au, 0) == NVMTL_BLIT_ERR_UNALIGNED);
        CHECK_EQ_U32(cmd.count_dwords, 0u);
    }
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, dst, 4097u, 0x11u, 0) == NVMTL_BLIT_ERR_UNALIGNED);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, dst + 2u, 6u, 0x11u, 0) == NVMTL_BLIT_ERR_UNALIGNED);
    CHECK_EQ_U32(cmd.count_dwords, 0u);
}

/* ---- 4. Negative & Fail-Closed Tests (overlap, wraparound, zero VA, overflow, VMID A/B) ---------------------- */

static void test_negative_and_vmid_gates(void)
{
    uint32_t buf[64];
    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, buf, 64) == NVMTL_PM4_OK);

    const uint64_t base = 0x0000000100000000ull;

    /* Overlapping copy ranges: exact same, partial left, partial right, contained */
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base, base, 64u, 0) == NVMTL_BLIT_ERR_OVERLAP);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base, base + 32u, 64u, 0) == NVMTL_BLIT_ERR_OVERLAP);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base + 32u, base, 64u, 0) == NVMTL_BLIT_ERR_OVERLAP);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base + 63u, base, 64u, 0) == NVMTL_BLIT_ERR_OVERLAP);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base, base + 63u, 64u, 0) == NVMTL_BLIT_ERR_OVERLAP);
    CHECK_EQ_U32(cmd.count_dwords, 0u);

    /* uint64_t VA wraparound */
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, UINT64_MAX - 15ull, base, 32u, 0) == NVMTL_BLIT_ERR_VA_OVERFLOW);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base, UINT64_MAX - 15ull, 32u, 0) == NVMTL_BLIT_ERR_VA_OVERFLOW);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, UINT64_MAX - 7ull, 16u, 0xCCu, 0) == NVMTL_BLIT_ERR_VA_OVERFLOW);
    CHECK_EQ_U32(cmd.count_dwords, 0u);

    /* Zero VA */
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, 0ull, base, 64u, 0) == NVMTL_BLIT_ERR_ZERO_VA);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base, 0ull, 64u, 0) == NVMTL_BLIT_ERR_ZERO_VA);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, 0ull, base, 0u, 0) == NVMTL_BLIT_ERR_ZERO_VA);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, 0ull, 64u, 0u, 0) == NVMTL_BLIT_ERR_ZERO_VA);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, 0ull, 0u, 0u, 0) == NVMTL_BLIT_ERR_ZERO_VA);

    /* Unknown flags and NULL args */
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base, base + 4096u, 64u, 0x80000000u) == NVMTL_BLIT_ERR_ARG);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, base, 64u, 0u, 0x100u) == NVMTL_BLIT_ERR_ARG);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(NULL, base, base + 4096u, 64u, 0) == NVMTL_BLIT_ERR_ARG);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(NULL, base, 64u, 0u, 0) == NVMTL_BLIT_ERR_ARG);
    CHECK(nvmtl_pm4_gfx11_emit_mec_acquire_mem(&cmd, 0u) == NVMTL_BLIT_ERR_ARG);
    CHECK(nvmtl_pm4_gfx11_emit_mec_acquire_mem(&cmd, 1u << 20) == NVMTL_BLIT_ERR_ARG);

    /* IB too small: atomic rollback preserves prior count */
    uint32_t small[10];
    memset(small, 0xEE, sizeof small);
    CHECK(nvmtl_pm4_begin(&cmd, small, 10) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_cs_partial_flush(&cmd) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(cmd.count_dwords, 2u);
    /* Remaining space is 8 dwords; copy + SYNC_AFTER needs 7 + 8 = 15 dwords -> overflow, count stays 2! */
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, base, base + 4096u, 64u, NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE)
          == NVMTL_BLIT_ERR_IB_OVERFLOW);
    CHECK_EQ_U32(cmd.count_dwords, 2u);
    CHECK_EQ_U32(cmd.overflow, 0u);
    /* Fill needs 7 dwords -> fits in remaining 8 dwords */
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, base, 64u, 0x12u, 0) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(cmd.count_dwords, 9u);

    /* VMID B arena & VMID A poison enforcement */
    nvmtl_native_arena arena;
    nvmtl_native_arena_init(&arena, 0x0000000100000000ull, 0x00000001FFFFFFFFull);
    CHECK(nvmtl_native_arena_add(&arena, 1, 0x0000000100000000ull, 4096u, NULL) == 1);
    CHECK(nvmtl_native_arena_add(&arena, 2, 0x0000000100010000ull, 4096u, NULL) == 1);

    nvmtl_native_poison poison;
    nvmtl_native_poison_reset(&poison);
    int povf = 0;
    CHECK(nvmtl_native_poison_add(&poison, 0x0000000800000000ull, 65536u, &povf) == 1);
    /* Also add a poison range overlapping inside VMID B range to prove poison takes priority over arena! */
    CHECK(nvmtl_native_poison_add(&poison, 0x0000000100000800ull, 256u, &povf) == 1);

    /* Valid VMID B range */
    CHECK(nvmtl_pm4_gfx11_validate_range(0x0000000100000000ull, 1024u, &arena, &poison) == NVMTL_BLIT_OK);
    /* Range crosses past end of BO (4096 bytes) -> FOREIGN */
    CHECK(nvmtl_pm4_gfx11_validate_range(0x0000000100000000ull, 4097u, &arena, &poison) == NVMTL_BLIT_ERR_VMID_POISON);
    CHECK(nvmtl_pm4_gfx11_validate_range(0x0000000100010000ull, 4097u, &arena, &poison) == NVMTL_BLIT_ERR_VMID_FOREIGN);
    /* Foreign VA not in arena */
    CHECK(nvmtl_pm4_gfx11_validate_range(0x0000000200000000ull, 64u, &arena, &poison) == NVMTL_BLIT_ERR_VMID_FOREIGN);
    /* VMID A poison VA */
    CHECK(nvmtl_pm4_gfx11_validate_range(0x0000000800001000ull, 64u, &arena, &poison) == NVMTL_BLIT_ERR_VMID_POISON);
    /* Range spanning across a poison sub-region inside VMID B */
    CHECK(nvmtl_pm4_gfx11_validate_range(0x0000000100000700ull, 512u, &arena, &poison) == NVMTL_BLIT_ERR_VMID_POISON);
}

/* ---- 5. Corrupted IB & Strict Packet-Walk Validator Tests ---------------------------------------------------- */

static void test_validator_corruption_cases(void)
{
    const uint64_t src = 0x0000000100000000ull;
    const uint64_t dst = 0x0000000100010000ull;
    uint32_t valid_copy[9]; /* 7 dma + 2 tail */
    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, valid_copy, 9) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd, src, dst, 256u, 0) == NVMTL_BLIT_OK);
    valid_copy[7] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    valid_copy[8] = NVMTL_PM4_VERIFIED_CLEAR_NOP;

    nvmtl_blit_ib_stats stats;
    size_t bad_at = 0;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(valid_copy, 9,
                                           NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS | NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           NULL, NULL, &stats, &bad_at) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(stats.copy_packets, 1u);
    CHECK_EQ_U32(stats.nop_packets, 1u);

    uint32_t tmp[16];

    /* (a) Corrupted header: predicate bit set */
    memcpy(tmp, valid_copy, sizeof valid_copy);
    tmp[0] |= 1u;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 0u);

    /* (b) Corrupted header: wrong payload count (4 instead of 5) */
    memcpy(tmp, valid_copy, sizeof valid_copy);
    tmp[0] = NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DMA_DATA, 5); /* payload=5, count=4 */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 0u);

    /* (c) CRITICAL MEC RULE: bit 31 (PFP CP_SYNC) set in word 1 must be REJECTED on MEC! */
    memcpy(tmp, valid_copy, sizeof valid_copy);
    tmp[1] |= NVMTL_DMA_W1_PFP_CP_SYNC_BIT;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 1u);

    /* (d) Reserved bit in word 1 (e.g. PFP ENGINE_SEL bit 0) set on MEC -> rejected */
    memcpy(tmp, valid_copy, sizeof valid_copy);
    tmp[1] |= 1u;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 1u);

    /* (e) Invalid DST_SEL (NOWHERE=2, DAS=0, GDS=1) */
    for (uint32_t dsel = 0; dsel < 3u; dsel++) {
        memcpy(tmp, valid_copy, sizeof valid_copy);
        tmp[1] = (tmp[1] & ~NVMTL_DMA_W1_DST_SEL_MASK) | NVMTL_DMA_W1_DST_SEL(dsel);
        CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
        CHECK_EQ_U64(bad_at, 1u);
    }

    /* (f) Invalid SRC_SEL (SAS=0, GDS=1) */
    for (uint32_t ssel = 0; ssel < 2u; ssel++) {
        memcpy(tmp, valid_copy, sizeof valid_copy);
        tmp[1] = (tmp[1] & ~NVMTL_DMA_W1_SRC_SEL_MASK) | NVMTL_DMA_W1_SRC_SEL(ssel);
        CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
        CHECK_EQ_U64(bad_at, 1u);
    }

    /* (g) Forbidden word 6 bits: SAS, DAS, SAIC, DAIC, DIS_WC */
    const uint32_t bad_w6_bits[5] = {
        NVMTL_DMA_W6_SAS_BIT, NVMTL_DMA_W6_DAS_BIT, NVMTL_DMA_W6_SAIC_BIT,
        NVMTL_DMA_W6_DAIC_BIT, NVMTL_DMA_W6_DIS_WC_BIT
    };
    for (int k = 0; k < 5; k++) {
        memcpy(tmp, valid_copy, sizeof valid_copy);
        tmp[6] |= bad_w6_bits[k];
        CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
        CHECK_EQ_U64(bad_at, 6u);
    }

    /* (h) Zero byte count and >32736 byte count (e.g. 32768 or 64 MiB) */
    memcpy(tmp, valid_copy, sizeof valid_copy);
    tmp[6] = 0u;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 6u);

    memcpy(tmp, valid_copy, sizeof valid_copy);
    tmp[6] = NVMTL_GFX11_CPDMA_MAX_BYTES + 1u;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 6u);

    /* (i) Overlapping copy forged directly into IB */
    memcpy(tmp, valid_copy, sizeof valid_copy);
    tmp[4] = tmp[2] + 64u;
    tmp[5] = tmp[3];
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 9, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 2u);

    /* (j) Fill corruption: src_hi != 0, unaligned dst_va, unaligned byte_count */
    uint32_t valid_fill[7];
    CHECK(nvmtl_pm4_begin(&cmd, valid_fill, 7) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, dst, 256u, 0x3Cu, 0) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(valid_fill, 7, 0, NULL, NULL, NULL, NULL) == NVMTL_BLIT_OK);

    memcpy(tmp, valid_fill, sizeof valid_fill);
    tmp[3] = 1u; /* src_hi != 0 */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 7, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 3u);

    memcpy(tmp, valid_fill, sizeof valid_fill);
    tmp[4] |= 2u; /* unaligned dst */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 7, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 4u);

    memcpy(tmp, valid_fill, sizeof valid_fill);
    tmp[6] = 254u; /* non-multiple of 4 */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 7, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 4u);

    /* (k) Truncated IB */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(valid_copy, 6, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 0u);

    /* (l) Missing required tail NOPs or single tail NOP */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(valid_copy, 7, NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS,
                                           NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 7u);
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(valid_copy, 8, NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS,
                                           NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 7u);

    /* (m) Invalid / GFX-only opcode injection: SET_BASE(0x11), PFP_SYNC_ME(0x42), SET_CONTEXT_REG(0x69), PKT0 */
    const uint32_t bad_pkts[4][2] = {
        { NVMTL_PKT3_HEADER(0x11u, 1), 0u }, /* PKT3_SET_BASE (hangs MEC!) */
        { NVMTL_PKT3_HEADER(0x42u, 1), 0u }, /* PKT3_PFP_SYNC_ME (GFX only) */
        { NVMTL_PKT3_HEADER(0x69u, 1), 0u }, /* PKT3_SET_CONTEXT_REG (GFX only) */
        { 0x00000222u, 0u }                  /* Type-0 packet (Stage 1B hang shape) */
    };
    for (int k = 0; k < 4; k++) {
        CHECK(nvmtl_pm4_gfx11_blit_validate_ib(bad_pkts[k], 2, 0, NULL, NULL, NULL, &bad_at)
              == NVMTL_BLIT_ERR_INVALID_IB);
        CHECK_EQ_U64(bad_at, 0u);
    }

    /* (n) Corrupted ACQUIRE_MEM (word 1 != 0, word 3 > 0xFF, word 7 == 0) and EVENT_WRITE */
    uint32_t acq[8];
    CHECK(nvmtl_pm4_begin(&cmd, acq, 8) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_mec_acquire_mem(&cmd, NVMTL_BLIT_GCR_L0_L1_INV) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(acq, 8, 0, NULL, NULL, NULL, NULL) == NVMTL_BLIT_OK);

    memcpy(tmp, acq, sizeof acq);
    tmp[1] = 1u << 31; /* PFP ENGINE_SEL illegal on MEC */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 8, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 1u);

    memcpy(tmp, acq, sizeof acq);
    tmp[3] = 0x00FFFFFFu; /* 24-bit GFX COHER_SIZE_HI illegal on MEC (8-bit max) */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 8, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 3u);

    memcpy(tmp, acq, sizeof acq);
    tmp[7] = 0u; /* zero GCR_CNTL */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(tmp, 8, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 7u);

    uint32_t ev[2] = { NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH, 0x00000406u }; /* wrong event type */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(ev, 2, 0, NULL, NULL, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 0u);
}

/* ---- 6. Batch Planner, Mixed Blit->Acquire->Compute IB, & P0 Coherence State Machine ------------------------- */

static void test_plan_mixed_sequence_and_coherence(void)
{
    nvmtl_native_arena arena;
    nvmtl_native_arena_init(&arena, 0x0000000100000000ull, 0x0000000200000000ull);
    const uint64_t bo_a = 0x0000000100000000ull;
    const uint64_t bo_b = 0x0000000100100000ull;
    const uint64_t bo_c = 0x0000000100200000ull;
    CHECK(nvmtl_native_arena_add(&arena, 1, bo_a, 1ull << 20, NULL) == 1);
    CHECK(nvmtl_native_arena_add(&arena, 2, bo_b, 1ull << 20, NULL) == 1);
    CHECK(nvmtl_native_arena_add(&arena, 3, bo_c, 1ull << 20, NULL) == 1);

    nvmtl_native_poison poison;
    nvmtl_native_poison_reset(&poison);
    int povf = 0;
    CHECK(nvmtl_native_poison_add(&poison, 0x0000000900000000ull, 1ull << 20, &povf) == 1);

    /* Plan: BARRIER_BEFORE_COMPUTE -> FILL(bo_a, 64 KiB, 0x00) -> COPY(bo_a -> bo_b, 64 KiB, RAW_WAIT)
     *       -> COPY(bo_b -> bo_c, 1000 B, RAW_WAIT) -> BARRIER_AFTER_COMPUTE(L0/L1 inv) */
    nvmtl_pm4_gfx11_blit_plan plan;
    nvmtl_pm4_gfx11_blit_plan_init(&plan, 0 /* no tail yet; compute dispatch follows */);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_barrier_before_compute(&plan) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_fill(&plan, bo_a, 65536u, 0x00u, 0) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_copy(&plan, bo_a, bo_b, 65536u, 1) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_copy(&plan, bo_b, bo_c, 1000u, 1) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_barrier_after_compute(&plan, 0) == NVMTL_BLIT_OK);

    size_t est = 0;
    CHECK(nvmtl_pm4_gfx11_blit_estimate_dwords(&plan, &arena, &poison, &est) == NVMTL_BLIT_OK);
    /* Exact calculation:
     *   BARRIER_BEFORE: 2 + 8 = 10
     *   FILL 65536 B: ceil(65536 / 32736) = 3 chunks * 7 = 21
     *   COPY 65536 B: 3 chunks * 7 = 21
     *   COPY 1000 B:  1 chunk  * 7 = 7
     *   BARRIER_AFTER: 8
     *   Total = 10 + 21 + 21 + 7 + 8 = 67 dwords */
    CHECK_EQ_U64(est, 67u);

    uint32_t ib[128];
    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, ib, 128) == NVMTL_PM4_OK);

    size_t emitted = 0;
    CHECK(nvmtl_pm4_gfx11_blit_plan_emit(&cmd, &plan, &arena, &poison, &emitted) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(emitted, est);
    CHECK_EQ_U64(cmd.count_dwords, est);

    /* Append a synthetic compute DISPATCH_DIRECT + proven 2-dword 0xFFFF1000 tail to simulate a mixed
     * blit -> acquire_mem -> compute-ready IB, then validate the entire mixed IB! */
    const uint32_t dispatch_pkt[5] = {
        NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_DIRECT, 4) | NVMTL_PKT3_SHADER_TYPE_BIT,
        16u, 1u, 1u,
        NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_FORCE_START_AT_000 | NVMTL_INIT_CS_W32_EN
    };
    memcpy(&ib[cmd.count_dwords], dispatch_pkt, sizeof dispatch_pkt);
    cmd.count_dwords += 5u;
    ib[cmd.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib[cmd.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;

    nvmtl_blit_ib_stats stats;
    size_t bad_at = 999999;
    /* Without ALLOW_COMPUTE, DISPATCH_DIRECT must be rejected at index 67 */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(ib, cmd.count_dwords,
                                           NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS | NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           &arena, &poison, NULL, &bad_at) == NVMTL_BLIT_ERR_INVALID_IB);
    CHECK_EQ_U64(bad_at, 67u);

    /* With ALLOW_COMPUTE, the whole mixed blit -> acquire_mem -> compute IB walks cleanly */
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(ib, cmd.count_dwords,
                                           NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS |
                                           NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP |
                                           NVMTL_BLIT_VALIDATE_ALLOW_COMPUTE,
                                           &arena, &poison, &stats, &bad_at) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(stats.dma_packets, 7u);
    CHECK_EQ_U32(stats.fill_packets, 3u);
    CHECK_EQ_U32(stats.copy_packets, 4u);
    CHECK_EQ_U32(stats.event_write_packets, 1u);
    CHECK_EQ_U32(stats.acquire_mem_packets, 2u);
    CHECK_EQ_U32(stats.compute_packets, 1u);
    CHECK_EQ_U32(stats.nop_packets, 1u);
    CHECK_EQ_U64(stats.total_dma_bytes, 65536ull + 65536ull + 1000ull);

    /* Plan with VMID A poison address must fail closed without writing any dwords */
    nvmtl_pm4_gfx11_blit_plan bad_plan;
    nvmtl_pm4_gfx11_blit_plan_init(&bad_plan, 1);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_copy(&bad_plan, 0x0000000900001000ull, bo_b, 256u, 0) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_begin(&cmd, ib, 128) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_blit_plan_emit(&cmd, &bad_plan, &arena, &poison, &emitted) == NVMTL_BLIT_ERR_VMID_POISON);
    CHECK_EQ_U32(cmd.count_dwords, 0u);
    CHECK_EQ_U64(emitted, 0u);

    /* Standalone plan with emit_tail_nops=1 */
    nvmtl_pm4_gfx11_blit_plan standalone;
    nvmtl_pm4_gfx11_blit_plan_init(&standalone, 1);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_fill(&standalone, bo_a, 4096u, 0x7Eu, 0) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_plan_add_barrier_after_compute(&standalone, 1) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_blit_estimate_dwords(&standalone, &arena, &poison, &est) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(est, 7u + 8u + 2u);
    CHECK(nvmtl_pm4_begin(&cmd, ib, 128) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_blit_plan_emit(&cmd, &standalone, &arena, &poison, &emitted) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(emitted, est);

    /* P0 nvmtl_native_buf_coh.h state transitions */
    nvmtl_buf_coh src_coh, dst_coh;
    nvmtl_coh_init(&src_coh);
    nvmtl_coh_init(&dst_coh);

    /* Case A: src is RADV-dirty, dst is RADV-dirty with partial overwrite -> BOTH need sync_in */
    nvmtl_coh_mark_radv(&src_coh);
    nvmtl_coh_mark_radv(&dst_coh);
    nvmtl_blit_coh_acquire_result res;
    CHECK(nvmtl_blit_coh_acquire_copy(&src_coh, &dst_coh, 0 /* partial */, &res) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(res.src_need_sync_in, 1u);
    CHECK_EQ_U32(res.dst_need_sync_in, 1u);
    CHECK_EQ_U32(src_coh.in_flight_native_refs, 1u);
    CHECK_EQ_U32(dst_coh.in_flight_native_refs, 1u);
    nvmtl_coh_native_synced(&src_coh);
    nvmtl_coh_native_synced(&dst_coh);
    int free_src = 0, free_dst = 0;
    nvmtl_blit_coh_release_copy(&src_coh, &dst_coh, 1, &free_src, &free_dst);
    CHECK_EQ_U32(src_coh.in_flight_native_refs, 0u);
    CHECK_EQ_U32(dst_coh.in_flight_native_refs, 0u);
    CHECK(dst_coh.state == NVMTL_COH_NATIVE);
    CHECK_EQ_U32(free_src, 0u);
    CHECK_EQ_U32(free_dst, 0u);

    /* Case B: dst is RADV-dirty, FULL overwrite fill -> skips redundant A->B sync_in! */
    nvmtl_coh_mark_radv(&dst_coh);
    const uint64_t prev_sync_in = dst_coh.sync_in_copies;
    int dst_sync = -1;
    CHECK(nvmtl_blit_coh_acquire_fill(&dst_coh, 1 /* full overwrite */, &dst_sync) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(dst_sync, 0u);
    CHECK_EQ_U64(dst_coh.sync_in_copies, prev_sync_in);
    CHECK_EQ_U32(dst_coh.in_flight_native_refs, 1u);
    /* Deferred free while in-flight: must defer until release */
    CHECK_EQ_U32(nvmtl_coh_request_free(&dst_coh), 0u);
    nvmtl_blit_coh_release_fill(&dst_coh, 1, &free_dst);
    CHECK_EQ_U32(free_dst, 1u);
    CHECK(dst_coh.state == NVMTL_COH_NATIVE);

    /* Case C: same-buffer non-overlapping copy (src_coh == dst_coh) acquires only 1 ref */
    nvmtl_coh_init(&src_coh);
    nvmtl_coh_mark_radv(&src_coh);
    CHECK(nvmtl_blit_coh_acquire_copy(&src_coh, &src_coh, 1, &res) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(res.src_need_sync_in, 1u);
    CHECK_EQ_U32(res.dst_need_sync_in, 0u);
    CHECK_EQ_U32(src_coh.in_flight_native_refs, 1u);
    nvmtl_coh_native_synced(&src_coh);
    nvmtl_blit_coh_release_copy(&src_coh, &src_coh, 1, &free_src, &free_dst);
    CHECK_EQ_U32(src_coh.in_flight_native_refs, 0u);
    CHECK(src_coh.state == NVMTL_COH_NATIVE);
}

/* ---- 7. P3B: Env Gate Parsing, Telemetry & Fail-Closed Triggers ---------------------------------------------- */

static void test_p3b_env_gate_and_stats(void)
{
    CHECK(nvmtl_blit_backend_parse(NULL) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(nvmtl_blit_backend_parse("") == NVMTL_BLIT_BACKEND_RADV);
    CHECK(nvmtl_blit_backend_parse("radv") == NVMTL_BLIT_BACKEND_RADV);
    CHECK(nvmtl_blit_backend_parse("Native") == NVMTL_BLIT_BACKEND_RADV);
    CHECK(nvmtl_blit_backend_parse("native ") == NVMTL_BLIT_BACKEND_RADV);
    CHECK(nvmtl_blit_backend_parse("1") == NVMTL_BLIT_BACKEND_RADV);
    CHECK(nvmtl_blit_backend_parse("all") == NVMTL_BLIT_BACKEND_RADV);
    CHECK(nvmtl_blit_backend_parse("native") == NVMTL_BLIT_BACKEND_NATIVE);

    nvmtl_blit_fallback_reason why = NVMTL_BLIT_FB_INELIGIBLE_OP;
    CHECK(nvmtl_blit_backend_select("native_blit_metal_e2e", NULL, &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_NONE);
    CHECK(nvmtl_blit_backend_select("native_blit_metal_e2e", "radv", &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_DISABLED);
    CHECK(nvmtl_blit_backend_select("native_blit_metal_e2e", "native", &why) == NVMTL_BLIT_BACKEND_NATIVE);
    CHECK(why == NVMTL_BLIT_FB_NONE);

    /* Excluded compositor / system processes MUST always stay on RADV even when NVMTL_BLIT_BACKEND=native */
    CHECK(nvmtl_blit_backend_select("WindowServer", "native", &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_EXCLUDED_PROCESS);
    CHECK(nvmtl_blit_backend_select("loginwindow", "native", &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_EXCLUDED_PROCESS);
    CHECK(nvmtl_blit_backend_select("Dock", "native", &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_EXCLUDED_PROCESS);
    CHECK(nvmtl_blit_backend_select("CoreDisplay", "native", &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_EXCLUDED_PROCESS);
    CHECK(nvmtl_blit_backend_select("WindowManager", "native", &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_EXCLUDED_PROCESS);
    CHECK(nvmtl_blit_backend_select(NULL, "native", &why) == NVMTL_BLIT_BACKEND_RADV);
    CHECK(why == NVMTL_BLIT_FB_EXCLUDED_PROCESS);

    /* Fallback reason names non-NULL for all enum values */
    for (int i = 0; i < (int)NVMTL_BLIT_FB_REASON_COUNT; i++) {
        CHECK(nvmtl_blit_fallback_reason_name((nvmtl_blit_fallback_reason)i) != NULL);
    }

    /* Telemetry counters */
    NVMTLNativeBlitStats st;
    nvmtl_native_blit_stats_reset(&st);
    CHECK_EQ_U64(st.blits_native_ok, 0u);
    CHECK_EQ_U64(st.blits_native_fallback, 0u);
    nvmtl_native_blit_stats_note_fallback(&st, NVMTL_BLIT_FB_TILED);
    nvmtl_native_blit_stats_note_fallback(&st, NVMTL_BLIT_FB_TILED);
    nvmtl_native_blit_stats_note_fallback(&st, NVMTL_BLIT_FB_MISSING_GPUVA);
    CHECK_EQ_U64(st.blits_native_fallback, 3u);
    CHECK_EQ_U64(st.blits_native_fallback_reasons[NVMTL_BLIT_FB_TILED], 2u);
    CHECK_EQ_U64(st.blits_native_fallback_reasons[NVMTL_BLIT_FB_MISSING_GPUVA], 1u);
}

/* ---- 8. P3B: 2D Linear Sub-Rect Pitch/Offset Math & Fail-Closed Texture Gates -------------------------------- */

static nvmtl_blit_tex2d_info make_valid_tex2d(uint64_t va, uint64_t buf_size, uint64_t base_off,
                                              uint32_t w, uint32_t h, uint32_t bpp, uint32_t bpr)
{
    nvmtl_blit_tex2d_info t;
    memset(&t, 0, sizeof t);
    t.gpu_va = va;
    t.buf_size = buf_size;
    t.base_offset = base_off;
    t.bytes_per_row = bpr;
    t.width = w;
    t.height = h;
    t.bpp = bpp;
    t.mip_levels = 1u;
    t.array_length = 1u;
    t.sample_count = 1u;
    t.is_2d = 1;
    t.is_linear = 1;
    t.is_compressed = 0;
    t.is_depth_stencil = 0;
    t.format_supported = 1;
    return t;
}

static void test_p3b_tex2d_gates_and_subrect_math(void)
{
    const uint64_t va_a = 0x0000000100000000ull;
    const uint64_t va_b = 0x0000000200000000ull;
    const uint64_t buf_sz = 1ull << 20;

    nvmtl_blit_tex2d_info base = make_valid_tex2d(va_a, buf_sz, 512u, 64u, 32u, 4u, 512u);
    CHECK(nvmtl_blit_check_tex2d_rect(&base, 0, 0, 0, 0, 0, 64, 32, 1) == NVMTL_BLIT_FB_NONE);
    CHECK(nvmtl_blit_check_tex2d_rect(&base, 0, 0, 7, 5, 0, 13, 11, 1) == NVMTL_BLIT_FB_NONE);

    /* Fail-closed trigger: tiled / non-linear */
    nvmtl_blit_tex2d_info tiled = base; tiled.is_linear = 0;
    CHECK(nvmtl_blit_check_tex2d_rect(&tiled, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_TILED);

    /* Fail-closed trigger: mip > 0 and mip_levels > 1 */
    CHECK(nvmtl_blit_check_tex2d_rect(&base, 0, 1, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_MIP_LEVEL);
    nvmtl_blit_tex2d_info mip = base; mip.mip_levels = 4u;
    CHECK(nvmtl_blit_check_tex2d_rect(&mip, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_MIP_LEVEL);

    /* Fail-closed trigger: slice > 0, arrayLength > 1, z != 0, depth != 1 */
    CHECK(nvmtl_blit_check_tex2d_rect(&base, 1, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_ARRAY_SLICE);
    CHECK(nvmtl_blit_check_tex2d_rect(&base, 0, 0, 0, 0, 1, 8, 8, 1) == NVMTL_BLIT_FB_ARRAY_SLICE);
    CHECK(nvmtl_blit_check_tex2d_rect(&base, 0, 0, 0, 0, 0, 8, 8, 2) == NVMTL_BLIT_FB_ARRAY_SLICE);
    nvmtl_blit_tex2d_info arr = base; arr.array_length = 2u;
    CHECK(nvmtl_blit_check_tex2d_rect(&arr, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_ARRAY_SLICE);

    /* Fail-closed trigger: missing VMID B GPUVA */
    nvmtl_blit_tex2d_info nova = base; nova.gpu_va = 0u;
    CHECK(nvmtl_blit_check_tex2d_rect(&nova, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_MISSING_GPUVA);

    /* Fail-closed trigger: multisample, non-2D, compressed, depth-stencil, unsupported format */
    nvmtl_blit_tex2d_info ms = base; ms.sample_count = 4u;
    CHECK(nvmtl_blit_check_tex2d_rect(&ms, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_MULTISAMPLE);
    nvmtl_blit_tex2d_info t3d = base; t3d.is_2d = 0;
    CHECK(nvmtl_blit_check_tex2d_rect(&t3d, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_TEXTURE_TYPE);
    nvmtl_blit_tex2d_info comp = base; comp.is_compressed = 1;
    CHECK(nvmtl_blit_check_tex2d_rect(&comp, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);
    nvmtl_blit_tex2d_info ds = base; ds.is_depth_stencil = 1;
    CHECK(nvmtl_blit_check_tex2d_rect(&ds, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);
    nvmtl_blit_tex2d_info uf = base; uf.format_supported = 0;
    CHECK(nvmtl_blit_check_tex2d_rect(&uf, 0, 0, 0, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);

    /* Fail-closed trigger: OOB rect and undersized backing buffer */
    CHECK(nvmtl_blit_check_tex2d_rect(&base, 0, 0, 60, 0, 0, 8, 8, 1) == NVMTL_BLIT_FB_OVERLAP);
    nvmtl_blit_tex2d_info small = base; small.buf_size = 512u + 31u * 512u + 64u * 4u - 1u;
    CHECK(nvmtl_blit_check_tex2d_rect(&small, 0, 0, 0, 0, 0, 64, 32, 1) == NVMTL_BLIT_FB_OVERLAP);

    /* Exact sub-rect pitch/offset math: Buffer -> 2D Texture (non-contiguous padded strides) */
    nvmtl_blit_2d_span sp;
    CHECK(nvmtl_blit_plan_buf_to_tex2d(va_b, buf_sz, 128u, 100u, 100u * 11u,
                                       &base, 0, 0, 7u, 5u, 0u, 13u, 11u, 1u, &sp) == NVMTL_BLIT_FB_NONE);
    CHECK_EQ_U64(sp.src_va, va_b + 128u);
    CHECK_EQ_U64(sp.dst_va, va_a + 512u + 5u * 512u + 7u * 4u);
    CHECK_EQ_U64(sp.src_stride, 100u);
    CHECK_EQ_U64(sp.dst_stride, 512u);
    CHECK_EQ_U64(sp.row_bytes, 13u * 4u);
    CHECK_EQ_U32(sp.rows, 11u);
    CHECK_EQ_U64(sp.total_bytes, 13u * 4u * 11u);
    CHECK_EQ_U32(sp.contiguous, 0u);

    /* Contiguous fast-path coalescing (row_bytes == src_stride == dst_stride) */
    nvmtl_blit_tex2d_info tight = make_valid_tex2d(va_a, buf_sz, 0u, 64u, 8u, 4u, 256u);
    CHECK(nvmtl_blit_plan_tex2d_to_buf(&tight, 0, 0, 0, 2, 0, 64, 4, 1,
                                       va_b, buf_sz, 1024u, 256u, 0u, &sp) == NVMTL_BLIT_FB_NONE);
    CHECK_EQ_U64(sp.src_va, va_a + 2u * 256u);
    CHECK_EQ_U64(sp.dst_va, va_b + 1024u);
    CHECK_EQ_U64(sp.total_bytes, 4u * 256u);
    CHECK_EQ_U32(sp.contiguous, 1u);

    size_t est = 0;
    CHECK(nvmtl_pm4_gfx11_span2d_estimate_dwords(&sp, 1, &est) == NVMTL_BLIT_OK);
    CHECK_EQ_U64(est, 7u); /* coalesced into ONE single PKT3_DMA_DATA */

    /* Tex2D -> Tex2D format mismatch rejected; overlapping sub-rect rejected */
    nvmtl_blit_tex2d_info dst_tex = make_valid_tex2d(va_b, buf_sz, 0u, 64u, 32u, 4u, 256u);
    CHECK(nvmtl_blit_plan_tex2d_to_tex2d(&base, 0, 0, 0, 0, 0, 8, 8, 1,
                                         &dst_tex, 0, 0, 0, 0, 0, 0 /* mismatch */, &sp) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);
    CHECK(nvmtl_blit_plan_tex2d_to_tex2d(&base, 0, 0, 0, 0, 0, 8, 8, 1,
                                         &base, 0, 0, 4, 4, 0, 1, &sp) == NVMTL_BLIT_FB_OVERLAP);
    CHECK(nvmtl_blit_plan_tex2d_to_tex2d(&base, 0, 0, 0, 0, 0, 8, 8, 1,
                                         &dst_tex, 0, 0, 3, 2, 0, 1, &sp) == NVMTL_BLIT_FB_NONE);
    CHECK_EQ_U64(sp.src_va, va_a + 512u);
    CHECK_EQ_U64(sp.dst_va, va_b + 2u * 256u + 3u * 4u);
    CHECK_EQ_U32(sp.contiguous, 0u);

    /* Multi-row padded span emission + multi-op batching + ACQUIRE_MEM coherency ordering */
    uint32_t ib[256];
    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, ib, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_cs_partial_flush(&cmd) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_emit_mec_acquire_mem(&cmd, NVMTL_BLIT_GCR_FULL_COMPUTE) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, va_a, 256u, 0x3Cu, NVMTL_BLIT_FLAG_NONE) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_emit_span2d(&cmd, &sp, 1 /* raw_wait on row 0 */) == NVMTL_BLIT_OK);
    CHECK(nvmtl_pm4_gfx11_emit_mec_acquire_mem(&cmd, NVMTL_BLIT_GCR_FULL_COMPUTE) == NVMTL_BLIT_OK);
    ib[cmd.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib[cmd.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;

    nvmtl_blit_ib_stats ibs;
    size_t bad_at = 999999;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(ib, cmd.count_dwords,
                                           NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS | NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           NULL, NULL, &ibs, &bad_at) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(ibs.event_write_packets, 1u);
    CHECK_EQ_U32(ibs.acquire_mem_packets, 2u);
    CHECK_EQ_U32(ibs.fill_packets, 1u);
    CHECK_EQ_U32(ibs.copy_packets, 8u); /* 8 rows */
    CHECK_EQ_U32(ibs.nop_packets, 1u);
    /* Verify exact packet order: EVENT_WRITE @ 0, ACQUIRE_MEM @ 2, FILL @ 10, SPAN row0 (RAW_WAIT) @ 17, ACQUIRE_MEM @ 73 */
    CHECK_EQ_U32(ib[0], NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH);
    CHECK_EQ_U32(ib[2], NVMTL_MEC_ACQUIRE_HEADER);
    CHECK_EQ_U32(ib[10], NVMTL_PKT3_DMA_DATA_HEADER);
    CHECK_EQ_U32(ib[11], NVMTL_DMA_W1_MEC_FILL_L2);
    CHECK_EQ_U32(ib[17], NVMTL_PKT3_DMA_DATA_HEADER);
    CHECK_EQ_U32(ib[18], NVMTL_DMA_W1_MEC_COPY_L2);
    CHECK((ib[23] & NVMTL_DMA_W6_RAW_WAIT_BIT) != 0u);
    CHECK((ib[30] & NVMTL_DMA_W6_RAW_WAIT_BIT) == 0u); /* only row 0 has RAW_WAIT */
    CHECK_EQ_U32(ib[73], NVMTL_MEC_ACQUIRE_HEADER);
    CHECK_EQ_U32(ib[80], NVMTL_BLIT_GCR_FULL_COMPUTE);
}

/* ---- 9. Item 145: Cross-Backend Native Blit <-> RADV Ordering & Coherency Regression Tests ------------------- */

typedef struct {
    nvmtl_buf_coh coh;
    uint32_t      radv_mem[64];   /* VMID A backing */
    uint32_t      native_mem[64]; /* VMID B backing (also CPU `contents`) */
} sim_dual_buf;

static void sim_dual_buf_init(sim_dual_buf *b)
{
    memset(b, 0, sizeof *b);
    nvmtl_coh_init(&b->coh);
}

static void sim_native_acquire(sim_dual_buf *b)
{
    /* Mirrors nvmtl_vk_native_buf_acquire: in_flight_radv_refs must already be 0. */
    CHECK_EQ_U32(b->coh.in_flight_radv_refs, 0u);
    const int need = nvmtl_coh_native_acquire(&b->coh);
    if (need) {
        memcpy(b->native_mem, b->radv_mem, sizeof b->native_mem);
        nvmtl_coh_native_synced(&b->coh);
    }
}

static void sim_native_release(sim_dual_buf *b, int gpu_wrote)
{
    (void)nvmtl_coh_native_release(&b->coh, gpu_wrote);
}

static void sim_radv_before(sim_dual_buf *b)
{
    /* Mirrors nvmtl_vk_native_buf_before_radv: in_flight_native_refs must already be 0. */
    CHECK_EQ_U32(b->coh.in_flight_native_refs, 0u);
    const int need = nvmtl_coh_radv_acquire(&b->coh);
    CHECK(need >= 0);
    if (need == 1) {
        memcpy(b->radv_mem, b->native_mem, sizeof b->radv_mem);
        nvmtl_coh_radv_synced(&b->coh);
    }
}

static void sim_radv_after(sim_dual_buf *b, int gpu_wrote)
{
    const int need = nvmtl_coh_radv_release(&b->coh, gpu_wrote);
    if (need) {
        memcpy(b->native_mem, b->radv_mem, sizeof b->native_mem);
        nvmtl_coh_radv_writeback_done(&b->coh);
    }
}

static void test_cross_backend_blit_radv_ordering_and_coherency(void)
{
    /* 1. Decision helper: pure-native stream never drains; pending RADV CB on same queue MUST drain;
     *    mixed CB or uncommitted prior enqueue MUST stay on RADV. */
    nvmtl_blit_queue_order_state qs;
    memset(&qs, 0, sizeof qs);
    CHECK(nvmtl_blit_decide_queue_order(NULL) == NVMTL_BLIT_ORDER_KEEP_ON_RADV);
    CHECK(nvmtl_blit_decide_queue_order(&qs) == NVMTL_BLIT_ORDER_RUN_NATIVE_NOW);

    qs.pending_radv_cbs_on_queue = 1u;
    CHECK(nvmtl_blit_decide_queue_order(&qs) == NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE);

    qs.pending_radv_cbs_on_queue = 0u;
    qs.has_prior_reservation = 1;
    CHECK(nvmtl_blit_decide_queue_order(&qs) == NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE);

    qs.has_prior_reservation = 0;
    qs.has_uncommitted_prior = 1;
    CHECK(nvmtl_blit_decide_queue_order(&qs) == NVMTL_BLIT_ORDER_KEEP_ON_RADV);

    /* Committed pending RADV CB ahead of an uncommitted one still requests drain first. */
    qs.pending_radv_cbs_on_queue = 1u;
    CHECK(nvmtl_blit_decide_queue_order(&qs) == NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE);

    qs.is_mixed_cb_fallback = 1;
    CHECK(nvmtl_blit_decide_queue_order(&qs) == NVMTL_BLIT_ORDER_KEEP_ON_RADV);

    /* 2. Exact Wave 4 Item 145 failure reproduction + fix verification:
     *    CB1: Native CP-DMA fillBuffer(bufA, 0x5A)
     *    CB2: RADV Compute bufB[i] = bufA[i] + 0x11223344 (committed async on same queue!)
     *    CB3: Native CP-DMA copyFromBuffer(bufB -> bufC)
     *
     *    Without the cross-backend queue drain before CB3, CB2 is queued in `nvmtl_pending_buffers`
     *    with `in_flight_radv_refs == 0` on bufB, so CB3 runs immediately and copies 0x00000000.
     *    With `nvmtl_blit_decide_queue_order()` == DRAIN_RADV_THEN_NATIVE, CB3 drains CB2 first:
     *    CB1 completes -> CB2 syncs bufA B->A, runs compute, syncs bufB A->B -> CB3 sees 0x6B7C8D9E! */
    sim_dual_buf bufA, bufB, bufC;
    sim_dual_buf_init(&bufA);
    sim_dual_buf_init(&bufB);
    sim_dual_buf_init(&bufC);

    /* CPU zeroes buffers via `contents` (marks NATIVE). */
    nvmtl_coh_mark_native(&bufA.coh);
    nvmtl_coh_mark_native(&bufB.coh);
    nvmtl_coh_mark_native(&bufC.coh);

    /* CB1 (Native Blit): no pending RADV CBs -> RUN_NATIVE_NOW */
    uint32_t pending_radv_cbs = 0u;
    nvmtl_blit_queue_order_state s1 = { pending_radv_cbs, 0, 0, 0 };
    CHECK(nvmtl_blit_decide_queue_order(&s1) == NVMTL_BLIT_ORDER_RUN_NATIVE_NOW);
    sim_native_acquire(&bufA);
    for (size_t i = 0; i < 64; i++) bufA.native_mem[i] = 0x5A5A5A5Au;
    /* CB1 is still in flight on MEC when CB2 is committed asynchronously! */
    pending_radv_cbs = 1u; /* CB2 queued in nvmtl_pending_buffers (not yet started by worker) */
    CHECK_EQ_U32(bufB.coh.in_flight_radv_refs, 0u); /* exact pre-fix race window! */

    /* CB3 (Native Blit) commit sees pending_radv_cbs == 1 -> MUST drain CB2 before acquiring bufB! */
    nvmtl_blit_queue_order_state s3 = { pending_radv_cbs, 1, 0, 0 };
    CHECK(nvmtl_blit_decide_queue_order(&s3) == NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE);

    /* Draining CB2 waits for CB1 to retire on bufA, executes CB2 on RADV, and writes bufB A->B: */
    sim_native_release(&bufA, 1); /* CB1 retires */
    sim_radv_before(&bufA);       /* B->A copies 0x5A5A5A5A */
    sim_radv_before(&bufB);       /* B->A copies 0x00000000 */
    for (size_t i = 0; i < 64; i++) bufB.radv_mem[i] = bufA.radv_mem[i] + 0x11223344u;
    sim_radv_after(&bufA, 1);
    sim_radv_after(&bufB, 1);     /* A->B copies 0x6B7C8D9E into bufB.native_mem */
    pending_radv_cbs = 0u;        /* CB2 completed */

    /* Now CB3 proceeds natively on VMID B and copies bufB -> bufC */
    nvmtl_blit_queue_order_state s3_after = { pending_radv_cbs, 0, 0, 0 };
    CHECK(nvmtl_blit_decide_queue_order(&s3_after) == NVMTL_BLIT_ORDER_RUN_NATIVE_NOW);
    sim_native_acquire(&bufB);
    sim_native_acquire(&bufC);
    memcpy(bufC.native_mem, bufB.native_mem, sizeof bufC.native_mem);
    sim_native_release(&bufB, 0);
    sim_native_release(&bufC, 1);

    for (size_t i = 0; i < 64; i++) {
        CHECK_EQ_U32(bufC.native_mem[i], 0x6B7C8D9Eu);
    }
    CHECK_EQ_U64(bufA.coh.sync_out_copies, 1u);
    CHECK_EQ_U32(bufA.coh.in_flight_native_refs, 0u);
    CHECK_EQ_U32(bufB.coh.in_flight_native_refs, 0u);
    CHECK_EQ_U32(bufC.coh.in_flight_native_refs, 0u);
    CHECK_EQ_U32(bufB.coh.in_flight_radv_refs, 0u);

    /* 3. Verify that the emitted CP-DMA blit IB itself carries full pre/post L2 writeback+invalidate
     *    barriers (CS_PARTIAL_FLUSH + ACQUIRE_MEM(0xC381) before and ACQUIRE_MEM(0xC381) after) so
     *    RADV (VMID A) and CPU coherence copies always observe coherent DRAM/L2 contents. */
    const uint64_t va_a = 0x0000000100000000ull;
    const uint64_t va_b = 0x0000000100100000ull;
    const uint64_t va_c = 0x0000000100200000ull;
    uint32_t ib1[64], ib3[64];
    nvmtl_pm4_cmd cmd1, cmd3;
    CHECK(nvmtl_pm4_begin(&cmd1, ib1, 64) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd1, va_a, 16384u, 0x5Au,
                                           NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE |
                                           NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE |
                                           NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER) == NVMTL_BLIT_OK);
    ib1[cmd1.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib1[cmd1.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    nvmtl_blit_ib_stats st1;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(ib1, cmd1.count_dwords,
                                           NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS | NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           NULL, NULL, &st1, NULL) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(st1.event_write_packets, 1u);
    CHECK_EQ_U32(st1.acquire_mem_packets, 2u);
    CHECK_EQ_U32(st1.fill_packets, 1u);
    /* Pre-barrier GCR_CNTL at [9] and post-barrier GCR_CNTL at [24] both include GL2_WB | GL2_INV (0xC381). */
    CHECK_EQ_U32(ib1[9], NVMTL_BLIT_GCR_FULL_COMPUTE);
    CHECK((ib1[9] & (NVMTL_GCR_GL2_WB | NVMTL_GCR_GL2_INV)) == (NVMTL_GCR_GL2_WB | NVMTL_GCR_GL2_INV));
    CHECK_EQ_U32(ib1[24], NVMTL_BLIT_GCR_FULL_COMPUTE);
    CHECK((ib1[24] & (NVMTL_GCR_GL2_WB | NVMTL_GCR_GL2_INV)) == (NVMTL_GCR_GL2_WB | NVMTL_GCR_GL2_INV));

    CHECK(nvmtl_pm4_begin(&cmd3, ib3, 64) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_gfx11_emit_copy_buffer(&cmd3, va_b, va_c, 16384u,
                                           NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE |
                                           NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE |
                                           NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER) == NVMTL_BLIT_OK);
    ib3[cmd3.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib3[cmd3.count_dwords++] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    nvmtl_blit_ib_stats st3;
    CHECK(nvmtl_pm4_gfx11_blit_validate_ib(ib3, cmd3.count_dwords,
                                           NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS | NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP,
                                           NULL, NULL, &st3, NULL) == NVMTL_BLIT_OK);
    CHECK_EQ_U32(st3.event_write_packets, 1u);
    CHECK_EQ_U32(st3.acquire_mem_packets, 2u);
    CHECK_EQ_U32(st3.copy_packets, 1u);
    CHECK_EQ_U32(ib3[9], NVMTL_BLIT_GCR_FULL_COMPUTE);
    CHECK_EQ_U32(ib3[24], NVMTL_BLIT_GCR_FULL_COMPUTE);
}

/* ---- 10. Item 125: Unaligned fillBuffer Decomposition & RADV Fallback Coherency Regression Tests ------------- */

static void verify_unaligned_fill_sim(size_t buf_size, size_t offset, size_t length, uint8_t init_byte, uint8_t fill_byte)
{
    nvmtl_blit_fill_plan plan;
    CHECK(nvmtl_blit_plan_unaligned_fill((uint64_t)buf_size, (uint64_t)offset, (uint64_t)length, &plan) == 0);

    /* Alignment invariants on the emitted pieces: */
    CHECK(plan.head_len <= 6u);
    CHECK(plan.tail_len <= 3u);
    if (plan.mid_len > 0u) {
        CHECK_EQ_U64(plan.mid_off & 3u, 0u);
        CHECK_EQ_U64(plan.mid_len & 3u, 0u);
    }
    CHECK_EQ_U64(plan.head_len + plan.mid_len + plan.tail_len, (uint64_t)length);
    CHECK_EQ_U32((uint32_t)plan.needs_staging,
                 (plan.head_len > 0u || plan.tail_len > 0u) ? 1u : 0u);

    /* Simulate GPU execution (head copy + 4B-aligned vkCmdFillBuffer + tail copy) on a fresh buffer. */
    uint8_t *buf = (uint8_t *)malloc(buf_size ? buf_size : 1u);
    CHECK(buf != NULL);
    if (!buf) return;
    memset(buf, init_byte, buf_size);

    uint8_t stage[16];
    memset(stage, fill_byte, sizeof stage);
    if (plan.head_len > 0u) {
        CHECK(plan.head_off + plan.head_len <= buf_size);
        memcpy(buf + plan.head_off, stage, (size_t)plan.head_len);
    }
    if (plan.mid_len > 0u) {
        CHECK(plan.mid_off + plan.mid_len <= buf_size);
        /* Strictly assert 4-byte alignment matching Vulkan vkCmdFillBuffer */
        CHECK(((plan.mid_off | plan.mid_len) & 3u) == 0u);
        memset(buf + plan.mid_off, fill_byte, (size_t)plan.mid_len);
    }
    if (plan.tail_len > 0u) {
        CHECK(plan.tail_off + plan.tail_len <= buf_size);
        memcpy(buf + plan.tail_off, stage, (size_t)plan.tail_len);
    }

    /* Bit-exact check over entire buffer including untouched guard bytes before and after the range. */
    for (size_t i = 0; i < buf_size; i++) {
        const uint8_t exp = (i >= offset && i < offset + length) ? fill_byte : init_byte;
        if (buf[i] != exp) {
            fprintf(stderr, "FAIL unaligned_fill(%zu, %zu, %zu) at byte %zu: got 0x%02X expected 0x%02X\n",
                    buf_size, offset, length, i, buf[i], exp);
            g_failures++;
            break;
        }
        g_checks++;
    }
    free(buf);
}

static void test_unaligned_fill_fallback_and_coherency(void)
{
    /* 1. Exact Wave 5 Test 7 reproduction: buffer size 256, init 0x22, fill range (3, 17) with 0x77.
     *    Expect head=(3,1), mid=(4,16), tail=(0,0) -> byte 3..19 == 0x77, guards 0..2 and 20..255 == 0x22. */
    {
        nvmtl_blit_fill_plan p;
        CHECK(nvmtl_blit_plan_unaligned_fill(256u, 3u, 17u, &p) == 0);
        CHECK_EQ_U32((uint32_t)p.needs_staging, 1u);
        CHECK_EQ_U64(p.head_off, 3u);
        CHECK_EQ_U64(p.head_len, 1u);
        CHECK_EQ_U64(p.mid_off, 4u);
        CHECK_EQ_U64(p.mid_len, 16u);
        CHECK_EQ_U64(p.tail_len, 0u);
        verify_unaligned_fill_sim(256u, 3u, 17u, 0x22u, 0x77u);
    }

    /* 2. Exhaustive matrix of offsets [0..15] and lengths [0..24] inside a 64-byte buffer:
     *    covers aligned fast-path, head-only, tail-only, head+tail with no mid (1..6B), head+mid+tail. */
    for (size_t off = 0; off < 16u; off++) {
        for (size_t len = 0; len <= 24u; len++) {
            verify_unaligned_fill_sim(64u, off, len, 0x22u, 0x77u);
        }
    }

    /* 3. Explicit edge cases: aligned fast path sets needs_staging=0; large multi-chunk unaligned range;
     *    buffer end boundary; single-byte fills; OOB / overflow / NULL fail-closed. */
    {
        nvmtl_blit_fill_plan p;
        CHECK(nvmtl_blit_plan_unaligned_fill(4096u, 16u, 4064u, &p) == 0);
        CHECK_EQ_U32((uint32_t)p.needs_staging, 0u);
        CHECK_EQ_U64(p.mid_off, 16u);
        CHECK_EQ_U64(p.mid_len, 4064u);

        /* Head + large aligned middle + tail: (1, 65537) -> head (1,3), mid (4,65532), tail (65536,2) */
        CHECK(nvmtl_blit_plan_unaligned_fill(70000u, 1u, 65537u, &p) == 0);
        CHECK_EQ_U32((uint32_t)p.needs_staging, 1u);
        CHECK_EQ_U64(p.head_off, 1u);
        CHECK_EQ_U64(p.head_len, 3u);
        CHECK_EQ_U64(p.mid_off, 4u);
        CHECK_EQ_U64(p.mid_len, 65532u);
        CHECK_EQ_U64(p.tail_off, 65536u);
        CHECK_EQ_U64(p.tail_len, 2u);
        verify_unaligned_fill_sim(70000u, 1u, 65537u, 0x11u, 0xA5u);

        /* 6-byte span straddling one 4-byte boundary without a full 4-byte aligned word: (1, 6) -> [1..7) */
        CHECK(nvmtl_blit_plan_unaligned_fill(32u, 1u, 6u, &p) == 0);
        CHECK_EQ_U32((uint32_t)p.needs_staging, 1u);
        CHECK_EQ_U64(p.head_off, 1u);
        CHECK_EQ_U64(p.head_len, 6u);
        CHECK_EQ_U64(p.mid_len, 0u);
        CHECK_EQ_U64(p.tail_len, 0u);
        verify_unaligned_fill_sim(32u, 1u, 6u, 0x33u, 0xCCu);

        /* Flush to end of non-4B-multiple buffer */
        verify_unaligned_fill_sim(19u, 0u, 19u, 0x55u, 0x99u);
        verify_unaligned_fill_sim(19u, 18u, 1u, 0x55u, 0x99u);

        /* Fail-closed checks: NULL out, OOB offset, OOB length, uint64 wrap */
        CHECK(nvmtl_blit_plan_unaligned_fill(256u, 0u, 4u, NULL) == -1);
        CHECK(nvmtl_blit_plan_unaligned_fill(256u, 257u, 1u, &p) == -1);
        CHECK(nvmtl_blit_plan_unaligned_fill(256u, 250u, 7u, &p) == -1);
        CHECK(nvmtl_blit_plan_unaligned_fill(256u, UINT64_MAX - 2u, 4u, &p) == -1);
    }

    /* 4. Dual-VMID coherence check: native blit rejects unaligned fill (NVMTL_BLIT_ERR_UNALIGNED) ->
     *    falls back to RADV (`before_radv` B->A copies 0x22 -> RADV executes decomposed fill ->
     *    `after_radv` A->B copies filled bytes back -> CPU `contents` and subsequent native blit see 0x77). */
    {
        uint32_t ib[32];
        nvmtl_pm4_cmd cmd;
        CHECK(nvmtl_pm4_begin(&cmd, ib, 32) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_gfx11_emit_fill_buffer(&cmd, 0x100000003ull, 17u, 0x77u, NVMTL_BLIT_FLAG_NONE)
              == NVMTL_BLIT_ERR_UNALIGNED);
        CHECK_EQ_U32(cmd.count_dwords, 0u);

        sim_dual_buf buf;
        sim_dual_buf_init(&buf);
        uint8_t *cpu_view = (uint8_t *)buf.native_mem;
        uint8_t *radv_view = (uint8_t *)buf.radv_mem;
        memset(cpu_view, 0x22, sizeof buf.native_mem);
        nvmtl_coh_mark_native(&buf.coh);

        /* RADV fallback runs for unaligned fillBuffer (3, 17) = 0x77 */
        sim_radv_before(&buf);
        nvmtl_blit_fill_plan fp;
        CHECK(nvmtl_blit_plan_unaligned_fill(sizeof buf.radv_mem, 3u, 17u, &fp) == 0);
        if (fp.head_len) memset(radv_view + fp.head_off, 0x77, (size_t)fp.head_len);
        if (fp.mid_len)  memset(radv_view + fp.mid_off,  0x77, (size_t)fp.mid_len);
        if (fp.tail_len) memset(radv_view + fp.tail_off, 0x77, (size_t)fp.tail_len);
        sim_radv_after(&buf, 1);

        for (size_t i = 0; i < sizeof buf.native_mem; i++) {
            const uint8_t exp = (i >= 3u && i < 20u) ? 0x77u : 0x22u;
            CHECK_EQ_U32(cpu_view[i], exp);
        }

        /* Subsequent native blit copy reads from `buf` and sees the exact unaligned fill bytes. */
        sim_dual_buf dst;
        sim_dual_buf_init(&dst);
        sim_native_acquire(&buf);
        sim_native_acquire(&dst);
        memcpy(dst.native_mem, buf.native_mem, sizeof dst.native_mem);
        sim_native_release(&buf, 0);
        sim_native_release(&dst, 1);
        const uint8_t *dst_view = (const uint8_t *)dst.native_mem;
        for (size_t i = 0; i < sizeof dst.native_mem; i++) {
            const uint8_t exp = (i >= 3u && i < 20u) ? 0x77u : 0x22u;
            CHECK_EQ_U32(dst_view[i], exp);
        }
    }
}

int main(void)
{
    test_mesa_constants();
    test_copy_buffers();
    test_fill_buffers();
    test_negative_and_vmid_gates();
    test_validator_corruption_cases();
    test_plan_mixed_sequence_and_coherence();
    test_p3b_env_gate_and_stats();
    test_p3b_tex2d_gates_and_subrect_math();
    test_cross_backend_blit_radv_ordering_and_coherency();
    test_unaligned_fill_fallback_and_coherency();

    printf("test_native_blit: %d checks, %d failures (CPU-only offline ASan+UBSan, 0 GPU submits)\n",
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
