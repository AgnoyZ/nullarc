/*
 * test_native_scratch_heap_sync.c - Synthetic offline unit tests for Item 184
 * (P7-2) Native Metal Core Runtime Foundations:
 *   1. GFX11 dynamic scratch allocator + TMPRING/scratch-base register encoding
 *      and PM4 emission (nvmtl_native_scratch.h/.c)
 *   2. MTLHeap GPUVM sub-allocator with aliasing, coalescing free-list and
 *      EOP-fence deferred retirement (nvmtl_native_heap.h/.c)
 *   3. Cross-queue MTLEvent/MTLSharedEvent/MTLFence timeline state machine,
 *      deadlock detection and GFX11 PM4 emitters (nvmtl_native_sync.h/.c)
 *
 * Strictly offline CPU-only (ASan + UBSan). Zero live GPU submissions.
 * All data is synthetic. MIT licensed.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_scratch.h"
#include "nvmtl_native_heap.h"
#include "nvmtl_native_sync.h"

static int g_failures;
static int g_checks;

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
        fprintf(stderr, "FAIL %s:%d: %s == 0x%08X, expected 0x%08X\n", \
                __FILE__, __LINE__, #a, a_, b_); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
    g_checks++; \
    const uint64_t a_ = (uint64_t)(a), b_ = (uint64_t)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == 0x%llX, expected 0x%llX\n", \
                __FILE__, __LINE__, #a, (unsigned long long)a_, (unsigned long long)b_); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_I32(a, b) do { \
    g_checks++; \
    const int a_ = (int)(a), b_ = (int)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == %d, expected %d\n", \
                __FILE__, __LINE__, #a, a_, b_); \
        g_failures++; \
    } \
} while (0)

/* ============================================================================================================== */
/* Pillar 1: GFX11 dynamic scratch                                                                                */
/* ============================================================================================================== */

