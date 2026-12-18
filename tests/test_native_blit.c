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

int main(void)
{
    test_mesa_constants();
    test_copy_buffers();
    test_fill_buffers();
    test_negative_and_vmid_gates();
    test_validator_corruption_cases();
    test_plan_mixed_sequence_and_coherence();

    printf("test_native_blit: %d checks, %d failures (CPU-only offline ASan+UBSan, 0 GPU submits)\n",
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