static void test_scratch(void) {
    nvmtl_scratch_gpu_info gpu;
    CHECK_EQ_I32(nvmtl_scratch_status_name(NVMTL_SCRATCH_OK) != NULL, 1);
    CHECK_EQ_I32(nvmtl_scratch_gpu_info_phoenix(NULL), NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_gpu_info_phoenix(&gpu), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(gpu.max_se, NVMTL_SCRATCH_PHOENIX_MAX_SE);
    CHECK_EQ_U32(gpu.max_cu, NVMTL_SCRATCH_PHOENIX_MAX_CU);
    CHECK_EQ_U32(gpu.simd_per_cu, NVMTL_SCRATCH_PHOENIX_SIMD_PER_CU);
    CHECK_EQ_U32(gpu.max_waves_per_simd, NVMTL_SCRATCH_PHOENIX_MAX_WAVES_PER_SIMD);
    CHECK_EQ_U32(gpu.wavesize_granularity, 256u);
    CHECK_EQ_U32(gpu.wavesize_granularity_shift, 8u);
    CHECK_EQ_U32(gpu.max_wavesize_256b, 0x7FFFu);
    CHECK_EQ_U64(gpu.max_budget_bytes, 256ull * 1024ull * 1024ull);
    CHECK_EQ_U32(nvmtl_scratch_max_waves(&gpu), 384u);
    CHECK_EQ_U32(nvmtl_scratch_max_waves(NULL), 0u);

    /* Exact GFX11 register offsets and PM4 indices. */
    CHECK_EQ_U32(NVMTL_SCRATCH_R_0286E8_SPI_TMPRING_SIZE, 0x286E8u);
    CHECK_EQ_U32(NVMTL_SCRATCH_R_0286EC_SPI_GFX_SCRATCH_BASE_LO, 0x286ECu);
    CHECK_EQ_U32(NVMTL_SCRATCH_R_0286F0_SPI_GFX_SCRATCH_BASE_HI, 0x286F0u);
    CHECK_EQ_U32(NVMTL_SCRATCH_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO, 0xB840u);
    CHECK_EQ_U32(NVMTL_SCRATCH_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI, 0xB844u);
    CHECK_EQ_U32(NVMTL_SCRATCH_R_00B860_COMPUTE_TMPRING_SIZE, 0xB860u);
    CHECK_EQ_U32(NVMTL_SCRATCH_CTX_IDX_SPI_TMPRING_SIZE, 0x1BAu);
    CHECK_EQ_U32(NVMTL_SCRATCH_SH_IDX_COMPUTE_SCRATCH_BASE_LO, 0x210u);
    CHECK_EQ_U32(NVMTL_SCRATCH_SH_IDX_COMPUTE_SCRATCH_BASE_HI, 0x211u);
    CHECK_EQ_U32(NVMTL_SCRATCH_SH_IDX_COMPUTE_TMPRING_SIZE, 0x218u);
    CHECK_EQ_U32(NVMTL_SCRATCH_TMPRING_WAVES_MASK, 0x00000FFFu);
    CHECK_EQ_U32(NVMTL_SCRATCH_TMPRING_WAVESIZE_MASK, 0x07FFF000u);
    CHECK_EQ_U32(NVMTL_SCRATCH_TMPRING_WAVESIZE_MAX, 0x7FFFu);
    CHECK_EQ_U32(NVMTL_SCRATCH_PKT3_SET_CONTEXT_REG_N4, 0xC0036900u);
    CHECK_EQ_U32(NVMTL_SCRATCH_PKT3_SET_SH_REG_N3_MEC, 0xC0027602u);
    CHECK_EQ_U32(NVMTL_SCRATCH_PKT3_SET_SH_REG_N2_MEC, 0xC0017602u);
    CHECK_EQ_U32(NVMTL_SCRATCH_TMPRING_WAVES(0x180u), 0x180u);
    CHECK_EQ_U32(NVMTL_SCRATCH_TMPRING_WAVESIZE(0x81u), 0x00081000u);
    CHECK_EQ_U32(NVMTL_SCRATCH_TMPRING_G_WAVES(0x00081180u), 0x180u);
    CHECK_EQ_U32(NVMTL_SCRATCH_TMPRING_G_WAVESIZE(0x00081180u), 0x81u);

    /* Alignment and Mesa odd-stride encoding. */
    uint32_t aligned = 0u, stride = 0u;
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(1u, &aligned), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(aligned, 256u);
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(256u, &aligned), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(aligned, 256u);
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(257u, &aligned), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(aligned, 512u);
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(0u, &aligned), NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(1024u, NULL), NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(0x7FFE01u, &aligned), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(aligned, 0x7FFF00u);
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(0x7FFF01u, &aligned), NVMTL_SCRATCH_ERR_WAVESIZE);
    CHECK_EQ_I32(nvmtl_scratch_align_wavesize(0x800000u, &aligned), NVMTL_SCRATCH_ERR_WAVESIZE);

    CHECK_EQ_U32(NVMTL_SCRATCH_MAX_STRIDE_BYTES, 0x7FFF00u);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(256u, &stride), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(stride, 0x100u);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(512u, &stride), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(stride, 0x300u);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(1024u, &stride), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(stride, 0x500u);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(32768u, &stride), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(stride, 0x8100u);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(0u, &stride), NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(300u, &stride), NVMTL_SCRATCH_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(0x7FFE00u, &stride), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(stride, 0x7FFF00u);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(0x7FFF00u, &stride), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(stride, 0x7FFF00u);
    CHECK_EQ_I32(nvmtl_scratch_encoded_stride(0x800000u, &stride), NVMTL_SCRATCH_ERR_WAVESIZE);

    /* TMPRING_SIZE encoding. */
    uint32_t tmpring = 0u, waves_enc = 0u;
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(NULL, 256u, 0u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(tmpring, 0x00001180u); /* WAVESIZE=1, WAVES=384 */
    CHECK_EQ_U32(waves_enc, 384u);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 512u, 128u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(tmpring, 0x00003080u); /* WAVESIZE=3, WAVES=128 */
    CHECK_EQ_U32(waves_enc, 128u);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 1024u, 64u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(tmpring, 0x00005040u); /* WAVESIZE=5, WAVES=64 */
    CHECK_EQ_U32(waves_enc, 64u);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 32768u, 0u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(tmpring, 0x00081180u); /* WAVESIZE=0x81, WAVES=384 */
    CHECK_EQ_U32(waves_enc, 384u);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 0u, 64u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 300u, 64u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 512u, 385u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_WAVES);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 0x100000u, 384u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_BUDGET);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu, 512u, 64u, NULL, &waves_enc),
                 NVMTL_SCRATCH_ERR_ARG);

    /* Multi-SE per-SE WAVES division. */
    nvmtl_scratch_gpu_info gpu2 = gpu;
    gpu2.max_se = 2u;
    CHECK_EQ_U32(nvmtl_scratch_max_waves(&gpu2), 768u);
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu2, 512u, 512u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(waves_enc, 256u);
    CHECK_EQ_U32(tmpring, 0x00003100u); /* WAVESIZE=3, WAVES=256 */
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&gpu2, 512u, 1u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_WAVES);
    nvmtl_scratch_gpu_info badgpu = gpu;
    badgpu.max_se = 0u;
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&badgpu, 256u, 0u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_CONFIG);
    badgpu = gpu;
    badgpu.wavesize_granularity = 128u;
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&badgpu, 256u, 0u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_CONFIG);
    badgpu = gpu;
    badgpu.max_wavesize_256b = 0x8000u;
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&badgpu, 256u, 0u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_CONFIG);
    badgpu = gpu;
    badgpu.max_cu = 128u; /* 128*2*16 = 4096 waves > 12-bit WAVES max per SE */
    CHECK_EQ_I32(nvmtl_scratch_encode_tmpring(&badgpu, 256u, 0u, &tmpring, &waves_enc),
                 NVMTL_SCRATCH_ERR_CONFIG);

    /* Required backing bytes and budget checks. */
    uint64_t req = 0ull;
    uint32_t st_stride = 0u, st_waves = 0u;
    CHECK_EQ_I32(nvmtl_scratch_required_bytes(NULL, 512u, 128u, &req, &st_stride, &st_waves),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(req, 0x18000ull);
    CHECK_EQ_U32(st_stride, 0x300u);
    CHECK_EQ_U32(st_waves, 128u);
    CHECK_EQ_I32(nvmtl_scratch_required_bytes(&gpu, 512u, 0u, &req, &st_stride, &st_waves),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(req, 384ull * 0x300ull);
    CHECK_EQ_I32(nvmtl_scratch_required_bytes(&gpu, 0x80000u, 0u, &req, &st_stride, &st_waves),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(req, 384ull * 0x80100ull);
    CHECK_EQ_I32(nvmtl_scratch_required_bytes(&gpu, 0x100000u, 0u, &req, &st_stride, &st_waves),
                 NVMTL_SCRATCH_ERR_BUDGET);

    /* Scratch base VA encoding. */
    uint32_t lo = 0u, hi = 0u;
    CHECK_EQ_I32(nvmtl_scratch_encode_base_va(0x00001234567800ull, &lo, &hi),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(lo, 0x12345678u);
    CHECK_EQ_U32(hi, 0x00u); /* bits [47:40] of 0x0000_1234_5678_00 */
    CHECK_EQ_I32(nvmtl_scratch_encode_base_va(0xFFFF800012345000ull, &lo, &hi),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(lo, 0x00123450u);
    CHECK_EQ_U32(hi, 0x80u);
    lo = 0xAAAA5555u; hi = 0xBBBBu;
    CHECK_EQ_I32(nvmtl_scratch_encode_base_va(0x1001ull, &lo, &hi), NVMTL_SCRATCH_ERR_ALIGN);
    CHECK_EQ_U32(lo, 0u);
    CHECK_EQ_U32(hi, 0u);
    CHECK_EQ_I32(nvmtl_scratch_encode_base_va(0ull, &lo, &hi), NVMTL_SCRATCH_ERR_VA_ZERO);
    CHECK_EQ_I32(nvmtl_scratch_encode_base_va(0xFFFF000000000000ull, &lo, &hi),
                 NVMTL_SCRATCH_ERR_VA_ZERO);
    CHECK_EQ_I32(nvmtl_scratch_encode_base_va(0x1000ull, NULL, &hi), NVMTL_SCRATCH_ERR_ARG);

    /* Allocator lifecycle. */
    nvmtl_scratch_allocator a;
    memset(&a, 0, sizeof(a));
    CHECK_EQ_I32(nvmtl_scratch_init(NULL, NULL), NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_init(&a, &badgpu), NVMTL_SCRATCH_ERR_CONFIG);
    CHECK_EQ_I32(nvmtl_scratch_init(&a, NULL), NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(a.budget_bytes, 256ull * 1024ull * 1024ull);
    CHECK_EQ_I32(nvmtl_scratch_set_budget(&a, 0ull), NVMTL_SCRATCH_ERR_BUDGET);
    CHECK_EQ_I32(nvmtl_scratch_set_budget(&a, 256ull * 1024ull * 1024ull + 1ull),
                 NVMTL_SCRATCH_ERR_BUDGET);
    CHECK_EQ_I32(nvmtl_scratch_set_budget(&a, 0x20000ull), NVMTL_SCRATCH_OK);

    nvmtl_scratch_binding b;
    memset(&b, 0xAA, sizeof(b));
    CHECK_EQ_I32(nvmtl_scratch_acquire(NULL, 512u, 128u, 0x1000000000ull, 0x18000ull, 1ull, &b),
                 NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0x1000000000ull, 0x18000ull, 1ull, NULL),
                 NVMTL_SCRATCH_ERR_ARG);

    /* Scratch-disabled binding: no active BO created, zero encoding emitted. */
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 0u, 0u, 0ull, 0ull, 0ull, &b), NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(b.enabled, 0);
    CHECK_EQ_U64(b.tmpring_word, 0u);
    nvmtl_scratch_get_stats(&a, NULL);
    nvmtl_scratch_stats stats;
    nvmtl_scratch_get_stats(&a, &stats);
    CHECK_EQ_I32(stats.active, 0);
    CHECK_EQ_U64(stats.grow_count, 0u);

    /* First real acquire: 512 B/wave, 128 waves -> 0x18000 BO. */
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0ull, 0x18000ull, 1ull, &b),
                 NVMTL_SCRATCH_ERR_VA_ZERO);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0x1000000001ull, 0x18000ull, 1ull, &b),
                 NVMTL_SCRATCH_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0x1000000000ull, 0x17FFFULL, 1ull, &b),
                 NVMTL_SCRATCH_ERR_TOO_SMALL);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0x1000000000ull, 0x20001ull, 1ull, &b),
                 NVMTL_SCRATCH_ERR_BUDGET);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0x1000000000ull, 0x18000ull, 0ull, &b),
                 NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(stats.active, 0);

    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0x1000000000ull, 0x18000ull, 1ull, &b),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(b.enabled, 1);
    CHECK_EQ_I32(b.grew, 1);
    CHECK_EQ_U64(b.va, 0x1000000000ull);
    CHECK_EQ_U64(b.bo_size_bytes, 0x18000ull);
    CHECK_EQ_U32(b.bytes_per_wave, 512u);
    CHECK_EQ_U32(b.stride_bytes, 0x300u);
    CHECK_EQ_U32(b.waves, 128u);
    CHECK_EQ_U32(b.waves_per_se, 128u);
    CHECK_EQ_U32(b.tmpring_word, 0x00003080u);
    CHECK_EQ_U32(b.base_lo, 0x10000000u);
    CHECK_EQ_U32(b.base_hi, 0u);

    /* High-water reuse: smaller request reuses the existing BO without shrinking. */
    nvmtl_scratch_binding b_reuse;
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 256u, 128u, 0ull, 0ull, 2ull, &b_reuse),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(b_reuse.grew, 0);
    CHECK_EQ_U64(b_reuse.va, b.va);
    CHECK_EQ_U32(b_reuse.stride_bytes, 0x300u);
    CHECK_EQ_U32(b_reuse.tmpring_word, 0x00003080u); /* wavesize/stride not shrunk */
    CHECK_EQ_U64(a.active.bound_fence, 2ull);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 64u, 0ull, 0ull, 2ull, &b_reuse),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(b_reuse.grew, 0);
    CHECK_EQ_U32(b_reuse.waves, 128u); /* WAVES not shrunk */
    CHECK_EQ_U32(b_reuse.waves_per_se, 128u);

    /* Grow: 1024 B/wave, 192 waves -> stride 0x500, required 0x3C000. */
    CHECK_EQ_I32(nvmtl_scratch_set_budget(&a, 0x400000ull), NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(stats.grow_count, 0);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 1024u, 192u, 0x1000001000ull, 0x3C000ull, 3ull, &b),
                 NVMTL_SCRATCH_ERR_ALIAS);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 1024u, 192u, 0x2000000000ull, 0x2000000001ull, 3ull, &b),
                 NVMTL_SCRATCH_ERR_BUDGET);
    nvmtl_scratch_get_stats(&a, &stats);
    CHECK_EQ_U64(stats.grow_count, 1u);
    CHECK_EQ_U64(stats.reuse_count, 2u);

    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 1024u, 192u, 0x2000000000ull, 0x3C000ull, 3ull, &b),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(b.grew, 1);
    CHECK_EQ_U64(b.va, 0x2000000000ull);
    CHECK_EQ_U32(b.stride_bytes, 0x500u);
    CHECK_EQ_U32(b.waves, 192u);
    CHECK_EQ_U32(b.tmpring_word, 0x000050C0u);
    CHECK_EQ_U32(a.retired_count, 1u);
    CHECK_EQ_U64(a.retired[0].retire_fence, 2ull);
    CHECK_EQ_U64(a.retired_pending_bytes, 0x18000ull);
    CHECK_EQ_U64(a.freed_bo_count, 0u);

    /* Reuse the grown BO at fence 4 raises active bound_fence to 4. */
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 100u, 0ull, 0ull, 4ull, &b_reuse),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(b_reuse.grew, 0);
    CHECK_EQ_U64(b_reuse.va, 0x2000000000ull);
    CHECK_EQ_U32(b_reuse.stride_bytes, 0x500u);
    CHECK_EQ_U32(b_reuse.tmpring_word, 0x000050C0u);
    CHECK_EQ_U64(a.active.bound_fence, 4ull);

    /* Retired BO VA cannot be reused until its fence completes. */
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 2048u, 64u, 0x1000000000ull, 0x24000ull, 5ull, &b),
                 NVMTL_SCRATCH_ERR_ALIAS);

    /* complete(1) < retired retire_fence 2: nothing freed yet. */
    CHECK_EQ_I32(nvmtl_scratch_complete(&a, 1ull), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(a.retired_count, 1u);
    CHECK_EQ_U64(a.retired_pending_bytes, 0x18000ull);
    CHECK_EQ_U64(a.freed_bo_count, 0u);
    /* complete(2): retires the first BO only (active still live). */
    CHECK_EQ_I32(nvmtl_scratch_complete(&a, 2ull), NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(a.retired_count, 0u);
    CHECK_EQ_U64(a.retired_pending_bytes, 0ull);
    CHECK_EQ_U64(a.freed_bo_count, 1u);
    /* Monotonic complete: a lower fence never regresses completed_fence. */
    CHECK_EQ_I32(nvmtl_scratch_complete(&a, 1ull), NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(a.completed_fence, 2ull);

    /* Now the retired BO's VA is free and can back the next grow. */
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 2048u, 64u, 0x1000000000ull, 0x24000ull, 5ull, &b),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(b.grew, 1);
    CHECK_EQ_U32(b.stride_bytes, 0x900u);
    CHECK_EQ_U32(b.waves, 64u);
    CHECK_EQ_U32(b.tmpring_word, 0x00009040u);
    CHECK_EQ_U32(a.retired_count, 1u);
    CHECK_EQ_U64(a.retired[0].retire_fence, 4ull);
    CHECK_EQ_U64(a.retired_pending_bytes, 0x3C000ull);
    CHECK_EQ_U64(a.grow_count, 3u);
    CHECK_EQ_U64(a.reuse_count, 3u);
    nvmtl_scratch_get_stats(&a, &stats);
    CHECK_EQ_U64(stats.peak_live_bytes, 0x3C000ull + 0x24000ull);
    CHECK_EQ_U32(stats.max_waves_seen, 192u);
    CHECK_EQ_U32(stats.max_stride_bytes_seen, 0x900u);
    CHECK_EQ_U64(stats.completed_fence, 2ull);

    /* PM4 emission: exact GFX11 graphics and compute scratch sequences. */
    nvmtl_scratch_binding pb;
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0ull, 0ull, 0ull, &pb),
                 NVMTL_SCRATCH_ERR_ARG); /* reuse still requires a nonzero fence */
    CHECK_EQ_I32(nvmtl_scratch_init(&a, NULL), NVMTL_SCRATCH_OK);
    CHECK_EQ_I32(nvmtl_scratch_acquire(&a, 512u, 128u, 0x121234567800ull, 0x18000ull, 1ull, &pb),
                 NVMTL_SCRATCH_OK);
    CHECK_EQ_U32(pb.base_lo, 0x12345678u);
    CHECK_EQ_U32(pb.base_hi, 0x12u);
    CHECK_EQ_U32(pb.tmpring_word, 0x00003080u);

    uint32_t buf[8];
    size_t n = 123u;
    for (size_t i = 0; i < 8u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_scratch_emit_gfx_config(NULL, buf, 8u, &n), NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_emit_gfx_config(&pb, NULL, 8u, &n), NVMTL_SCRATCH_ERR_ARG);
    CHECK_EQ_I32(nvmtl_scratch_emit_gfx_config(&pb, buf, 4u, &n), NVMTL_SCRATCH_ERR_CAPACITY);
    CHECK_EQ_U64(n, 0u);
    for (size_t i = 0; i < 8u; i++) CHECK_EQ_U32(buf[i], 0xDEADBEEFu);

    CHECK_EQ_I32(nvmtl_scratch_emit_gfx_config(&pb, buf, 8u, &n), NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(n, 5u);
    CHECK_EQ_U32(buf[0], 0xC0036900u);
    CHECK_EQ_U32(buf[1], 0x000001BAu);
    CHECK_EQ_U32(buf[2], 0x00003080u);
    CHECK_EQ_U32(buf[3], 0x12345678u);
    CHECK_EQ_U32(buf[4], 0x00000012u);
    CHECK_EQ_U32(buf[5], 0xDEADBEEFu); /* untouched tail */

    for (size_t i = 0; i < 8u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_scratch_emit_compute_config(&pb, buf, 6u, &n),
                 NVMTL_SCRATCH_ERR_CAPACITY);
    CHECK_EQ_U64(n, 0u);
    for (size_t i = 0; i < 8u; i++) CHECK_EQ_U32(buf[i], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_scratch_emit_compute_config(&pb, buf, 8u, &n), NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(n, 7u);
    CHECK_EQ_U32(buf[0], 0xC0027602u);
    CHECK_EQ_U32(buf[1], 0x00000210u);
    CHECK_EQ_U32(buf[2], 0x12345678u);
    CHECK_EQ_U32(buf[3], 0x00000012u);
    CHECK_EQ_U32(buf[4], 0xC0017602u);
    CHECK_EQ_U32(buf[5], 0x00000218u);
    CHECK_EQ_U32(buf[6], 0x00003080u);

    /* Disabled binding clears scratch state with zeros. */
    nvmtl_scratch_binding dis;
    memset(&dis, 0, sizeof(dis));
    for (size_t i = 0; i < 8u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_scratch_emit_gfx_config(&dis, buf, 8u, &n), NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(n, 5u);
    CHECK_EQ_U32(buf[0], 0xC0036900u);
    CHECK_EQ_U32(buf[1], 0x000001BAu);
    CHECK_EQ_U32(buf[2], 0u);
    CHECK_EQ_U32(buf[3], 0u);
    CHECK_EQ_U32(buf[4], 0u);
    for (size_t i = 0; i < 8u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_scratch_emit_compute_config(&dis, buf, 8u, &n), NVMTL_SCRATCH_OK);
    CHECK_EQ_U64(n, 7u);
    CHECK_EQ_U32(buf[0], 0xC0027602u);
    CHECK_EQ_U32(buf[1], 0x00000210u);
    CHECK_EQ_U32(buf[2], 0u);
    CHECK_EQ_U32(buf[3], 0u);
    CHECK_EQ_U32(buf[4], 0xC0017602u);
    CHECK_EQ_U32(buf[5], 0x00000218u);
    CHECK_EQ_U32(buf[6], 0u);

    /* Tampered bindings fail closed without touching output. */
    nvmtl_scratch_binding badb = pb;
    badb.va = 0x1234567801ull;
    for (size_t i = 0; i < 8u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_scratch_emit_gfx_config(&badb, buf, 8u, &n), NVMTL_SCRATCH_ERR_ALIGN);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    badb = pb;
    badb.tmpring_word = 0x80000000u;
    CHECK_EQ_I32(nvmtl_scratch_emit_compute_config(&badb, buf, 8u, &n),
                 NVMTL_SCRATCH_ERR_WAVESIZE);
    CHECK_EQ_U64(n, 0u);
    badb = pb;
    badb.tmpring_word = 0x00001000u; /* WAVES=0 */
    CHECK_EQ_I32(nvmtl_scratch_emit_compute_config(&badb, buf, 8u, &n),
                 NVMTL_SCRATCH_ERR_WAVES);
    badb = pb;
    badb.tmpring_word = 0x00000180u; /* WAVESIZE=0 */
    CHECK_EQ_I32(nvmtl_scratch_emit_gfx_config(&badb, buf, 8u, &n),
                 NVMTL_SCRATCH_ERR_WAVESIZE);

    /* Deferred retirement queue capacity (16) and recovery. */
    nvmtl_scratch_allocator r;
    CHECK_EQ_I32(nvmtl_scratch_init(&r, NULL), NVMTL_SCRATCH_OK);
    uint64_t pending_expect = 0ull;
    uint64_t prev_bo_size = 0ull;
    for (uint32_t i = 0; i < NVMTL_SCRATCH_MAX_RETIRED + 1u; i++) {
        nvmtl_scratch_binding rb;
        uint64_t va = 0x3000000000ull + (uint64_t)i * 0x400000ull;
        uint32_t bpw = 512u + 512u * i; /* strictly increasing stride each grow */
        uint64_t need = 0ull;
        CHECK_EQ_I32(nvmtl_scratch_required_bytes(NULL, bpw, 128u, &need, NULL, NULL),
                     NVMTL_SCRATCH_OK);
        if (i > 0u) pending_expect += prev_bo_size;
        CHECK_EQ_I32(nvmtl_scratch_acquire(&r, bpw, 128u, va, need, (uint64_t)i + 1ull, &rb),
                     NVMTL_SCRATCH_OK);
        CHECK_EQ_I32(rb.grew, 1);
        CHECK_EQ_U64(r.retired_pending_bytes, pending_expect);
        prev_bo_size = need;
    }
    CHECK_EQ_U32(r.retired_count, NVMTL_SCRATCH_MAX_RETIRED);
    CHECK_EQ_U64(r.grow_count, NVMTL_SCRATCH_MAX_RETIRED + 1u);
    {
        uint64_t need = 0ull;
        uint32_t bpw = 512u + 512u * (NVMTL_SCRATCH_MAX_RETIRED + 1u);
        CHECK_EQ_I32(nvmtl_scratch_required_bytes(NULL, bpw, 128u, &need, NULL, NULL),
                     NVMTL_SCRATCH_OK);
        nvmtl_scratch_binding rb;
        CHECK_EQ_I32(nvmtl_scratch_acquire(&r, bpw, 128u, 0x4000000000ull, need,
                                           NVMTL_SCRATCH_MAX_RETIRED + 2ull, &rb),
                     NVMTL_SCRATCH_ERR_RETIRED_FULL);
        CHECK_EQ_U32(r.retired_count, NVMTL_SCRATCH_MAX_RETIRED);
        CHECK_EQ_U64(r.grow_count, NVMTL_SCRATCH_MAX_RETIRED + 1u);
        CHECK_EQ_I32(nvmtl_scratch_complete(&r, NVMTL_SCRATCH_MAX_RETIRED + 1u),
                     NVMTL_SCRATCH_OK);
        CHECK_EQ_U32(r.retired_count, 0u);
        CHECK_EQ_U64(r.retired_pending_bytes, 0ull);
        CHECK_EQ_U64(r.freed_bo_count, NVMTL_SCRATCH_MAX_RETIRED);
        CHECK_EQ_I32(nvmtl_scratch_acquire(&r, bpw, 128u, 0x4000000000ull, need,
                                           NVMTL_SCRATCH_MAX_RETIRED + 2ull, &rb),
                     NVMTL_SCRATCH_OK);
        CHECK_EQ_I32(rb.grew, 1);
        CHECK_EQ_U32(r.retired_count, 0u); /* previous active fence <= completed */
        CHECK_EQ_U64(r.freed_bo_count, NVMTL_SCRATCH_MAX_RETIRED + 1u);
    }
}

/* ============================================================================================================== */
/* Pillar 2: MTLHeap GPUVM sub-allocator                                                                          */
/* ============================================================================================================== */

static void test_heap(void) {
    CHECK_EQ_I32(nvmtl_heap_status_name(NVMTL_HEAP_OK) != NULL, 1);
    nvmtl_heap *h = (nvmtl_heap *)calloc(1u, sizeof(*h));
    CHECK(h != NULL);
    if (h == NULL) return;

    nvmtl_heap_alloc_info rec;
    CHECK_EQ_I32(nvmtl_heap_init(NULL, 0x1000000000ull, 0x1000ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_ERR_ARG);
    CHECK_EQ_I32(nvmtl_heap_init(h, 0ull, 0x1000ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x180ull, 0x1000ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x1000000000ull, 0ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x1000000000ull, 0x180ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_init(h, 0xFFFFFFFFFFFFFF00ull, 0x200ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_ERR_OVERFLOW);
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x1000000000ull, 0x1000ull, (nvmtl_heap_type)2),
                 NVMTL_HEAP_ERR_ARG);
    CHECK_EQ_I32(nvmtl_heap_validate(NULL), NVMTL_HEAP_ERR_ARG);

    /* ---- Automatic heap: 4096 bytes, alignment, coalescing, fragmentation ---- */
    const uint64_t base = 0x1000000000ull;
    const uint64_t total = 4096ull;
    CHECK_EQ_I32(nvmtl_heap_init(h, base, total, NVMTL_HEAP_TYPE_AUTOMATIC), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    nvmtl_heap_stats st;
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.total_bytes, total);
    CHECK_EQ_U64(st.free_bytes, total);
    CHECK_EQ_U64(st.used_bytes, 0u);
    CHECK_EQ_U64(st.deferred_bytes, 0u);
    CHECK_EQ_U64(st.free_extent_count, 1u);
    CHECK_EQ_U64(st.largest_free_bytes, total);
    CHECK_EQ_U64(st.completed_fence, 0u);

    /* Invalid argument and alignment validation. */
    memset(&rec, 0xAA, sizeof(rec));
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 128u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_U64(rec.id, 0u);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 0u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 0x20000u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 384u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 0u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_RANGE);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 256u, (nvmtl_heap_hazard_mode)2, 0ull, &rec),
                 NVMTL_HEAP_ERR_ARG);
    CHECK_EQ_I32(nvmtl_heap_alloc(NULL, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_ARG);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, UINT64_MAX, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_OVERFLOW);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, total + 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_OOM);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.oom_count, 1u);
    CHECK_EQ_U64(st.reject_count, 7u);
    CHECK_EQ_U64(st.alloc_count, 0u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* Alignment preservation: 64 KiB spans 16 heap-equivalents; use a larger heap. */
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x2000000000ull, 0x40000ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_OK);
    nvmtl_heap_alloc_info a1, a2, a3, a4;
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 300u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &a1),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U32(a1.id, 1u);
    CHECK_EQ_U64(a1.offset, 0u);
    CHECK_EQ_U64(a1.va, 0x2000000000ull);
    CHECK_EQ_U64(a1.requested_size, 300u);
    CHECK_EQ_U64(a1.size, 512u);
    CHECK_EQ_U32(a1.align, 256u);
    CHECK_EQ_I32(a1.placement, 0);
    CHECK_EQ_I32(a1.aliased, 0);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 1024u, 65536u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &a2),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(a2.offset, 65536u);
    CHECK_EQ_U64(a2.va, 0x2000010000ull);
    CHECK_EQ_U64(a2.size, 1024u);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 512u, 4096u, NVMTL_HEAP_HAZARD_UNTRACKED, 0ull, &a3),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(a3.offset, 4096u);
    CHECK_EQ_U32(a3.hazard, NVMTL_HEAP_HAZARD_UNTRACKED);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 512u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &a4),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(a4.offset, 512u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.used_bytes, 512u + 1024u + 512u + 512u);
    CHECK_EQ_U64(st.free_bytes, 0x40000ull - st.used_bytes);
    CHECK_EQ_U64(st.peak_bytes, st.used_bytes);
    CHECK_EQ_U64(st.live_alloc_count, 4u);

    /* Automatic heap cannot placement-overlay non-aliasable memory. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 512u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_OVERLAP);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 512u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_OVERLAP);
    CHECK_EQ_U32(rec.id, 0u);

    /* Lookup / use monotonicity. */
    nvmtl_heap_alloc_info looked;
    CHECK_EQ_I32(nvmtl_heap_lookup(h, a1.id, &looked), NVMTL_HEAP_OK);
    CHECK_EQ_U64(looked.offset, a1.offset);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, 999u, &looked), NVMTL_HEAP_ERR_NOT_FOUND);
    CHECK_EQ_I32(nvmtl_heap_use(h, a1.id, 0ull), NVMTL_HEAP_ERR_ARG);
    CHECK_EQ_I32(nvmtl_heap_use(h, a1.id, 5ull), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_use(h, a1.id, 3ull), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, a1.id, &looked), NVMTL_HEAP_OK);
    CHECK_EQ_U64(looked.last_used_fence, 5u);
    CHECK_EQ_I32(nvmtl_heap_use(h, 999u, 1ull), NVMTL_HEAP_ERR_NOT_FOUND);

    /* Deferred free because fence > completed_fence. */
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 5ull), NVMTL_HEAP_OK);
    CHECK_EQ_U64(h->completed_fence, 5u);
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 2ull), NVMTL_HEAP_OK);
    CHECK_EQ_U64(h->completed_fence, 5u);
    /* Free the first allocation (fence 5 <= completed 5) immediately. */
    CHECK_EQ_I32(nvmtl_heap_free(h, a1.id), NVMTL_HEAP_OK);
    nvmtl_heap_alloc_info d1;
    memset(&rec, 0xAA, sizeof(rec));
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 2048u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 10ull, &d1),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(d1.id, 5u);
    CHECK_EQ_U64(d1.offset, 1024u);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, d1.id, &looked), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_use(h, d1.id, 12ull), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_make_aliasable(h, d1.id), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_make_aliasable(h, d1.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.make_aliasable_count, 1u);
    CHECK_EQ_I32(nvmtl_heap_free(h, d1.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.live_alloc_count, 3u);
    CHECK_EQ_U64(st.deferred_count, 1u);
    CHECK_EQ_U64(st.free_count, 2u);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, d1.id, &looked), NVMTL_HEAP_ERR_DEFERRED);
    CHECK_EQ_I32(nvmtl_heap_free(h, d1.id), NVMTL_HEAP_ERR_DEFERRED);
    CHECK_EQ_I32(nvmtl_heap_use(h, d1.id, 13ull), NVMTL_HEAP_ERR_DEFERRED);
    CHECK_EQ_I32(nvmtl_heap_make_aliasable(h, d1.id), NVMTL_HEAP_ERR_DEFERRED);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    /* Deferred range [1024,3072) cannot be placement-allocated or reused. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 1024u, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_DEFERRED);
    /* complete_fence below retire_fence 12 keeps it deferred. */
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 11ull), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, 1u);
    CHECK_EQ_U64(st.deferred_retire_count, 0u);
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 12ull), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, 0u);
    CHECK_EQ_U64(st.deferred_retire_count, 1u);
    CHECK_EQ_U64(st.free_bytes, 0x40000ull - (1024u + 512u + 512u));
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_free(h, d1.id), NVMTL_HEAP_ERR_NOT_FOUND);

    /* Clean small heap for exact coalescing and OOM behavior. */
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x3000000000ull, 4096ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &a1),
                 NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &a2),
                 NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &a3),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(a1.offset, 0u);
    CHECK_EQ_U64(a2.offset, 1024u);
    CHECK_EQ_U64(a3.offset, 2048u);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.free_bytes, 1024u);
    CHECK_EQ_U64(st.free_extent_count, 1u);
    uint64_t avail = 0ull;
    CHECK_EQ_I32(nvmtl_heap_max_available(h, 4096u, &avail), NVMTL_HEAP_OK);
    CHECK_EQ_U64(avail, 0u); /* free starts at 3072, next 4096 boundary is 4096 */
    CHECK_EQ_I32(nvmtl_heap_max_available(h, 256u, &avail), NVMTL_HEAP_OK);
    CHECK_EQ_U64(avail, 1024u);
    CHECK_EQ_I32(nvmtl_heap_max_available(h, 128u, &avail), NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_U64(avail, 0u);

    CHECK_EQ_I32(nvmtl_heap_free(h, a1.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.free_bytes, 2048u);
    CHECK_EQ_U64(st.free_extent_count, 2u);
    CHECK_EQ_U64(st.largest_free_bytes, 1024u);
    CHECK_EQ_U64(st.coalesce_count, 0u);
    CHECK_EQ_I32(nvmtl_heap_free(h, a2.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.free_bytes, 3072u);
    CHECK_EQ_U64(st.free_extent_count, 2u);
    CHECK_EQ_U64(st.largest_free_bytes, 2048u);
    CHECK_EQ_U64(st.coalesce_count, 1u);
    CHECK_EQ_I32(nvmtl_heap_free(h, a3.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.free_bytes, 4096u);
    CHECK_EQ_U64(st.free_extent_count, 1u);
    CHECK_EQ_U64(st.largest_free_bytes, 4096u);
    CHECK_EQ_U64(st.coalesce_count, 3u); /* merged left [0,2048) + right [3072,4096) */
    CHECK_EQ_U64(st.used_bytes, 0u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 4096u, 4096u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &a1),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(a1.offset, 0u);
    CHECK_EQ_U64(a1.size, 4096u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_ERR_OOM);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.oom_count, 1u);

    /* ---- Placement heap: aliasing, tracked hazard ordering, deferred alias ---- */
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x5000000000ull, 4096ull, NVMTL_HEAP_TYPE_PLACEMENT),
                 NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 1ull), NVMTL_HEAP_OK);
    nvmtl_heap_alloc_info A, B, C, D, E;
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 2048u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &A),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(A.offset, 0u);
    CHECK_EQ_U64(A.id, 1u);
    /* Placement validation errors. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 300u, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 2048u, 2049u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_RANGE);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 4096u, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_RANGE);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 2048u, 0u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_RANGE);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 256u, 128u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 256u, 256u, (nvmtl_heap_hazard_mode)7,
                                            0ull, &rec), NVMTL_HEAP_ERR_ARG);
    CHECK_EQ_U32(rec.id, 0u);

    /* Non-aliasable overlap is refused for tracked and untracked. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            5ull, &rec), NVMTL_HEAP_ERR_OVERLAP);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 1024u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            5ull, &rec), NVMTL_HEAP_ERR_OVERLAP);

    CHECK_EQ_I32(nvmtl_heap_make_aliasable(h, A.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.make_aliasable_count, 1u);
    CHECK_EQ_I32(nvmtl_heap_make_aliasable(h, A.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.make_aliasable_count, 1u);

    /* Tracked alias over aliasable memory succeeds when fence ordering holds. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 2048u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            5ull, &B), NVMTL_HEAP_OK);
    CHECK_EQ_U64(B.id, 2u);
    CHECK_EQ_I32(nvmtl_heap_make_aliasable(h, B.id), NVMTL_HEAP_OK);
    CHECK_EQ_I32(B.placement, 1);
    CHECK_EQ_I32(B.aliased, 1);
    CHECK(B.alias_group != 0u);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, A.id, &looked), NVMTL_HEAP_OK);
    CHECK_EQ_I32(looked.aliased, 1);
    CHECK_EQ_U32(looked.alias_group, B.alias_group);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.used_bytes, 2048u); /* aliased overlay not double counted */
    CHECK_EQ_U64(st.free_bytes, 2048u);
    CHECK_EQ_U64(st.alias_count, 1u);
    CHECK_EQ_U64(st.alias_tracked_count, 1u);
    CHECK_EQ_U64(st.alias_untracked_count, 0u);
    CHECK_EQ_U64(st.placement_count, 1u);
    CHECK_EQ_U64(st.peak_bytes, 2048u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* Tracked alias with fence <= overlapped last_used_fence is a hazard. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            4ull, &rec), NVMTL_HEAP_ERR_HAZARD);
    CHECK_EQ_U32(rec.id, 0u);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            5ull, &rec), NVMTL_HEAP_ERR_HAZARD);
    /* Strictly greater fence succeeds. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            6ull, &C), NVMTL_HEAP_OK);
    CHECK_EQ_U32(C.alias_group, B.alias_group);
    /* Untracked alias bypasses fence ordering. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 1024u, 1024u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            0ull, &D), NVMTL_HEAP_OK);
    CHECK_EQ_U32(D.alias_group, B.alias_group);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.alias_count, 3u);
    CHECK_EQ_U64(st.alias_tracked_count, 2u);
    CHECK_EQ_U64(st.alias_untracked_count, 1u);
    CHECK_EQ_U64(st.used_bytes, 2048u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* Non-aliasable region at offset 2048 refuses both alias modes. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 2048u, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &E), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 2048u, 1024u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_OVERLAP);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 2048u, 1024u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_OVERLAP);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.used_bytes, 3072u);
    CHECK_EQ_U64(st.free_bytes, 1024u);

    /* Free A (fence 0 <= completed 1) immediately; its bytes stay occupied by live aliases. */
    CHECK_EQ_I32(nvmtl_heap_free(h, A.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.used_bytes, 3072u);
    CHECK_EQ_U64(st.free_bytes, 1024u);
    CHECK_EQ_U64(st.deferred_count, 0u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* Free B with fence update 10 -> deferred while overlapped by live C/D. */
    CHECK_EQ_I32(nvmtl_heap_use(h, B.id, 10ull), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_free(h, B.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, 1u);
    CHECK_EQ_U64(st.deferred_bytes, 0u); /* fully covered by live C/D aliases */
    CHECK_EQ_U64(st.used_bytes, 3072u);
    CHECK_EQ_U64(st.free_bytes, 1024u);
    /* Any placement touching deferred range [0,2048) is refused. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 512u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_DEFERRED);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* Free C (fence 6 > completed 1) -> deferred; [0,1024) now held only by deferred. */
    CHECK_EQ_I32(nvmtl_heap_free(h, C.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, 2u);
    CHECK_EQ_U64(st.used_bytes, 2048u);
    CHECK_EQ_U64(st.deferred_bytes, 1024u);
    CHECK_EQ_U64(st.free_bytes, 1024u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* Complete fence 9: C (retire_fence 6) retires but [0,1024) stays held by deferred B. */
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 9ull), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, 1u);
    CHECK_EQ_U64(st.deferred_retire_count, 1u);
    CHECK_EQ_U64(st.used_bytes, 2048u);
    CHECK_EQ_U64(st.deferred_bytes, 1024u);
    CHECK_EQ_U64(st.free_bytes, 1024u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* Complete fence 10: B retires; [0,1024) becomes free, [1024,2048) still live D. */
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 10ull), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, 0u);
    CHECK_EQ_U64(st.deferred_retire_count, 2u);
    CHECK_EQ_U64(st.used_bytes, 2048u);
    CHECK_EQ_U64(st.deferred_bytes, 0u);
    CHECK_EQ_U64(st.free_bytes, 2048u);
    CHECK_EQ_U64(st.free_extent_count, 2u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    /* Deferred ids now gone. */
    CHECK_EQ_I32(nvmtl_heap_lookup(h, B.id, &looked), NVMTL_HEAP_ERR_NOT_FOUND);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, C.id, &looked), NVMTL_HEAP_ERR_NOT_FOUND);

    /* Immediate free of D merges with [0,1024) free extent. */
    CHECK_EQ_I32(nvmtl_heap_free(h, D.id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.used_bytes, 1024u);
    CHECK_EQ_U64(st.free_bytes, 3072u);
    CHECK_EQ_U64(st.largest_free_bytes, 2048u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    /* ---- Direct untracked placement aliasing on a placement heap ---- */
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x6000000000ull, 4096ull, NVMTL_HEAP_TYPE_PLACEMENT),
                 NVMTL_HEAP_OK);
    nvmtl_heap_alloc_info U1, U2, U3;
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 1024u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED, 0ull, &U1),
                 NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 1024u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            0ull, &U2), NVMTL_HEAP_OK);
    CHECK_EQ_I32(U2.aliased, 1);
    CHECK(U2.alias_group != 0u);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, U1.id, &looked), NVMTL_HEAP_OK);
    CHECK_EQ_I32(looked.aliased, 1);
    CHECK_EQ_U32(looked.alias_group, U2.alias_group);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.used_bytes, 1024u);
    CHECK_EQ_U64(st.alias_count, 1u);
    CHECK_EQ_U64(st.alias_untracked_count, 1u);
    /* Tracked overlay on non-aliasable untracked memory is refused. */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 0u, 512u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_OVERLAP);
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 512u, 512u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            0ull, &U3), NVMTL_HEAP_OK);
    CHECK_EQ_U32(U3.alias_group, U2.alias_group);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.alias_count, 2u);
    CHECK_EQ_U64(st.alias_untracked_count, 2u);
    CHECK_EQ_U64(st.used_bytes, 1024u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    /* Mixed tracked/untracked direct overlap is refused. */
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 512u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 0ull, &rec),
                 NVMTL_HEAP_OK); /* offset 1024 */
    CHECK_EQ_I32(nvmtl_heap_alloc_placement(h, 1024u, 256u, 256u, NVMTL_HEAP_HAZARD_UNTRACKED,
                                            0ull, &rec), NVMTL_HEAP_ERR_OVERLAP);

    /* ---- Fixed table capacity: live and deferred slots ---- */
    CHECK_EQ_I32(nvmtl_heap_init(h, 0x7000000000ull, 0x100000ull, NVMTL_HEAP_TYPE_AUTOMATIC),
                 NVMTL_HEAP_OK);
    uint32_t ids[NVMTL_HEAP_MAX_ALLOCS];
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 2ull, &rec),
                     NVMTL_HEAP_OK);
        ids[i] = rec.id;
        CHECK_EQ_U64(rec.offset, (uint64_t)i * 256ull);
    }
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 2ull, &rec),
                 NVMTL_HEAP_ERR_CAPACITY);
    CHECK_EQ_I32(nvmtl_heap_free(h, ids[0]), NVMTL_HEAP_OK); /* deferred (fence 2 > 0) */
    CHECK_EQ_I32(nvmtl_heap_alloc(h, 256u, 256u, NVMTL_HEAP_HAZARD_TRACKED, 2ull, &rec),
                 NVMTL_HEAP_OK);
    CHECK_EQ_U64(rec.offset, 32768u); /* deferred slot [0,256) not reused */
    ids[0] = rec.id;
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    /* Fill the remaining deferred slots: 127 more + 1 existing = 128 (full). */
    for (uint32_t i = 1u; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        CHECK_EQ_I32(nvmtl_heap_free(h, ids[i]), NVMTL_HEAP_OK);
    }
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, NVMTL_HEAP_MAX_DEFERRED);
    CHECK_EQ_U64(st.used_bytes, 256u);
    CHECK_EQ_U64(st.deferred_bytes, (uint64_t)NVMTL_HEAP_MAX_DEFERRED * 256ull);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    /* Freeing the last live allocation while deferred is full fails closed. */
    uint32_t last_id = ids[0];
    CHECK_EQ_I32(nvmtl_heap_free(h, last_id), NVMTL_HEAP_ERR_CAPACITY);
    CHECK_EQ_I32(nvmtl_heap_lookup(h, last_id, &looked), NVMTL_HEAP_OK); /* still live */
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);
    CHECK_EQ_I32(nvmtl_heap_complete_fence(h, 2ull), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.deferred_count, 0u);
    CHECK_EQ_U64(st.free_bytes, 0x100000ull - 256ull);
    CHECK_EQ_I32(nvmtl_heap_free(h, last_id), NVMTL_HEAP_OK);
    nvmtl_heap_get_stats(h, &st);
    CHECK_EQ_U64(st.free_bytes, 0x100000ull);
    CHECK_EQ_U64(st.free_extent_count, 1u);
    CHECK_EQ_I32(nvmtl_heap_validate(h), NVMTL_HEAP_OK);

    free(h);
}

/* ============================================================================================================== */
/* Pillar 3: Cross-queue sync + GFX11 PM4                                                                         */
/* ============================================================================================================== */

static void test_sync_pm4(void) {
    CHECK_EQ_I32(nvmtl_sync_status_name(NVMTL_SYNC_OK) != NULL, 1);
    CHECK_EQ_U32(NVMTL_SYNC_PKT3_RELEASE_MEM_N7, 0xC0064900u);
    CHECK_EQ_U32(NVMTL_SYNC_PKT3_WAIT_REG_MEM_N6, 0xC0053C00u);
    CHECK_EQ_U32(NVMTL_SYNC_PKT3_WAIT_REG_MEM64_N8, 0xC0079300u);
    CHECK_EQ_U32(NVMTL_SYNC_PKT3_EVENT_WRITE_N1, 0xC0004600u);
    CHECK_EQ_U32(NVMTL_SYNC_PKT3_ACQUIRE_MEM_N7, 0xC0065800u);
    CHECK_EQ_U32(NVMTL_SYNC_W1_BOTTOM_OF_PIPE_TS, 0x00000528u);
    CHECK_EQ_U32(NVMTL_SYNC_W1_CS_DONE, 0x0000062Fu);
    CHECK_EQ_U32(NVMTL_SYNC_W1_EOP_CACHE_FLUSH_COMPUTE, 0x06603514u);
    CHECK_EQ_U32(NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX, 0x0670F514u);
    CHECK_EQ_U32(NVMTL_SYNC_RELEASE_DATA_SEL_64, 0x40000000u);
    CHECK_EQ_U32(NVMTL_SYNC_WAIT_CTRL_GE_MEMORY, 0x15u);
    CHECK_EQ_U32(NVMTL_SYNC_EVENT_WRITE_CS_PARTIAL_FLUSH_WORD, 0x0407u);
    CHECK_EQ_U32(NVMTL_SYNC_PWS_RELEASE_W1_GFX, 0x8070F52Du);
    CHECK_EQ_U32(NVMTL_SYNC_PWS_ACQUIRE_W1_GFX, 0x00022800u);
    CHECK_EQ_U32(NVMTL_SYNC_PWS_ACQUIRE_W6_GFX, 0x80000000u);
    CHECK_EQ_U32(NVMTL_SYNC_ACQUIRE_GCR_CNTL_DEFAULT, 0x0000C381u);
    CHECK_EQ_U32(NVMTL_SYNC_ACQUIRE_POLL_INTERVAL, 0x0000000Au);
    CHECK_EQ_I32((NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX & 0x3Fu), 20);
    CHECK_EQ_U32((NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX >> 8) & 0xFu, 5u);
    CHECK((NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX & (1u << 20)) != 0u); /* GL2_INV */
    CHECK((NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX & (1u << 14)) != 0u); /* GLV_INV */
    CHECK((NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX & (1u << 15)) != 0u); /* GL1_INV */
    CHECK((NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX & 0x80000000u) == 0u); /* PWS must be 0 */
    CHECK_EQ_U32((NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX >> 25) & 0x3u, 3u); /* cache bypass */
    CHECK_EQ_I32((NVMTL_SYNC_W1_CS_DONE & 0x3Fu), 47);
    CHECK_EQ_U32((NVMTL_SYNC_W1_CS_DONE >> 8) & 0xFu, 6u);
    CHECK_EQ_U32(NVMTL_SYNC_W1_CS_DONE & 0xFFFFF000u, 0u); /* no GCR on CS_DONE GFX11 */
    CHECK_EQ_I32((NVMTL_SYNC_W1_BOTTOM_OF_PIPE_TS & 0x3Fu), 40);
    CHECK_EQ_U32((NVMTL_SYNC_W1_BOTTOM_OF_PIPE_TS >> 8) & 0xFu, 5u);
    CHECK((NVMTL_SYNC_PWS_RELEASE_W1_GFX & 0x80000000u) != 0u);
    CHECK_EQ_I32((NVMTL_SYNC_PWS_RELEASE_W1_GFX & 0x3Fu), 45);
    CHECK_EQ_I32(nvmtl_sync_domain_supports_pm4(NVMTL_SYNC_DOMAIN_GFX), 1);
    CHECK_EQ_I32(nvmtl_sync_domain_supports_pm4(NVMTL_SYNC_DOMAIN_COMPUTE), 1);
    CHECK_EQ_I32(nvmtl_sync_domain_supports_pm4(NVMTL_SYNC_DOMAIN_SDMA), 0);
    CHECK_EQ_I32(nvmtl_sync_domain_supports_pm4(NVMTL_SYNC_DOMAIN_VCN), 0);
    CHECK(strcmp(nvmtl_sync_domain_name(NVMTL_SYNC_DOMAIN_GFX), "gfx") == 0);
    CHECK(strcmp(nvmtl_sync_domain_name(NVMTL_SYNC_DOMAIN_COMPUTE), "compute") == 0);
    CHECK(strcmp(nvmtl_sync_domain_name(NVMTL_SYNC_DOMAIN_SDMA), "sdma") == 0);
    CHECK(strcmp(nvmtl_sync_domain_name(NVMTL_SYNC_DOMAIN_VCN), "vcn") == 0);

    uint32_t buf[16];
    size_t n = 0u;
    const uint64_t tva = 0xFFFF800012345678ull;
    const uint64_t tval = 0x1122334455667788ull;

    /* Signal PM4: COMPUTE EOP cache flush. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_COMPUTE,
                                            NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH,
                                            tva, tval, buf, 8u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 8u);
    CHECK_EQ_U32(buf[0], 0xC0064900u);
    CHECK_EQ_U32(buf[1], 0x06603514u);
    CHECK_EQ_U32(buf[2], 0x40000000u);
    CHECK_EQ_U32(buf[3], 0x12345678u);
    CHECK_EQ_U32(buf[4], 0xFFFF8000u);
    CHECK_EQ_U32(buf[5], 0x55667788u);
    CHECK_EQ_U32(buf[6], 0x11223344u);
    CHECK_EQ_U32(buf[7], 0u);
    /* GFX EOP cache flush adds GLV/GL1/GL2 invalidate bits. */
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH,
                                            tva, tval, buf, 8u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U32(buf[1], 0x0670F514u);
    /* BOTTOM_OF_PIPE_TS and CS_DONE words. */
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS,
                                            0x1000ull, 7ull, buf, 8u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U32(buf[0], 0xC0064900u);
    CHECK_EQ_U32(buf[1], 0x00000528u);
    CHECK_EQ_U32(buf[2], 0x40000000u);
    CHECK_EQ_U32(buf[3], 0x00001000u);
    CHECK_EQ_U32(buf[4], 0u);
    CHECK_EQ_U32(buf[5], 7u);
    CHECK_EQ_U32(buf[6], 0u);
    CHECK_EQ_U32(buf[7], 0u);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_COMPUTE,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0x1000ull, 9ull, buf, 8u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U32(buf[1], 0x0000062Fu);
    /* Signal validation and atomic overflow refusal. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0x1001ull, 9ull, buf, 16u, &n),
                 NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0ull, 9ull, buf, 16u, &n), NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_SDMA,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0x1000ull, 9ull, buf, 16u, &n),
                 NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_VCN,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0x1000ull, 9ull, buf, 16u, &n),
                 NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            (nvmtl_sync_signal_type)9,
                                            0x1000ull, 9ull, buf, 16u, &n),
                 NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0x1000ull, 9ull, buf, 7u, &n),
                 NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0x1000ull, 9ull, NULL, 16u, &n),
                 NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_emit_signal_pm4(NVMTL_SYNC_DOMAIN_GFX,
                                            NVMTL_SYNC_SIGNAL_CS_DONE,
                                            0x1000ull, 9ull, buf, 8u, NULL), NVMTL_SYNC_OK);

    /* Wait PM4: 32-bit WAIT_REG_MEM path. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, 0x00000000A0000008ull,
                                          0x12345678ull, 0xFFFFFFFFull, 4u, buf, 8u, &n),
                 NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 7u);
    CHECK_EQ_U32(buf[0], 0xC0053C00u);
    CHECK_EQ_U32(buf[1], 0x00000015u);
    CHECK_EQ_U32(buf[2], 0xA0000008u);
    CHECK_EQ_U32(buf[3], 0x00000000u);
    CHECK_EQ_U32(buf[4], 0x12345678u);
    CHECK_EQ_U32(buf[5], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[6], 4u);
    CHECK_EQ_U32(buf[1] & 0x7u, 5u);        /* FUNCTION = GE */
    CHECK_EQ_U32((buf[1] >> 4) & 0x3u, 1u); /* MEM_SPACE = memory */
    CHECK_EQ_U32((buf[1] >> 6) & 0x3u, 0u); /* OPERATION = wait */

    /* Wait PM4: 64-bit path triggered by high mask bits. */
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_COMPUTE, 0x00000000A0000008ull,
                                          5ull, 0x1FFFFFFFFull, 16u, buf, 16u, &n),
                 NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 9u);
    CHECK_EQ_U32(buf[0], 0xC0079300u);
    CHECK_EQ_U32(buf[1], 0x00000015u);
    CHECK_EQ_U32(buf[2], 0xA0000008u);
    CHECK_EQ_U32(buf[3], 0x00000000u);
    CHECK_EQ_U32(buf[4], 5u);
    CHECK_EQ_U32(buf[5], 0u);
    CHECK_EQ_U32(buf[6], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[7], 1u);
    CHECK_EQ_U32(buf[8], 16u);

    /* Wait PM4: 64-bit path triggered by large reference. */
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, tva,
                                          0x0000000200000005ull, 0xFFFFFFFFFFFFFFFFull,
                                          0xFFFFu, buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 9u);
    CHECK_EQ_U32(buf[0], 0xC0079300u);
    CHECK_EQ_U32(buf[2], 0x12345678u);
    CHECK_EQ_U32(buf[3], 0xFFFF8000u);
    CHECK_EQ_U32(buf[4], 5u);
    CHECK_EQ_U32(buf[5], 2u);
    CHECK_EQ_U32(buf[6], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[7], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[8], 0xFFFFu);

    /* Wait validation + atomic capacity refusal. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, 0x1000ull, 1ull, 0xFFFFFFFFull,
                                          0u, buf, 16u, &n), NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, 0x1000ull, 1ull, 0xFFFFFFFFull,
                                          0x10000u, buf, 16u, &n), NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, 0x1004ull, 1ull, 0xFFFFFFFFull,
                                          4u, buf, 16u, &n), NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, 0ull, 1ull, 0xFFFFFFFFull,
                                          4u, buf, 16u, &n), NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_SDMA, 0x1000ull, 1ull, 0xFFFFFFFFull,
                                          4u, buf, 16u, &n), NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_VCN, 0x1000ull, 1ull, 0xFFFFFFFFull,
                                          4u, buf, 16u, &n), NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, 0x1000ull, 1ull, 0xFFFFFFFFull,
                                          4u, buf, 6u, &n), NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_emit_wait_pm4(NVMTL_SYNC_DOMAIN_GFX, 0x1000ull,
                                          0x100000000ull, 0xFFFFFFFFFFFFFFFFull,
                                          4u, buf, 8u, &n), NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);

    /* MTLFence PM4: GFX PWS RELEASE_MEM + ACQUIRE_MEM (16 dwords). */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_emit_fence_pm4(NVMTL_SYNC_DOMAIN_GFX, buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 16u);
    CHECK_EQ_U32(buf[0], 0xC0064900u);
    CHECK_EQ_U32(buf[1], 0x8070F52Du);
    CHECK_EQ_U32(buf[2], 0u);
    CHECK_EQ_U32(buf[3], 0u);
    CHECK_EQ_U32(buf[4], 0u);
    CHECK_EQ_U32(buf[5], 0u);
    CHECK_EQ_U32(buf[6], 0u);
    CHECK_EQ_U32(buf[7], 0u);
    CHECK_EQ_U32(buf[8], 0xC0065800u);
    CHECK_EQ_U32(buf[9], 0x00022800u);
    CHECK_EQ_U32(buf[10], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[11], 0x01FFFFFFu);
    CHECK_EQ_U32(buf[12], 0u);
    CHECK_EQ_U32(buf[13], 0u);
    CHECK_EQ_U32(buf[14], 0x80000000u);
    CHECK_EQ_U32(buf[15], 0u);
    /* MTLFence PM4: COMPUTE CS_PARTIAL_FLUSH + ACQUIRE_MEM (10 dwords). */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_emit_fence_pm4(NVMTL_SYNC_DOMAIN_COMPUTE, buf, 10u, &n),
                 NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 10u);
    CHECK_EQ_U32(buf[0], 0xC0004600u);
    CHECK_EQ_U32(buf[1], 0x00000407u);
    CHECK_EQ_U32(buf[2], 0xC0065800u);
    CHECK_EQ_U32(buf[3], 0u);
    CHECK_EQ_U32(buf[4], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[5], 0x00FFFFFFu);
    CHECK_EQ_U32(buf[6], 0u);
    CHECK_EQ_U32(buf[7], 0u);
    CHECK_EQ_U32(buf[8], 0x0000000Au);
    CHECK_EQ_U32(buf[9], 0x0000C381u);
    CHECK_EQ_U32(buf[10], 0xDEADBEEFu);
    /* Fence validation + atomic refusal. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_emit_fence_pm4(NVMTL_SYNC_DOMAIN_GFX, buf, 15u, &n),
                 NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_emit_fence_pm4(NVMTL_SYNC_DOMAIN_COMPUTE, buf, 9u, &n),
                 NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_I32(nvmtl_sync_emit_fence_pm4(NVMTL_SYNC_DOMAIN_SDMA, buf, 16u, &n),
                 NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_I32(nvmtl_sync_emit_fence_pm4(NVMTL_SYNC_DOMAIN_VCN, buf, 16u, &n),
                 NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_I32(nvmtl_sync_emit_fence_pm4(NVMTL_SYNC_DOMAIN_GFX, NULL, 16u, &n),
                 NVMTL_SYNC_ERR_ARG);
}

static void test_sync_timeline(void) {
    nvmtl_sync_engine e;
    nvmtl_sync_engine_init(&e);
    nvmtl_sync_stats st;
    nvmtl_sync_get_stats(&e, &st);
    CHECK_EQ_U32(st.queue_count, 0u);
    CHECK_EQ_U64(st.signals_total, 0u);
    CHECK_EQ_U64(st.waits_total, 0u);

    uint32_t qg = 0u, qc = 0u, qs = 0u, qv = 0u;
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_GFX, &qg), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_COMPUTE, &qc), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_SDMA, &qs), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_VCN, &qv), NVMTL_SYNC_OK);
    CHECK_EQ_U32(qg, 0u);
    CHECK_EQ_U32(qc, 1u);
    CHECK_EQ_U32(qs, 2u);
    CHECK_EQ_U32(qv, 3u);
    uint32_t tmpq = 0u;
    CHECK_EQ_I32(nvmtl_sync_add_queue(NULL, NVMTL_SYNC_DOMAIN_GFX, &tmpq), NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_GFX, NULL), NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, (nvmtl_sync_domain)9, &tmpq), NVMTL_SYNC_ERR_ARG);
    for (uint32_t i = 0; i < 4u; i++) {
        CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_GFX, &tmpq), NVMTL_SYNC_OK);
    }
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_GFX, &tmpq), NVMTL_SYNC_ERR_CAPACITY);

    uint32_t ea = 0u, eb = 0u, ec = 0u, ed = 0u;
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, 0ull, &ea), NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, 0x1004ull, &ea), NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, 0xFFFF800000100000ull, &ea), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, 0x0000002000000008ull, &eb), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, 0x3000ull, &ec), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, 0x5000ull, &ed), NVMTL_SYNC_OK);
    CHECK_EQ_U32(ea, 0u);
    CHECK_EQ_U32(eb, 1u);
    CHECK_EQ_U32(ec, 2u);
    CHECK_EQ_U32(ed, 3u);
    CHECK_EQ_I32(nvmtl_sync_add_event(NULL, 0x1000ull, &ea), NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, 0x1000ull, NULL), NVMTL_SYNC_ERR_ARG);

    uint32_t f0 = 0u;
    CHECK_EQ_I32(nvmtl_sync_add_fence(&e, 0ull, &f0), NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_sync_add_fence(&e, 0x1002ull, &f0), NVMTL_SYNC_ERR_ALIGN);
    CHECK_EQ_I32(nvmtl_sync_add_fence(&e, 0x0000004000000008ull, &f0), NVMTL_SYNC_OK);
    CHECK_EQ_U32(f0, 0u);

    /* Capacity limits on fresh engines. */
    {
        nvmtl_sync_engine cap;
        nvmtl_sync_engine_init(&cap);
        for (uint32_t i = 0; i < NVMTL_SYNC_MAX_EVENTS; i++) {
            uint32_t id = 0u;
            CHECK_EQ_I32(nvmtl_sync_add_event(&cap, 0x1000ull + (uint64_t)i * 8ull, &id),
                         NVMTL_SYNC_OK);
            CHECK_EQ_U32(id, i);
        }
        uint32_t id = 0u;
        CHECK_EQ_I32(nvmtl_sync_add_event(&cap, 0x2000ull, &id), NVMTL_SYNC_ERR_CAPACITY);
        for (uint32_t i = 0; i < NVMTL_SYNC_MAX_FENCES; i++) {
            uint32_t fid = 0u;
            CHECK_EQ_I32(nvmtl_sync_add_fence(&cap, 0x3000ull + (uint64_t)i * 8ull, &fid),
                         NVMTL_SYNC_OK);
        }
        uint32_t fid = 0u;
        CHECK_EQ_I32(nvmtl_sync_add_fence(&cap, 0x4000ull, &fid), NVMTL_SYNC_ERR_CAPACITY);
    }

    /* Monotonic signals, local wait, pending waits, retire ordering on event ea. */
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qg, ea, 5ull), NVMTL_SYNC_OK);  /* +1 signal (5) */
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qc, ea, 5ull), NVMTL_SYNC_ERR_MONOTONIC);
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qs, ea, 4ull), NVMTL_SYNC_ERR_MONOTONIC);
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qv, ea, 0ull), NVMTL_SYNC_ERR_MONOTONIC);
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qc, ea, 10ull), NVMTL_SYNC_OK); /* +1 signal (10) */
    uint64_t sig = 0u, comp = 0u;
    CHECK_EQ_I32(nvmtl_sync_get_event_state(&e, ea, &sig, &comp), NVMTL_SYNC_OK);
    CHECK_EQ_U64(sig, 10u);
    CHECK_EQ_U64(comp, 0u);
    CHECK_EQ_U32(e.events[ea].record_count, 2u);
    CHECK_EQ_I32(nvmtl_sync_get_event_state(&e, 99u, &sig, &comp), NVMTL_SYNC_ERR_NOT_FOUND);
    CHECK_EQ_I32(nvmtl_sync_signal(&e, 99u, ea, 20ull), NVMTL_SYNC_ERR_NOT_FOUND);
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qg, 99u, 20ull), NVMTL_SYNC_ERR_NOT_FOUND);

    CHECK_EQ_I32(nvmtl_sync_wait(&e, qs, ea, 0ull), NVMTL_SYNC_ERR_ARG);
    /* qc already signaled 10 on ea -> local program-order wait is immediately satisfied. */
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qc, ea, 10ull), NVMTL_SYNC_OK); /* wait #1 satisfied */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 0u);
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qs, ea, 5ull), NVMTL_SYNC_OK);  /* wait #2 pending */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qs), 1u);
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qv, ea, 4ull), NVMTL_SYNC_OK);  /* wait #3 pending */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qv), 1u);
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qc, ea, 11ull), NVMTL_SYNC_OK); /* wait #4 pending */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 1u);
    nvmtl_sync_get_stats(&e, &st);
    CHECK_EQ_U64(st.waits_total, 4u);
    CHECK_EQ_U64(st.waits_satisfied, 1u);

    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ea, 10ull), NVMTL_SYNC_ERR_ORDER);
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ea, 5ull), NVMTL_SYNC_OK); /* retire #1 */
    CHECK_EQ_U64(e.events[ea].completed_value, 5u);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qs), 0u); /* wait 5 satisfied */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qv), 0u); /* wait 4 satisfied */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 1u); /* wait 11 still pending */
    CHECK_EQ_U32(e.events[ea].record_count, 1u);
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ea, 5ull), NVMTL_SYNC_ERR_ORDER);
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qs, ea, 5ull), NVMTL_SYNC_OK); /* #5 satisfied */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qs), 0u);
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ea, 10ull), NVMTL_SYNC_OK); /* retire #2 */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 1u);
    CHECK_EQ_U32(e.events[ea].record_count, 0u);
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ea, 10ull), NVMTL_SYNC_ERR_ORDER);

    /* Out-of-order retire on event ec. */
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qg, ec, 20ull), NVMTL_SYNC_OK); /* +1 (sig=3) */
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qc, ec, 30ull), NVMTL_SYNC_OK); /* +1 (sig=4) */
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ec, 30ull), NVMTL_SYNC_ERR_ORDER);
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ec, 20ull), NVMTL_SYNC_OK); /* retire #3 */
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ec, 30ull), NVMTL_SYNC_OK); /* retire #4 */
    /* Host MTLSharedEvent signaledValue updates on event eb. */
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qg, eb, 5ull), NVMTL_SYNC_OK); /* +1 (sig=5) */
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qs, eb, 8ull), NVMTL_SYNC_OK);   /* #6 pending */
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qs, eb, 3ull), NVMTL_SYNC_OK);   /* #7 pending */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qs), 2u);
    CHECK_EQ_I32(nvmtl_sync_host_signal(&e, eb, 5ull), NVMTL_SYNC_ERR_MONOTONIC);
    CHECK_EQ_I32(nvmtl_sync_host_signal(&e, eb, 8ull), NVMTL_SYNC_OK); /* host #1 */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qs), 0u);
    CHECK_EQ_U32(e.events[eb].record_count, 0u);
    CHECK_EQ_I32(nvmtl_sync_get_event_state(&e, eb, &sig, &comp), NVMTL_SYNC_OK);
    CHECK_EQ_U64(sig, 8u);
    CHECK_EQ_U64(comp, 8u);
    CHECK_EQ_I32(nvmtl_sync_host_signal(&e, eb, 8ull), NVMTL_SYNC_ERR_MONOTONIC);
    CHECK_EQ_I32(nvmtl_sync_host_signal(&e, eb, 7ull), NVMTL_SYNC_ERR_MONOTONIC);
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qs, eb, 8ull), NVMTL_SYNC_OK);   /* #8 satisfied */
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qv, eb, 20ull), NVMTL_SYNC_OK);  /* #9 pending */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qv), 1u);
    CHECK_EQ_I32(nvmtl_sync_host_signal(&e, eb, 15ull), NVMTL_SYNC_OK); /* host #2 */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qv), 1u);
    CHECK_EQ_I32(nvmtl_sync_host_signal(&e, eb, 25ull), NVMTL_SYNC_OK); /* host #3 */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qv), 0u);

    /* Self-deadlock: wait on a future value later signaled by the same queue. */
    CHECK_EQ_I32(nvmtl_sync_wait(&e, qg, ed, 5ull), NVMTL_SYNC_OK); /* #10 pending */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qg), 1u);
    uint64_t dl0 = e.deadlock_rejections;
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qg, ed, 5ull), NVMTL_SYNC_ERR_DEADLOCK);
    CHECK_EQ_U64(e.deadlock_rejections, dl0 + 1u);
    CHECK_EQ_I32(nvmtl_sync_get_event_state(&e, ed, &sig, &comp), NVMTL_SYNC_OK);
    CHECK_EQ_U64(sig, 0u);
    CHECK_EQ_U32(e.events[ed].record_count, 0u);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qg), 1u);
    CHECK_EQ_I32(nvmtl_sync_signal(&e, qc, ed, 5ull), NVMTL_SYNC_OK); /* +1 (sig=8) */
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ed, 5ull), NVMTL_SYNC_OK); /* retire #5 */
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qg), 0u);

    /* Cross-queue 2-cycle detected on wait with rollback. */
    {
        nvmtl_sync_engine d;
        nvmtl_sync_engine_init(&d);
        uint32_t q0 = 0u, q1 = 0u, e0 = 0u, e1 = 0u;
        CHECK_EQ_I32(nvmtl_sync_add_queue(&d, NVMTL_SYNC_DOMAIN_GFX, &q0), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_queue(&d, NVMTL_SYNC_DOMAIN_COMPUTE, &q1), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_event(&d, 0x6000ull, &e0), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_event(&d, 0x6008ull, &e1), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_signal(&d, q0, e0, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_wait(&d, q1, e0, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&d, q1), 1u);
        CHECK_EQ_I32(nvmtl_sync_signal(&d, q1, e1, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_wait(&d, q0, e1, 1ull), NVMTL_SYNC_ERR_DEADLOCK);
        CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&d, q0), 0u);
        CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&d, q1), 1u);
        CHECK_EQ_U64(d.deadlock_rejections, 1u);

        /* Signal-side 2-cycle rollback. */
        uint32_t e2 = 0u, e3 = 0u;
        CHECK_EQ_I32(nvmtl_sync_add_event(&d, 0x6010ull, &e2), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_event(&d, 0x6018ull, &e3), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_wait(&d, q0, e2, 5ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_wait(&d, q1, e3, 7ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_signal(&d, q0, e3, 7ull), NVMTL_SYNC_OK);
        uint64_t val = 99ull, done = 99ull;
        CHECK_EQ_I32(nvmtl_sync_signal(&d, q1, e2, 5ull), NVMTL_SYNC_ERR_DEADLOCK);
        CHECK_EQ_I32(nvmtl_sync_get_event_state(&d, e2, &val, &done), NVMTL_SYNC_OK);
        CHECK_EQ_U64(val, 0u);
        CHECK_EQ_U64(done, 0u);
        CHECK_EQ_U32(d.events[e2].record_count, 0u);
        CHECK_EQ_U32(d.events[e2].signaling_queue, UINT32_MAX);
        CHECK_EQ_U32(d.events[e3].record_count, 1u);
        CHECK_EQ_U64(d.deadlock_rejections, 2u);

        /* 3-cycle rollback: q0->q1->q2->q0. */
        nvmtl_sync_engine t;
        nvmtl_sync_engine_init(&t);
        uint32_t t0 = 0u, t1 = 0u, t2 = 0u, ta = 0u, tb = 0u, tc = 0u;
        CHECK_EQ_I32(nvmtl_sync_add_queue(&t, NVMTL_SYNC_DOMAIN_GFX, &t0), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_queue(&t, NVMTL_SYNC_DOMAIN_COMPUTE, &t1), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_queue(&t, NVMTL_SYNC_DOMAIN_SDMA, &t2), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_event(&t, 0x7000ull, &ta), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_event(&t, 0x7008ull, &tb), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_event(&t, 0x7010ull, &tc), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_signal(&t, t0, ta, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_signal(&t, t1, tb, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_wait(&t, t2, ta, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_wait(&t, t0, tb, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_wait(&t, t1, tc, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_signal(&t, t2, tc, 1ull), NVMTL_SYNC_ERR_DEADLOCK);
        CHECK_EQ_I32(nvmtl_sync_get_event_state(&t, tc, &val, &done), NVMTL_SYNC_OK);
        CHECK_EQ_U64(val, 0u);
        CHECK_EQ_U32(t.events[tc].record_count, 0u);
        CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&t, t1), 1u);
        CHECK_EQ_U64(t.deadlock_rejections, 1u);
    }

    /* Per-queue pending wait capacity (16) and signal record capacity (64). */
    {
        nvmtl_sync_engine c;
        nvmtl_sync_engine_init(&c);
        uint32_t q0 = 0u, ev = 0u;
        CHECK_EQ_I32(nvmtl_sync_add_queue(&c, NVMTL_SYNC_DOMAIN_GFX, &q0), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_add_event(&c, 0x8000ull, &ev), NVMTL_SYNC_OK);
        for (uint32_t i = 0; i < NVMTL_SYNC_MAX_PENDING_WAITS; i++) {
            CHECK_EQ_I32(nvmtl_sync_wait(&c, q0, ev, 1ull + i), NVMTL_SYNC_OK);
        }
        CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&c, q0), NVMTL_SYNC_MAX_PENDING_WAITS);
        CHECK_EQ_I32(nvmtl_sync_wait(&c, q0, ev, 99ull), NVMTL_SYNC_ERR_CAPACITY);
        CHECK_EQ_I32(nvmtl_sync_host_signal(&c, ev, 100ull), NVMTL_SYNC_OK);
        CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&c, q0), 0u);
        nvmtl_sync_get_stats(&c, &st);
        CHECK_EQ_U64(st.waits_total, NVMTL_SYNC_MAX_PENDING_WAITS);
        CHECK_EQ_U64(st.waits_satisfied, NVMTL_SYNC_MAX_PENDING_WAITS);

        uint32_t ev2 = 0u;
        CHECK_EQ_I32(nvmtl_sync_add_event(&c, 0x8010ull, &ev2), NVMTL_SYNC_OK);
        for (uint32_t i = 0; i < NVMTL_SYNC_MAX_SIGNAL_RECORDS; i++) {
            CHECK_EQ_I32(nvmtl_sync_signal(&c, q0, ev2, 1ull + i), NVMTL_SYNC_OK);
        }
        CHECK_EQ_I32(nvmtl_sync_signal(&c, q0, ev2, 1000ull), NVMTL_SYNC_ERR_CAPACITY);
        CHECK_EQ_I32(nvmtl_sync_retire_signal(&c, ev2, 1ull), NVMTL_SYNC_OK);
        CHECK_EQ_I32(nvmtl_sync_signal(&c, q0, ev2, 1000ull), NVMTL_SYNC_OK);
    }

    /* Final telemetry on the main engine. */
    nvmtl_sync_get_stats(&e, &st);
    CHECK_EQ_U32(st.queue_count, 8u);
    CHECK_EQ_U32(st.event_count, 4u);
    CHECK_EQ_U32(st.fence_count, 1u);
    CHECK_EQ_U64(st.signals_total, 6u);
    CHECK_EQ_U64(st.waits_total, 10u);
    CHECK_EQ_U64(st.waits_satisfied, 9u);
    CHECK_EQ_U64(st.retires_total, 5u);
    CHECK_EQ_U64(st.host_signals_total, 3u);
    CHECK_EQ_U64(st.monotonic_rejections, 6u);
    CHECK_EQ_U64(st.deadlock_rejections, 1u);
}

static void test_sync_wrappers_fences(void) {
    nvmtl_sync_engine e;
    nvmtl_sync_engine_init(&e);
    uint32_t qg = 0u, qc = 0u, qs = 0u, qv = 0u;
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_GFX, &qg), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_COMPUTE, &qc), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_SDMA, &qs), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_queue(&e, NVMTL_SYNC_DOMAIN_VCN, &qv), NVMTL_SYNC_OK);
    uint32_t ev = 0u;
    const uint64_t ev_va = 0xFFFF800012345678ull;
    CHECK_EQ_I32(nvmtl_sync_add_event(&e, ev_va, &ev), NVMTL_SYNC_OK);

    uint32_t buf[16];
    size_t n = 0u;
    const uint64_t val = 0x0000000100000005ull;

    /* Atomic queue_signal: exact packet + state commit. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_signal(&e, qg, ev, val, NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH,
                                         buf, 7u, &n), NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_get_event_state(&e, ev, NULL, NULL), NVMTL_SYNC_OK);
    CHECK_EQ_U64(e.events[ev].signaled_value, 0u);
    CHECK_EQ_I32(nvmtl_sync_queue_signal(&e, qg, ev, val, NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH,
                                         buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 8u);
    CHECK_EQ_U32(buf[0], 0xC0064900u);
    CHECK_EQ_U32(buf[1], 0x0670F514u);
    CHECK_EQ_U32(buf[2], 0x40000000u);
    CHECK_EQ_U32(buf[3], 0x12345678u);
    CHECK_EQ_U32(buf[4], 0xFFFF8000u);
    CHECK_EQ_U32(buf[5], 0x00000005u);
    CHECK_EQ_U32(buf[6], 0x00000001u);
    CHECK_EQ_U32(buf[7], 0u);
    CHECK_EQ_U64(e.events[ev].signaled_value, val);
    CHECK_EQ_U32(e.events[ev].signaling_queue, qg);

    /* SDMA/VCN PM4 wrappers fail closed with no state change. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_signal(&e, qs, ev, val + 1ull,
                                         NVMTL_SYNC_SIGNAL_CS_DONE, buf, 16u, &n),
                 NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_U64(e.events[ev].signaled_value, val);
    CHECK_EQ_I32(nvmtl_sync_queue_wait(&e, qv, ev, 1ull, 0xFFFFFFFFull, 4u, buf, 16u, &n),
                 NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);

    /* Atomic queue_wait 64-bit: pending wait + exact packet. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_wait(&e, qc, ev, val, 0xFFFFFFFFFFFFFFFFull, 8u,
                                       buf, 8u, &n), NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 0u);
    CHECK_EQ_I32(nvmtl_sync_queue_wait(&e, qc, ev, val, 0xFFFFFFFFFFFFFFFFull, 8u,
                                       buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 9u);
    CHECK_EQ_U32(buf[0], 0xC0079300u);
    CHECK_EQ_U32(buf[1], 0x15u);
    CHECK_EQ_U32(buf[2], 0x12345678u);
    CHECK_EQ_U32(buf[3], 0xFFFF8000u);
    CHECK_EQ_U32(buf[4], 0x00000005u);
    CHECK_EQ_U32(buf[5], 0x00000001u);
    CHECK_EQ_U32(buf[6], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[7], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[8], 8u);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 1u);

    /* 32-bit queue_wait on low mask emits WAIT_REG_MEM. */
    CHECK_EQ_I32(nvmtl_sync_queue_wait(&e, qc, ev, 5ull, 0xFFFFFFFFull, 4u,
                                       buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 7u);
    CHECK_EQ_U32(buf[0], 0xC0053C00u);
    CHECK_EQ_U32(buf[1], 0x15u);
    CHECK_EQ_U32(buf[2], 0x12345678u);
    CHECK_EQ_U32(buf[3], 0xFFFF8000u);
    CHECK_EQ_U32(buf[4], 5u);
    CHECK_EQ_U32(buf[5], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[6], 4u);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 2u);

    /* Atomic queue_signal on self-deadlock: state and buffer untouched. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_wait(&e, qg, ev, val + 1ull, 0xFFFFFFFFFFFFFFFFull, 4u,
                                       buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qg), 1u);
    size_t n2 = 0u;
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_signal(&e, qg, ev, val + 1ull,
                                         NVMTL_SYNC_SIGNAL_CS_DONE, buf, 16u, &n2),
                 NVMTL_SYNC_ERR_DEADLOCK);
    CHECK_EQ_U64(n2, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_U64(e.events[ev].signaled_value, val);

    /* Retire val: releases qc's two waits (<= 5<<32|5? second wait 5 yes), leaves qg pending. */
    CHECK_EQ_I32(nvmtl_sync_retire_signal(&e, ev, val), NVMTL_SYNC_OK);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qc), 0u);
    CHECK_EQ_U32(nvmtl_sync_pending_wait_count(&e, qg), 1u);
    nvmtl_sync_stats st;
    nvmtl_sync_get_stats(&e, &st);
    CHECK_EQ_U64(st.pm4_dwords_emitted, 8u + 9u + 7u + 9u);
    CHECK_EQ_U64(st.waits_total, 3u);
    CHECK_EQ_U64(st.waits_satisfied, 2u);
    CHECK_EQ_U64(st.deadlock_rejections, 1u);

    /* ---- MTLFence state + GFX/COMPUTE PM4 wrappers ---- */
    uint32_t f0 = 0u, f1 = 0u, f2 = 0u;
    CHECK_EQ_I32(nvmtl_sync_add_fence(&e, 0x0000006000000008ull, &f0), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_fence(&e, 0x0000006000000010ull, &f1), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_add_fence(&e, 0x0000006000000018ull, &f2), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_fence_update(&e, qg, f0), NVMTL_SYNC_OK);
    uint64_t fu = 0u, fw = 0u;
    CHECK_EQ_I32(nvmtl_sync_get_fence_state(&e, f0, &fu, &fw), NVMTL_SYNC_OK);
    CHECK_EQ_U64(fu, 1u);
    CHECK_EQ_U64(fw, 0u);
    CHECK_EQ_I32(nvmtl_sync_fence_update(&e, qc, f0), NVMTL_SYNC_ERR_FENCE_SCOPE);
    CHECK_EQ_I32(nvmtl_sync_fence_wait(&e, qc, f0), NVMTL_SYNC_ERR_FENCE_SCOPE);
    CHECK_EQ_I32(nvmtl_sync_fence_wait(&e, qg, f1), NVMTL_SYNC_ERR_ORDER);
    CHECK_EQ_I32(nvmtl_sync_fence_update(&e, qg, f1), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_fence_wait(&e, qg, f1), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_fence_wait(&e, qg, f0), NVMTL_SYNC_OK);
    CHECK_EQ_I32(nvmtl_sync_fence_update(&e, 99u, f0), NVMTL_SYNC_ERR_NOT_FOUND);
    CHECK_EQ_I32(nvmtl_sync_fence_update(&e, qg, 99u), NVMTL_SYNC_ERR_NOT_FOUND);
    CHECK_EQ_I32(nvmtl_sync_get_fence_state(&e, 99u, &fu, &fw), NVMTL_SYNC_ERR_NOT_FOUND);

    /* GFX fence wrapper update: 16 dwords exact. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qg, f0, 1, buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 16u);
    CHECK_EQ_U32(buf[0], 0xC0064900u);
    CHECK_EQ_U32(buf[1], 0x8070F52Du);
    CHECK_EQ_U32(buf[8], 0xC0065800u);
    CHECK_EQ_U32(buf[9], 0x00022800u);
    CHECK_EQ_U32(buf[10], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[11], 0x01FFFFFFu);
    CHECK_EQ_U32(buf[14], 0x80000000u);
    CHECK_EQ_U32(buf[15], 0u);
    CHECK_EQ_I32(nvmtl_sync_get_fence_state(&e, f0, &fu, &fw), NVMTL_SYNC_OK);
    CHECK_EQ_U64(fu, 2u);
    CHECK_EQ_U64(fw, 1u);

    /* Capacity refusal and cross-queue scope refusal leave state/buffer untouched. */
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qg, f0, 0, buf, 15u, &n),
                 NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_get_fence_state(&e, f0, &fu, &fw), NVMTL_SYNC_OK);
    CHECK_EQ_U64(fw, 1u);
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qc, f0, 0, buf, 16u, &n),
                 NVMTL_SYNC_ERR_FENCE_SCOPE);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_U32(buf[0], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qg, f0, 2, buf, 16u, &n), NVMTL_SYNC_ERR_ARG);
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qg, f0, 0, buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 16u);
    CHECK_EQ_I32(nvmtl_sync_get_fence_state(&e, f0, &fu, &fw), NVMTL_SYNC_OK);
    CHECK_EQ_U64(fu, 2u);
    CHECK_EQ_U64(fw, 2u);

    /* COMPUTE fence wrapper on a compute-owned fence: 10 dwords exact. */
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qc, f2, 1, buf, 9u, &n),
                 NVMTL_SYNC_ERR_OVERFLOW);
    CHECK_EQ_U64(n, 0u);
    for (size_t i = 0; i < 16u; i++) buf[i] = 0xDEADBEEFu;
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qc, f2, 1, buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 10u);
    CHECK_EQ_U32(buf[0], 0xC0004600u);
    CHECK_EQ_U32(buf[1], 0x00000407u);
    CHECK_EQ_U32(buf[2], 0xC0065800u);
    CHECK_EQ_U32(buf[3], 0u);
    CHECK_EQ_U32(buf[4], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[5], 0x00FFFFFFu);
    CHECK_EQ_U32(buf[6], 0u);
    CHECK_EQ_U32(buf[7], 0u);
    CHECK_EQ_U32(buf[8], 0x0000000Au);
    CHECK_EQ_U32(buf[9], 0x0000C381u);
    CHECK_EQ_U32(buf[10], 0xDEADBEEFu);
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qg, f2, 0, buf, 16u, &n),
                 NVMTL_SYNC_ERR_FENCE_SCOPE);
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qc, f2, 0, buf, 16u, &n), NVMTL_SYNC_OK);
    CHECK_EQ_U64(n, 10u);
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qs, f2, 1, buf, 16u, &n), NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_U64(n, 0u);
    CHECK_EQ_I32(nvmtl_sync_queue_fence(&e, qv, f2, 1, buf, 16u, &n), NVMTL_SYNC_ERR_DOMAIN);
    CHECK_EQ_I32(nvmtl_sync_get_fence_state(&e, f2, &fu, &fw), NVMTL_SYNC_OK);
    CHECK_EQ_U64(fu, 1u);
    CHECK_EQ_U64(fw, 1u);

    nvmtl_sync_get_stats(&e, &st);
    CHECK_EQ_U32(st.fence_count, 3u);
    CHECK_EQ_U64(st.fence_updates_total, 4u);
    CHECK_EQ_U64(st.fence_waits_total, 4u);
    CHECK_EQ_U64(st.pm4_dwords_emitted, (8u + 9u + 7u + 9u) + 16u + 16u + 10u + 10u);
}

int main(void) {
    test_scratch();
    test_heap();
    test_sync_pm4();
    test_sync_timeline();
    test_sync_wrappers_fences();
    printf("test_native_scratch_heap_sync: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
