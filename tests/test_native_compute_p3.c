/*
 * test_native_compute_p3.c - Offline unit tests for Native Compute P3 (Item 180 / P6-3):
 *   1. GFX11 2D & 2D-Array writable storage texture (UAV image store) SRD construction across
 *      all 6 admitted writable formats (`RGBA8_UNORM`, `BGRA8_UNORM`, `RGBA16_FLOAT`,
 *      `RGBA32_FLOAT`, `R32_FLOAT`, `R32_UINT`), verifying exact `SQ_IMG_RSRC_WORD0..7` bits.
 *   2. Fail-closed UAV refusals (read-only texture, direct `RGBA8_SRGB`/`BGRA8_SRGB`,
 *      unsupported formats like `R8_UNORM`/`R32_SINT`, MSAA > 1, multi-mip > 1, 1D/3D/Cube/2D_MS,
 *      misaligned VA/pitch/slice stride, non-canonical 2D-array pitch, backing BO OOB), proving
 *      output SRD words stay completely untouched on refusal.
 *   3. Post-UAV-store GFX11 L1/L2 coherency (`PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH)` +
 *      `PKT3_ACQUIRE_MEM` with `GCR_CNTL=0x0000C381` TCP/GL1/GL2 writeback/invalidate) emitted
 *      both inter-dispatch and trailing before `0xFFFF1000` in `nvmtl_native_submit_batch_p3()`
 *      and `nvmtl_native_async_submit()`.
 *   4. Pure-C11 AIR -> NIR + P2/P3 ABI integration bridge (`nvmtl_native_p3_air_prepare()`):
 *      buffers + scalars + overflow arg-table + 2D & 2D-Array SRV + UAV + sampler Set-0 tables +
 *      dynamic LDS + atomics + Wave32 interlock + fail-closed refusals.
 *   5. Real-world `llama.cpp` / `MLX` ML/LLM operator dispatch pattern verification:
 *        - RMSNorm / Softmax (dynamic LDS reduction + chained barrier)
 *        - Quantized Matmul / GEMV (multi-buffer weights + output + 2D TGID_X/Y + TIDIG + Wave32)
 *        - Batched Token / MoE Indirect (consecutive `PKT3_DISPATCH_INDIRECT` `0xC0021602`, zero
 *          `PKT3_SET_BASE`, atomic counters + coherency + single EOP fence)
 *        - 2D / 2D-Array Image Filter UAV (sampled input SRD + writable storage UAV SRD +
 *          post-write L1/L2 coherency flush)
 *   6. Strict default-OFF safety (`NVMTL_COMPUTE_P3=1` + `NVMTL_COMPUTE_BACKEND=native`,
 *      `WindowServer` exclusion, `NVMTL_NO_NATIVE_COMPUTE=1` kill switch) and P3 telemetry.
 *
 * Strictly offline CPU-only (ASan + UBSan). Zero live GPU submissions.
 *
 * SPDX-License-Identifier: MIT
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_tex.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_compute.h"
#include "nvmtl_native_async.h"
#include "nvmtl_native_compute_p3.h"
#include "nvmtl_gfx1103_vecadd_set0_u32.h"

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
        fprintf(stderr, "FAIL %s:%d: %s == %llu, expected %llu\n", \
                __FILE__, __LINE__, #a, (unsigned long long)a_, (unsigned long long)b_); \
        g_failures++; \
    } \
} while (0)

/* ---- Synchronous mock transport (captures IB verbatim) ----------------------------------------- */

typedef struct {
    uint32_t        submits;
    uint32_t        waits;
    uint64_t        next_seq;
    const uint32_t *ib_cpu_ptr;
    uint32_t        last_ib[4096];
    size_t          last_ib_dwords;
} sync_mock;

static int sync_mock_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t n_dwords,
                               nvmtl_pm4_ip_type ip, uint64_t *out_seqno)
{
    sync_mock *m = (sync_mock *)ctx;
    (void)ctx_id; (void)ip; (void)ib_gpu_va;
    if (!m || !m->ib_cpu_ptr || !n_dwords || n_dwords > 4096u) return 0;
    memcpy(m->last_ib, m->ib_cpu_ptr, (size_t)n_dwords * sizeof(uint32_t));
    m->last_ib_dwords = n_dwords;
    m->submits++;
    *out_seqno = ++m->next_seq;
    return 1;
}

static int sync_mock_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    sync_mock *m = (sync_mock *)ctx;
    (void)seqno; (void)timeout_ns;
    m->waits++;
    if (retired) *retired = 1;
    return 1;
}

/* ---- Host-backed mock transport for async ring tests ------------------------------------------- */

#define HM_MAX_BOS   256u
#define HM_LOW_BASE  0x0000000100000000ull
#define HM_LOW_LAST  (HM_LOW_BASE + 0x40000000ull)
#define HM_HIGH_BASE 0xFFFF800000000000ull
#define HM_HIGH_LAST (HM_HIGH_BASE + 0x40000000ull)

typedef struct {
    pthread_mutex_t lock;
    uint32_t        next_handle;
    uint64_t        next_seqno;
    uint64_t        submit_count;
    uint64_t        low_next, high_next;
    uint32_t        last_ib[4096];
    size_t          last_ib_dwords;
    struct { uint32_t handle; uint64_t gpu_va, size; void *mem; int live; } bo[HM_MAX_BOS];
    uint32_t        n_bo;
} async_mock;

static uint64_t hm_align_up(uint64_t v, uint64_t a)
{
    if (!a) a = 4096u;
    return (v + a - 1u) & ~(a - 1u);
}

static void async_mock_init(async_mock *m)
{
    memset(m, 0, sizeof *m);
    pthread_mutex_init(&m->lock, NULL);
    m->low_next = HM_LOW_BASE;
    m->high_next = HM_HIGH_BASE;
}

static void async_mock_destroy(async_mock *m)
{
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live) { free(m->bo[i].mem); m->bo[i].live = 0; }
    }
    pthread_mutex_destroy(&m->lock);
}

static int hm_alloc_window(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                           uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    async_mock *m = (async_mock *)ctx;
    (void)domain;
    if (!m || !size || !handle || !gpu_va || !out_size) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->n_bo >= HM_MAX_BOS) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t rounded = hm_align_up(size, 4096u);
    const uint64_t step = align < 0x10000u ? 0x10000u : align;
    const uint64_t base = high ? m->high_next : m->low_next;
    const uint64_t last = high ? HM_HIGH_LAST : HM_LOW_LAST;
    const uint64_t va = hm_align_up(base, step);
    if (va + rounded - 1u < va || va + rounded - 1u > last) {
        pthread_mutex_unlock(&m->lock);
        return 0;
    }
    void *mem = calloc(1, (size_t)rounded);
    if (!mem) { pthread_mutex_unlock(&m->lock); return 0; }
    uint32_t slot = m->n_bo;
    for (uint32_t i = 0; i < m->n_bo; i++) if (!m->bo[i].live) { slot = i; break; }
    if (slot == m->n_bo) m->n_bo++;
    const uint32_t h = ++m->next_handle;
    m->bo[slot].handle = h;
    m->bo[slot].gpu_va = va;
    m->bo[slot].size = rounded;
    m->bo[slot].mem = mem;
    m->bo[slot].live = 1;
    if (high) m->high_next = hm_align_up(va + rounded, 0x10000u);
    else m->low_next = hm_align_up(va + rounded, 0x10000u);
    pthread_mutex_unlock(&m->lock);
    *handle = h;
    *gpu_va = va;
    *out_size = rounded;
    return 1;
}

static int hm_bo_alloc(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                       uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    return hm_alloc_window(ctx, size, align, domain, 0, handle, gpu_va, out_size);
}

static int hm_bo_free(void *ctx, uint32_t handle)
{
    async_mock *m = (async_mock *)ctx;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) {
            free(m->bo[i].mem);
            m->bo[i].mem = NULL;
            m->bo[i].live = 0;
            pthread_mutex_unlock(&m->lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void *hm_map(void *ctx, uint32_t handle)
{
    async_mock *m = (async_mock *)ctx;
    void *p = NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) { p = m->bo[i].mem; break; }
    }
    pthread_mutex_unlock(&m->lock);
    return p;
}

static int hm_ctx_create(void *ctx, uint32_t *out_id)
{
    (void)ctx;
    *out_id = 1u;
    return 1;
}

static int hm_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_va, uint32_t n_dwords,
                        nvmtl_pm4_ip_type ip, uint64_t *out_seqno)
{
    async_mock *m = (async_mock *)ctx;
    (void)ctx_id; (void)ip;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (!m->bo[i].live) continue;
        if (ib_va >= m->bo[i].gpu_va &&
            ib_va + (uint64_t)n_dwords * 4ull <= m->bo[i].gpu_va + m->bo[i].size &&
            n_dwords <= 4096u) {
            const uint8_t *src = (const uint8_t *)m->bo[i].mem + (ib_va - m->bo[i].gpu_va);
            memcpy(m->last_ib, src, (size_t)n_dwords * sizeof(uint32_t));
            m->last_ib_dwords = n_dwords;
            break;
        }
    }
    m->submit_count++;
    const uint64_t seq = ++m->next_seqno;
    pthread_mutex_unlock(&m->lock);
    *out_seqno = seq;
    return 1;
}

static int hm_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    (void)ctx; (void)seqno; (void)timeout_ns;
    if (retired) *retired = 1;
    return 1;
}

/* ---- Helpers ----------------------------------------------------------------------------------- */

static nvmtl_pm4_stage1c_dispatch make_base_dispatch(uint64_t isa_va, uint32_t n_ud)
{
    nvmtl_pm4_stage1c_dispatch d;
    memset(&d, 0, sizeof d);
    d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    d.isa_gpu_va = isa_va;
    d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    d.rsrc2 = (NVMTL_GFX1103_VECADD_SET0_U32_RSRC2 & ~NVMTL_RSRC2_USER_SGPR_MASK) |
              ((n_ud << NVMTL_RSRC2_USER_SGPR_SHIFT) & NVMTL_RSRC2_USER_SGPR_MASK);
    d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    d.wave_size = 32u;
    d.tg_size[0] = 64u; d.tg_size[1] = 1u; d.tg_size[2] = 1u;
    d.grid[0] = 4u; d.grid[1] = 1u; d.grid[2] = 1u;
    d.n_user_data = n_ud;
    for (uint32_t i = 0; i < n_ud && i < NVMTL_PM4_MAX_USER_DATA; i++) {
        d.user_data[i] = 0x1000u + i * 4u;
    }
    return d;
}

static nvmtl_gfx11_uav_tex_desc make_valid_uav_2d(nvmtl_gfx11_tex_format fmt,
                                                  uint32_t w, uint32_t h,
                                                  uint64_t gpu_va)
{
    nvmtl_gfx11_uav_tex_desc u;
    memset(&u, 0, sizeof u);
    u.tex_type = NVMTL_GFX11_TEX_TYPE_2D;
    u.format = fmt;
    u.gpu_va = gpu_va;
    u.width = w;
    u.height = h;
    u.array_len = 1u;
    u.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(w, fmt);
    u.slice_stride_bytes = (uint64_t)u.row_pitch_bytes * (uint64_t)h;
    u.size_bytes = u.slice_stride_bytes;
    u.sample_count = 1u;
    u.mip_levels = 1u;
    u.writable = 1;
    return u;
}

static nvmtl_gfx11_uav_tex_desc make_valid_uav_2d_array(nvmtl_gfx11_tex_format fmt,
                                                        uint32_t w, uint32_t h, uint32_t layers,
                                                        uint64_t gpu_va)
{
    nvmtl_gfx11_uav_tex_desc u;
    memset(&u, 0, sizeof u);
    u.tex_type = NVMTL_GFX11_TEX_TYPE_2D_ARRAY;
    u.format = fmt;
    u.gpu_va = gpu_va;
    u.width = w;
    u.height = h;
    u.array_len = layers;
    u.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(w, fmt);
    u.slice_stride_bytes = (uint64_t)u.row_pitch_bytes * (uint64_t)h;
    u.size_bytes = u.slice_stride_bytes * (uint64_t)layers;
    u.sample_count = 1u;
    u.mip_levels = 1u;
    u.writable = 1;
    return u;
}

static nvmtl_gfx11_sampler_desc make_simple_sampler(void)
{
    nvmtl_gfx11_sampler_desc s;
    memset(&s, 0, sizeof s);
    s.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    s.address_v = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    s.address_w = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    s.mag_filter = NVMTL_GFX11_FILTER_LINEAR;
    s.min_filter = NVMTL_GFX11_FILTER_LINEAR;
    s.mip_filter = NVMTL_GFX11_MIP_NONE;
    s.border_color = NVMTL_GFX11_BORDER_OPAQUE_BLACK;
    s.max_anisotropy = 1u;
    s.min_lod = 0.0f;
    s.max_lod = 0.0f;
    return s;
}

/* ---- Test 1: GFX11 2D & 2D-Array Writable Storage UAV SRDs (All 6 Formats) --------------------- */

static void test_uav_writable_srd_formats(void)
{
    const nvmtl_gfx11_tex_format ok_fmts[6] = {
        NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,
        NVMTL_GFX11_TEX_FMT_BGRA8_UNORM,
        NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT,
        NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT,
        NVMTL_GFX11_TEX_FMT_R32_FLOAT,
        NVMTL_GFX11_TEX_FMT_R32_UINT,
    };

    for (size_t i = 0; i < 6; i++) {
        const nvmtl_gfx11_tex_format fmt = ok_fmts[i];
        CHECK(nvmtl_gfx11_tex_format_uav_writable(fmt) == 1);

        /* 2D writable UAV SRD must match exact GFX11 SW_LINEAR 2D SRD fields. */
        nvmtl_gfx11_uav_tex_desc u2d = make_valid_uav_2d(fmt, 64u, 32u, 0x0000000120000000ull + i * 0x100000ull);
        uint32_t uav_srd[8] = {0}, ref_srd[8] = {0};
        nvmtl_gfx11_uav_status ust = NVMTL_GFX11_UAV_ERR_ARG;
        CHECK_EQ_U32(nvmtl_pm4_write_gfx11_uav_tex_srd(&u2d, uav_srd, &ust), NVMTL_PM4_OK);
        CHECK_EQ_U32(ust, NVMTL_GFX11_UAV_OK);

        nvmtl_gfx11_tex2d_linear_desc ref2d;
        memset(&ref2d, 0, sizeof ref2d);
        ref2d.gpu_va = u2d.gpu_va;
        ref2d.size_bytes = u2d.size_bytes;
        ref2d.format = u2d.format;
        ref2d.width = u2d.width;
        ref2d.height = u2d.height;
        ref2d.row_pitch_bytes = u2d.row_pitch_bytes;
        CHECK_EQ_U32(nvmtl_pm4_write_gfx11_tex2d_linear(&ref2d, ref_srd), NVMTL_PM4_OK);
        CHECK(memcmp(uav_srd, ref_srd, sizeof uav_srd) == 0);
        CHECK_EQ_U32((uav_srd[3] >> 28) & 0xFu, NVMTL_GFX11_SQ_RSRC_IMG_2D);

        /* 2D-Array writable UAV SRD (4 layers) must match exact GFX11 SW_LINEAR 2D_ARRAY SRD fields. */
        nvmtl_gfx11_uav_tex_desc uarr = make_valid_uav_2d_array(fmt, 32u, 16u, 4u, 0x0000000130000000ull + i * 0x100000ull);
        uint32_t arr_srd[8] = {0}, ref_arr[8] = {0};
        ust = NVMTL_GFX11_UAV_ERR_ARG;
        CHECK_EQ_U32(nvmtl_pm4_write_gfx11_uav_tex_srd(&uarr, arr_srd, &ust), NVMTL_PM4_OK);
        CHECK_EQ_U32(ust, NVMTL_GFX11_UAV_OK);

        nvmtl_gfx11_tex2d_array_linear_desc refa;
        memset(&refa, 0, sizeof refa);
        refa.gpu_va = uarr.gpu_va;
        refa.size_bytes = uarr.size_bytes;
        refa.format = uarr.format;
        refa.width = uarr.width;
        refa.height = uarr.height;
        refa.array_len = uarr.array_len;
        refa.row_pitch_bytes = uarr.row_pitch_bytes;
        CHECK_EQ_U32(nvmtl_pm4_write_gfx11_tex2d_array_linear(&refa, ref_arr), NVMTL_PM4_OK);
        CHECK(memcmp(arr_srd, ref_arr, sizeof arr_srd) == 0);
        CHECK_EQ_U32((arr_srd[3] >> 28) & 0xFu, NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY);
        CHECK_EQ_U32(arr_srd[4] & 0x1FFFu, 3u); /* last_layer = array_len - 1 = 3 */
    }

    /* BGRA8Unorm swizzle verification (Z, Y, X, W + BC_SWIZZLE_ZYXW). */
    {
        nvmtl_gfx11_uav_tex_desc bgra = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_BGRA8_UNORM, 64u, 64u, 0x0000000140000000ull);
        uint32_t srd[8] = {0};
        CHECK_EQ_U32(nvmtl_pm4_write_gfx11_uav_tex_srd(&bgra, srd, NULL), NVMTL_PM4_OK);
        CHECK_EQ_U32((srd[3] >> 0) & 7u, NVMTL_GFX11_SQ_SEL_Z);
        CHECK_EQ_U32((srd[3] >> 3) & 7u, NVMTL_GFX11_SQ_SEL_Y);
        CHECK_EQ_U32((srd[3] >> 6) & 7u, NVMTL_GFX11_SQ_SEL_X);
        CHECK_EQ_U32((srd[3] >> 9) & 7u, NVMTL_GFX11_SQ_SEL_W);
        CHECK_EQ_U32((srd[3] >> 25) & 7u, NVMTL_GFX11_BC_SWIZZLE_ZYXW);
    }

    /* 2D custom padded row pitch (multiple of 256B and bpp) is admitted; slice_stride==0 defaults cleanly. */
    {
        nvmtl_gfx11_uav_tex_desc u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 17u, 11u, 0x0000000142000000ull);
        u.row_pitch_bytes += 256u;
        u.slice_stride_bytes = 0u;
        u.size_bytes = (uint64_t)u.row_pitch_bytes * (uint64_t)u.height;
        uint32_t srd[8] = {0};
        CHECK_EQ_U32(nvmtl_pm4_write_gfx11_uav_tex_srd(&u, srd, NULL), NVMTL_PM4_OK);
    }
}

/* ---- Test 2: Fail-Closed UAV Refusals & Output Immutability ------------------------------------ */

static void test_uav_fail_closed_refusals(void)
{
    const uint32_t sentinel[8] = {
        0xCAFE0001u, 0xCAFE0002u, 0xCAFE0003u, 0xCAFE0004u,
        0xCAFE0005u, 0xCAFE0006u, 0xCAFE0007u, 0xCAFE0008u
    };
    uint32_t out[8];
    nvmtl_gfx11_uav_status ust = NVMTL_GFX11_UAV_OK;

    /* Helper macro checking refusal + exact status + untouched output buffer. */
#define EXPECT_UAV_REJECT(desc_expr, want_ust) do { \
    memcpy(out, sentinel, sizeof out); \
    ust = NVMTL_GFX11_UAV_OK; \
    CHECK(nvmtl_pm4_write_gfx11_uav_tex_srd(&(desc_expr), out, &ust) != NVMTL_PM4_OK); \
    CHECK_EQ_U32(ust, (want_ust)); \
    CHECK(memcmp(out, sentinel, sizeof out) == 0); \
    CHECK(nvmtl_gfx11_uav_status_name(ust) != NULL); \
} while (0)

    /* 1. Read-only texture refused. */
    {
        nvmtl_gfx11_uav_tex_desc u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
        u.writable = 0;
        EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_READ_ONLY);
    }
    /* 2. Direct sRGB formats refused without linear UNORM twin. */
    {
        CHECK(nvmtl_gfx11_tex_format_uav_writable(NVMTL_GFX11_TEX_FMT_RGBA8_SRGB) == 0);
        CHECK(nvmtl_gfx11_tex_format_uav_writable(NVMTL_GFX11_TEX_FMT_BGRA8_SRGB) == 0);
        nvmtl_gfx11_uav_tex_desc u1 = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
        u1.format = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;
        EXPECT_UAV_REJECT(u1, NVMTL_GFX11_UAV_ERR_FORMAT_SRGB);
        u1.format = NVMTL_GFX11_TEX_FMT_BGRA8_SRGB;
        EXPECT_UAV_REJECT(u1, NVMTL_GFX11_UAV_ERR_FORMAT_SRGB);
    }
    /* 3. Unsupported storage formats (R8_UNORM, RG8_UNORM, R16_FLOAT, R32_SINT, INVALID/compressed). */
    {
        const nvmtl_gfx11_tex_format bad_fmts[] = {
            NVMTL_GFX11_TEX_FMT_INVALID,
            NVMTL_GFX11_TEX_FMT_R8_UNORM,
            NVMTL_GFX11_TEX_FMT_R8_UINT,
            NVMTL_GFX11_TEX_FMT_RG8_UNORM,
            NVMTL_GFX11_TEX_FMT_R16_FLOAT,
            NVMTL_GFX11_TEX_FMT_R32_SINT,
            NVMTL_GFX11_TEX_FMT_COUNT,
        };
        for (size_t i = 0; i < sizeof(bad_fmts) / sizeof(bad_fmts[0]); i++) {
            CHECK(nvmtl_gfx11_tex_format_uav_writable(bad_fmts[i]) == 0);
            nvmtl_gfx11_uav_tex_desc u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
            u.format = bad_fmts[i];
            EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_FORMAT_UNSUPPORTED);
        }
    }
    /* 4. Unsupported texture types (1D, 3D, Cube) and MSAA2D. */
    {
        const nvmtl_gfx11_tex_type bad_types[] = {
            NVMTL_GFX11_TEX_TYPE_INVALID,
            NVMTL_GFX11_TEX_TYPE_1D,
            NVMTL_GFX11_TEX_TYPE_3D,
            NVMTL_GFX11_TEX_TYPE_CUBE,
        };
        for (size_t i = 0; i < sizeof(bad_types) / sizeof(bad_types[0]); i++) {
            nvmtl_gfx11_uav_tex_desc u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
            u.tex_type = bad_types[i];
            EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_TYPE);
        }
        nvmtl_gfx11_uav_tex_desc ums = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
        ums.tex_type = NVMTL_GFX11_TEX_TYPE_2D_MS;
        EXPECT_UAV_REJECT(ums, NVMTL_GFX11_UAV_ERR_MSAA);
    }
    /* 5. MSAA (sample_count > 1) and multi-mip (mip_levels > 1) refused. */
    {
        nvmtl_gfx11_uav_tex_desc u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
        u.sample_count = 4u;
        EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_MSAA);
        u.sample_count = 1u;
        u.mip_levels = 2u;
        EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_MIP);
    }
    /* 6. Misaligned VA, pitch, 2D-array non-canonical pitch, slice stride, and backing BO OOB. */
    {
        nvmtl_gfx11_uav_tex_desc u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000080ull);
        EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_VA_ALIGN);

        u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
        u.row_pitch_bytes = 128u; /* not 256B aligned */
        EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_PITCH);

        u = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x100000000ull);
        u.size_bytes -= 4u;
        EXPECT_UAV_REJECT(u, NVMTL_GFX11_UAV_ERR_BOUNDS);

        nvmtl_gfx11_uav_tex_desc ua = make_valid_uav_2d_array(NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 32u, 16u, 4u, 0x100000000ull);
        ua.row_pitch_bytes += 256u; /* 2D-array requires canonical pitch */
        ua.slice_stride_bytes = (uint64_t)ua.row_pitch_bytes * ua.height;
        ua.size_bytes = ua.slice_stride_bytes * ua.array_len;
        EXPECT_UAV_REJECT(ua, NVMTL_GFX11_UAV_ERR_PITCH);

        ua = make_valid_uav_2d_array(NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 32u, 16u, 4u, 0x100000000ull);
        ua.slice_stride_bytes += 256u; /* non-canonical slice stride */
        ua.size_bytes = ua.slice_stride_bytes * ua.array_len;
        EXPECT_UAV_REJECT(ua, NVMTL_GFX11_UAV_ERR_SLICE_STRIDE);

        ua = make_valid_uav_2d_array(NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 32u, 16u, 0u, 0x100000000ull);
        EXPECT_UAV_REJECT(ua, NVMTL_GFX11_UAV_ERR_DIMS);
    }

#undef EXPECT_UAV_REJECT
}

/* ---- Test 3: Post-UAV-Store L1/L2 Coherency Emission & Set-0 Mixed Array Table ----------------- */

static void test_uav_coherency_and_mixed_set0(void)
{
    /* Direct coherency packet emission check. */
    {
        uint32_t buf[16] = {0};
        nvmtl_pm4_cmd cmd;
        CHECK_EQ_U32(nvmtl_pm4_begin(&cmd, buf, 16u), NVMTL_PM4_OK);
        CHECK_EQ_U32(nvmtl_native_p3_emit_uav_coherency(&cmd), NVMTL_PM4_OK);
        CHECK_EQ_U32(cmd.count_dwords, NVMTL_P3_UAV_COHERENCY_DWORDS);
        CHECK_EQ_U32(buf[0], NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH);
        CHECK_EQ_U32(buf[1], NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH);
        CHECK_EQ_U32(buf[2], 0xC0065800u);
        CHECK_EQ_U32(buf[9], NVMTL_P3_UAV_COHERENCY_GCR_CNTL);

        /* Overflow leaves cmd untouched. */
        nvmtl_pm4_cmd small;
        CHECK_EQ_U32(nvmtl_pm4_begin(&small, buf, 9u), NVMTL_PM4_OK);
        CHECK_EQ_U32(nvmtl_native_p3_emit_uav_coherency(&small), NVMTL_PM4_ERR_OVERFLOW);
        CHECK_EQ_U32(small.count_dwords, 0u);
    }

    /* Set-0 mixed table with 2D-Array sampled image + 2D-Array writable UAV + sampler. */
    {
        nvmtl_pm4_set0_mixed_table tbl;
        memset(&tbl, 0, sizeof tbl);
        tbl.table_va = 0xFFFF800000020000ull;
        tbl.ptr_sgprs = 1u;
        tbl.n_entries = 3u;

        tbl.entries[0].binding = 0u;
        tbl.entries[0].kind = NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY;
        tbl.entries[0].bound = 1;
        tbl.entries[0].u.tex_array.gpu_va = 0x0000000101000000ull;
        tbl.entries[0].u.tex_array.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        tbl.entries[0].u.tex_array.width = 64u;
        tbl.entries[0].u.tex_array.height = 32u;
        tbl.entries[0].u.tex_array.array_len = 4u;
        tbl.entries[0].u.tex_array.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(64u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM);
        tbl.entries[0].u.tex_array.size_bytes =
            (uint64_t)tbl.entries[0].u.tex_array.row_pitch_bytes * 32u * 4u;

        tbl.entries[1].binding = 1u;
        tbl.entries[1].kind = NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY;
        tbl.entries[1].bound = 1;
        tbl.entries[1].u.uav = make_valid_uav_2d_array(NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 64u, 32u, 4u, 0x0000000102000000ull);

        tbl.entries[2].binding = 2u;
        tbl.entries[2].kind = NVMTL_SET0_DESC_SAMPLER;
        tbl.entries[2].bound = 1;
        tbl.entries[2].u.samp = make_simple_sampler();

        uint8_t bytes[NVMTL_SET0_MIXED_MAX_BYTES];
        memset(bytes, 0, sizeof bytes);
        nvmtl_set0_mixed_layout lay;
        CHECK_EQ_U32(nvmtl_pm4_write_set0_mixed_table(&tbl, bytes, sizeof bytes, &lay), NVMTL_PM4_OK);
        /* 2x 32B images (pass 1) + 1x 16B sampler (pass 2) = 80B raw -> 128B aligned table. */
        CHECK_EQ_U32(lay.raw_size, 80u);
        CHECK_EQ_U32(lay.table_bytes, 128u);
        const nvmtl_set0_layout_entry *uav_le = nvmtl_gfx11_set0_layout_find(&lay, 1u);
        CHECK(uav_le != NULL);
        uint32_t uav_w3 = 0;
        if (uav_le) memcpy(&uav_w3, bytes + uav_le->offset + 12u, 4u);
        CHECK_EQ_U32((uav_w3 >> 28) & 0xFu, NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY);

        /* Invalid UAV (direct sRGB) inside mixed Set-0 table fails closed. */
        tbl.entries[1].u.uav.format = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;
        CHECK(nvmtl_pm4_write_set0_mixed_table(&tbl, bytes, sizeof bytes, &lay) != NVMTL_PM4_OK);
    }
}

/* ---- Test 4: Pure-C11 AIR -> NIR + P2/P3 ABI Integration Bridge -------------------------------- */

static void test_air_nir_p3_abi_bridge(void)
{
    nvmtl_air_nir_compiled c;
    memset(&c, 0, sizeof c);
    c.isa = (uint8_t *)(uintptr_t)nvmtl_gfx1103_vecadd_set0_u32_isa;
    c.isa_bytes = NVMTL_GFX1103_VECADD_SET0_U32_ISA_BYTES;
    c.wave_size = 32u;
    c.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    c.rsrc2 = (NVMTL_GFX1103_VECADD_SET0_U32_RSRC2 & ~NVMTL_RSRC2_USER_SGPR_MASK) |
              ((7u << NVMTL_RSRC2_USER_SGPR_SHIFT) & NVMTL_RSRC2_USER_SGPR_MASK);
    c.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    c.lds_bytes = 512u;
    c.tg[0] = 64u; c.tg[1] = 1u; c.tg[2] = 1u;
    c.arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    c.user_sgpr_count = 7u; /* 2 buffers (4) + 1 scalar (1) + 1 desc_table (2) */
    c.n_buffers = 2u;
    c.n_scalars = 1u;
    c.n_arg_slots = 4u;
    c.arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER;     c.arg_slots[0].index = 0u; c.arg_slots[0].offset = 0u; c.arg_slots[0].size = 2u;
    c.arg_slots[1].kind = NULLARC_AIR_NIR_SLOT_BUFFER;     c.arg_slots[1].index = 1u; c.arg_slots[1].offset = 2u; c.arg_slots[1].size = 2u;
    c.arg_slots[2].kind = NULLARC_AIR_NIR_SLOT_SCALAR;     c.arg_slots[2].index = 0u; c.arg_slots[2].offset = 4u; c.arg_slots[2].size = 1u;
    c.arg_slots[3].kind = NULLARC_AIR_NIR_SLOT_DESC_TABLE; c.arg_slots[3].index = 0u; c.arg_slots[3].offset = 5u; c.arg_slots[3].size = 2u;
    c.has_textures = 1u;
    c.n_textures = 2u;
    c.n_samplers = 1u;
    c.desc_table_sgpr_offset = 5u;
    c.desc_table_bytes = 96u; /* 3 * 32B */
    c.n_tex_slots = 3u;
    c.tex_slots[0].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D;       c.tex_slots[0].metal_index = 0u; c.tex_slots[0].table_byte_off = 0u;  c.tex_slots[0].access_write = 0u;
    c.tex_slots[1].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY; c.tex_slots[1].metal_index = 1u; c.tex_slots[1].table_byte_off = 32u; c.tex_slots[1].access_write = 1u;
    c.tex_slots[2].kind = NVMTL_AIR_NIR_TEX_KIND_SAMPLER;          c.tex_slots[2].metal_index = 0u; c.tex_slots[2].table_byte_off = 64u; c.tex_slots[2].access_write = 0u;

    nvmtl_air_nir_bindings b;
    memset(&b, 0, sizeof b);
    b.isa_gpu_va = 0x0000000100100000ull;
    b.tg[0] = 64u; b.tg[1] = 1u; b.tg[2] = 1u;
    b.grid[0] = 8u; b.grid[1] = 4u; b.grid[2] = 1u;
    b.n_buffers = 2u;
    b.buffer_va[0] = 0x0000000100200000ull;
    b.buffer_va[1] = 0x0000000100300000ull;
    b.n_scalars = 1u;
    b.scalar[0] = 42u;
    b.desc_table_va = 0xFFFF800000040000ull;
    b.nn_shader = 1;

    nvmtl_native_p3_air_bridge_req req;
    memset(&req, 0, sizeof req);
    req.compiled = &c;
    req.bindings = &b;
    req.has_dynamic_lds = 1;
    nvmtl_native_p2_lds_reset(&req.dynamic_lds);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&req.dynamic_lds, 0u, 2048u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
    req.atomic_op = NVMTL_NATIVE_ATOMIC_BUF_U32_ADD;
    req.atomic_shared_buffer = 1;
    req.has_prior_atomic_hazard = 1;
    req.has_coherency_barrier = 1;
    req.n_tex_bindings = 3u;

    req.tex_bindings[0].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D;
    req.tex_bindings[0].writable = 0;
    req.tex_bindings[0].srv_2d.gpu_va = 0x0000000100400000ull;
    req.tex_bindings[0].srv_2d.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    req.tex_bindings[0].srv_2d.width = 64u;
    req.tex_bindings[0].srv_2d.height = 64u;
    req.tex_bindings[0].srv_2d.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(64u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM);
    req.tex_bindings[0].srv_2d.size_bytes = (uint64_t)req.tex_bindings[0].srv_2d.row_pitch_bytes * 64u;

    req.tex_bindings[1].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY;
    req.tex_bindings[1].writable = 1;
    req.tex_bindings[1].uav = make_valid_uav_2d_array(NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 64u, 64u, 3u, 0x0000000100500000ull);

    req.tex_bindings[2].kind = NVMTL_AIR_NIR_TEX_KIND_SAMPLER;
    req.tex_bindings[2].writable = 0;
    req.tex_bindings[2].sampler = make_simple_sampler();

    nvmtl_native_p3_air_bridge_out out;
    nvmtl_native_p3_reject rej = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
    char err[256] = {0};
    CHECK_EQ_U32(nvmtl_native_p3_air_prepare(&req, &out, &rej, err, sizeof err), NVMTL_PM4_OK);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_NONE);
    CHECK_EQ_U32(out.total_lds_bytes, 2560u); /* 512 static + 2048 dynamic */
    CHECK_EQ_U32(out.lds_blocks_gfx11, 5u);   /* 2560 / 512 = 5 blocks */
    CHECK_EQ_U32((out.dispatch.rsrc2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT, 5u);
    CHECK_EQ_U32(out.uav_write_slots, 1u);
    CHECK_EQ_U32(out.srv_read_slots, 1u);
    CHECK_EQ_U32(out.sampler_slots, 1u);
    CHECK(out.needs_post_uav_coherency == 1);
    CHECK_EQ_U32(out.desc_table_bytes, 96u);
    CHECK_EQ_U32(out.dispatch.user_data[5], (uint32_t)(b.desc_table_va & 0xFFFFFFFFu));
    CHECK_EQ_U32(out.dispatch.user_data[6], (uint32_t)(b.desc_table_va >> 32));

    /* Fail-closed checks on AIR -> NIR P3 bridge: */
    /* A) Wave64 on NN shader violates Wave32 compute interlock. */
    {
        nvmtl_air_nir_compiled c_w64 = c;
        c_w64.wave_size = 64u;
        nvmtl_native_p3_air_bridge_req bad = req;
        bad.compiled = &c_w64;
        rej = NVMTL_NATIVE_P3_REJECT_NONE;
        CHECK_EQ_U32(nvmtl_native_p3_air_prepare(&bad, &out, &rej, err, sizeof err), NVMTL_PM4_ERR_WAVE64_NN);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK);
    }
    /* B) Direct sRGB UAV bound to AIR write texture slot fails closed. */
    {
        nvmtl_native_p3_air_bridge_req bad = req;
        bad.tex_bindings[1].uav.format = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;
        rej = NVMTL_NATIVE_P3_REJECT_NONE;
        CHECK_EQ_U32(nvmtl_native_p3_air_prepare(&bad, &out, &rej, err, sizeof err), NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB);
    }
    /* C) Read-only texture bound to AIR access_write=1 slot fails closed. */
    {
        nvmtl_native_p3_air_bridge_req bad = req;
        bad.tex_bindings[1].writable = 0;
        rej = NVMTL_NATIVE_P3_REJECT_NONE;
        CHECK_EQ_U32(nvmtl_native_p3_air_prepare(&bad, &out, &rej, err, sizeof err), NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY);
    }
    /* D) Dynamic + static LDS overflow (> 64 KiB) fails closed. */
    {
        nvmtl_native_p3_air_bridge_req bad = req;
        nvmtl_native_p2_lds_reset(&bad.dynamic_lds);
        CHECK_EQ_U32(nvmtl_native_p2_lds_set(&bad.dynamic_lds, 0u, 65536u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
        /* 512 static + 65536 dynamic = 66048 > 65536 -> overflow! */
        rej = NVMTL_NATIVE_P3_REJECT_NONE;
        CHECK_EQ_U32(nvmtl_native_p3_air_prepare(&bad, &out, &rej, err, sizeof err), NVMTL_PM4_ERR_LDS);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW);
    }
    /* E) Missing atomic coherency barrier on prior shared hazard fails closed. */
    {
        nvmtl_native_p3_air_bridge_req bad = req;
        bad.has_coherency_barrier = 0;
        rej = NVMTL_NATIVE_P3_REJECT_NONE;
        CHECK_EQ_U32(nvmtl_native_p3_air_prepare(&bad, &out, &rej, err, sizeof err), NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID);
    }
}

/* ---- Test 5: Real-World llama.cpp / MLX Operator Patterns (Batch P3 + Async Ring) -------------- */

static void test_llm_patterns_sync_and_async(void)
{
    uint32_t ib_buf[2048];
    sync_mock mock;
    memset(&mock, 0, sizeof mock);
    mock.ib_cpu_ptr = ib_buf;

    nvmtl_pm4_transport tr;
    memset(&tr, 0, sizeof tr);
    tr.ctx = &mock;
    tr.submit_ib = sync_mock_submit_ib;
    tr.wait_seq = sync_mock_wait_seq;

    nvmtl_native_p3_stats p3_stats;
    nvmtl_native_p3_stats_reset(&p3_stats);

    /* Pattern 1: RMSNorm / Softmax (2-pass dynamic LDS reduction + chained barrier). */
    {
        nvmtl_pm4_bda_dispatch d[2];
        memset(d, 0, sizeof d);
        d[0].d = make_base_dispatch(0x0000000100100000ull, 6u);
        d[0].d.grid[0] = 32u; d[0].d.grid[1] = 1u; d[0].d.grid[2] = 1u;
        d[0].d.tg_size[0] = 256u; d[0].d.tg_size[1] = 1u; d[0].d.tg_size[2] = 1u;
        d[1].d = make_base_dispatch(0x0000000100101000ull, 6u);
        d[1].d.grid[0] = 32u; d[1].d.grid[1] = 1u; d[1].d.grid[2] = 1u;
        d[1].d.tg_size[0] = 256u; d[1].d.tg_size[1] = 1u; d[1].d.tg_size[2] = 1u;

        int barriers[2] = { 0, 1 };
        int same_pipe[2] = { 0, 0 };
        nvmtl_native_batch_request req;
        memset(&req, 0, sizeof req);
        req.ib = ib_buf;
        req.ib_gpu_va = 0x0000000100080000ull;
        req.ib_capacity_dwords = 2048u;
        req.dispatches = d;
        req.barriers = barriers;
        req.same_pipeline = same_pipe;
        req.n_dispatches = 2u;
        req.ip = NVMTL_PM4_IP_COMPUTE;

        nvmtl_native_p3_dispatch_meta meta[2];
        memset(meta, 0, sizeof meta);
        meta[0].p2.static_lds_bytes = 512u;
        nvmtl_native_p2_lds_reset(&meta[0].p2.lds);
        CHECK_EQ_U32(nvmtl_native_p2_lds_set(&meta[0].p2.lds, 0u, 1024u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
        meta[1].p2.static_lds_bytes = 0u;
        nvmtl_native_p2_lds_reset(&meta[1].p2.lds);
        CHECK_EQ_U32(nvmtl_native_p2_lds_set(&meta[1].p2.lds, 0u, 2048u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);

        nvmtl_native_p3_batch_result res;
        nvmtl_native_p3_reject rej = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        CHECK_EQ_U32(nvmtl_native_submit_batch_p3(&tr, 1u, &req, meta, &rej, &res), NVMTL_PM4_OK);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_NONE);
        CHECK(res.base.retired == 1);

        nvmtl_native_p3_ib_audit audit;
        CHECK_EQ_U32(nvmtl_native_p3_audit_ib(mock.last_ib, mock.last_ib_dwords, &audit), NVMTL_PM4_OK);
        CHECK_EQ_U32(audit.dispatch_direct_count, 2u);
        CHECK_EQ_U32(audit.lds_blocks_max, 4u); /* 2048B / 512B = 4 */
        CHECK(audit.cs_partial_flush_count >= 1u);
        CHECK(audit.acquire_mem_c381_count >= 2u);
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_RMSNORM_SOFTMAX, &audit),
                     NVMTL_NATIVE_P3_REJECT_NONE);
        p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_RMSNORM_SOFTMAX]++;

        /* Negative: missing dynamic LDS must fail RMSNORM_SOFTMAX verification. */
        audit.lds_blocks_max = 0u;
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_RMSNORM_SOFTMAX, &audit),
                     NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW);
    }

    /* Pattern 2: Quantized Matmul / GEMV (multi-buffer weights + output + 2D TGID_X/Y + TIDIG + Wave32). */
    {
        nvmtl_pm4_bda_dispatch d;
        memset(&d, 0, sizeof d);
        d.d = make_base_dispatch(0x0000000100110000ull, 10u);
        d.d.rsrc2 |= NVMTL_RSRC2_TGID_X_EN | NVMTL_RSRC2_TGID_Y_EN |
                     (1u << NVMTL_RSRC2_TIDIG_COMP_CNT_SHIFT);
        d.d.tg_size[0] = 32u; d.d.tg_size[1] = 8u; d.d.tg_size[2] = 1u;
        d.d.grid[0] = 64u; d.d.grid[1] = 16u; d.d.grid[2] = 1u;

        int barriers[1] = { 0 };
        int same_pipe[1] = { 0 };
        nvmtl_native_batch_request req;
        memset(&req, 0, sizeof req);
        req.ib = ib_buf;
        req.ib_gpu_va = 0x0000000100080000ull;
        req.ib_capacity_dwords = 2048u;
        req.dispatches = &d;
        req.barriers = barriers;
        req.same_pipeline = same_pipe;
        req.n_dispatches = 1u;
        req.ip = NVMTL_PM4_IP_COMPUTE;

        nvmtl_native_p3_dispatch_meta meta;
        memset(&meta, 0, sizeof meta);
        meta.p2.static_lds_bytes = 4096u;
        nvmtl_native_p2_lds_reset(&meta.p2.lds);

        nvmtl_native_p3_batch_result res;
        CHECK_EQ_U32(nvmtl_native_submit_batch_p3(&tr, 1u, &req, &meta, NULL, &res), NVMTL_PM4_OK);

        nvmtl_native_p3_ib_audit audit;
        CHECK_EQ_U32(nvmtl_native_p3_audit_ib(mock.last_ib, mock.last_ib_dwords, &audit), NVMTL_PM4_OK);
        CHECK_EQ_U32(audit.dispatch_direct_count, 1u);
        CHECK(audit.has_tgid_xy == 1);
        CHECK(audit.tidig_comp_cnt >= 1u);
        CHECK(audit.wave32_all_dispatches == 1);
        CHECK_EQ_U32(audit.set_base_count, 0u);
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_QUANT_MATMUL, &audit),
                     NVMTL_NATIVE_P3_REJECT_NONE);
        p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_QUANT_MATMUL]++;

        /* Negative: Wave64 fails interlock check. */
        audit.wave32_all_dispatches = 0;
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_QUANT_MATMUL, &audit),
                     NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK);
    }

    /* Pattern 3: Batched Token / MoE Indirect (4 consecutive PKT3_DISPATCH_INDIRECT + atomics + 1 EOP). */
    {
        nvmtl_pm4_bda_dispatch d[4];
        nvmtl_native_p3_dispatch_meta meta[4];
        int barriers[4] = { 0, 0, 0, 0 }; /* intentionally omitted to prove auto atomic barrier insertion */
        int same_pipe[4] = { 0, 1, 1, 1 };
        memset(d, 0, sizeof d);
        memset(meta, 0, sizeof meta);
        for (uint32_t i = 0; i < 4u; i++) {
            d[i].d = make_base_dispatch(0x0000000100120000ull, 4u);
            d[i].d.indirect = 1;
            d[i].d.indirect_va = 0x0000000100200000ull;
            d[i].d.indirect_buffer_size = 256u;
            d[i].d.indirect_offset = i * 16u;
            d[i].d.grid[0] = d[i].d.grid[1] = d[i].d.grid[2] = 0u;
            nvmtl_native_p2_lds_reset(&meta[i].p2.lds);
            meta[i].p2.atomic_op = NVMTL_NATIVE_ATOMIC_BUF_U32_ADD;
            meta[i].p2.atomic_shared_buffer = 1;
        }

        nvmtl_native_batch_request req;
        memset(&req, 0, sizeof req);
        req.ib = ib_buf;
        req.ib_gpu_va = 0x0000000100080000ull;
        req.ib_capacity_dwords = 2048u;
        req.dispatches = d;
        req.barriers = barriers;
        req.same_pipeline = same_pipe;
        req.n_dispatches = 4u;
        req.ip = NVMTL_PM4_IP_COMPUTE;

        const uint32_t prev_submits = mock.submits;
        nvmtl_native_p3_batch_result res;
        CHECK_EQ_U32(nvmtl_native_submit_batch_p3(&tr, 1u, &req, meta, NULL, &res), NVMTL_PM4_OK);
        CHECK_EQ_U32(mock.submits, prev_submits + 1u); /* single EOP fence / single submit */

        nvmtl_native_p3_ib_audit audit;
        CHECK_EQ_U32(nvmtl_native_p3_audit_ib(mock.last_ib, mock.last_ib_dwords, &audit), NVMTL_PM4_OK);
        CHECK_EQ_U32(audit.dispatch_indirect_count, 4u);
        CHECK_EQ_U32(audit.dispatch_direct_count, 0u);
        CHECK_EQ_U32(audit.set_base_count, 0u);
        CHECK_EQ_U32(audit.cs_partial_flush_count, 3u);
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_MOE_INDIRECT, &audit),
                     NVMTL_NATIVE_P3_REJECT_NONE);
        p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_MOE_INDIRECT]++;
    }

    /* Pattern 4: 2D / 2D-Array Image Filter UAV (post-UAV-store trailing coherency flush + async ring). */
    {
        nvmtl_pm4_bda_dispatch d[2];
        memset(d, 0, sizeof d);
        d[0].d = make_base_dispatch(0x0000000100130000ull, 2u);
        d[1].d = make_base_dispatch(0x0000000100131000ull, 2u);
        int barriers[2] = { 0, 0 }; /* omit inter-dispatch barrier to verify automatic post-UAV-store barrier */
        int same_pipe[2] = { 0, 0 };

        nvmtl_native_p3_dispatch_meta meta[2];
        memset(meta, 0, sizeof meta);
        nvmtl_native_p2_lds_reset(&meta[0].p2.lds);
        meta[0].has_uav_store = 1;
        meta[0].n_uavs = 1u;
        meta[0].uavs[0] = make_valid_uav_2d(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u, 0x0000000100400000ull);

        nvmtl_native_p2_lds_reset(&meta[1].p2.lds);
        meta[1].has_uav_store = 1;
        meta[1].require_trailing_flush = 1;
        meta[1].n_uavs = 1u;
        meta[1].uavs[0] = make_valid_uav_2d_array(NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 64u, 64u, 4u, 0x0000000100500000ull);

        nvmtl_native_batch_request req;
        memset(&req, 0, sizeof req);
        req.ib = ib_buf;
        req.ib_gpu_va = 0x0000000100080000ull;
        req.ib_capacity_dwords = 2048u;
        req.dispatches = d;
        req.barriers = barriers;
        req.same_pipeline = same_pipe;
        req.n_dispatches = 2u;
        req.ip = NVMTL_PM4_IP_COMPUTE;

        nvmtl_native_p3_batch_result res;
        nvmtl_native_p3_reject rej = NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID;
        CHECK_EQ_U32(nvmtl_native_submit_batch_p3(&tr, 1u, &req, meta, &rej, &res), NVMTL_PM4_OK);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_NONE);
        CHECK_EQ_U32(res.p3_uav_dispatches, 2u);
        CHECK_EQ_U32(res.p3_uav_srds_built, 2u);
        CHECK_EQ_U32(res.p3_uav_coherency_flushes, 2u); /* 1 inter-dispatch + 1 trailing */

        nvmtl_native_p3_ib_audit audit;
        CHECK_EQ_U32(nvmtl_native_p3_audit_ib(mock.last_ib, mock.last_ib_dwords, &audit), NVMTL_PM4_OK);
        CHECK_EQ_U32(audit.cs_partial_flush_count, 2u);
        CHECK(audit.has_trailing_uav_flush == 1);
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_UAV_IMG_FILTER, &audit),
                     NVMTL_NATIVE_P3_REJECT_NONE);
        p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_UAV_IMG_FILTER]++;

        /* Fail-closed: sRGB UAV in batch submits nothing. */
        const uint32_t sub_before = mock.submits;
        meta[0].uavs[0].format = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;
        rej = NVMTL_NATIVE_P3_REJECT_NONE;
        CHECK(nvmtl_native_submit_batch_p3(&tr, 1u, &req, meta, &rej, &res) != NVMTL_PM4_OK);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB);
        CHECK_EQ_U32(mock.submits, sub_before);
        nvmtl_native_p3_stats_note_reject(&p3_stats, rej);
    }

    /* Async ring end-to-end check: mixed Set-0 2D-Array SRV + strict 2D-Array UAV + trailing flush. */
    {
        async_mock am;
        async_mock_init(&am);
        nvmtl_pm4_transport at;
        memset(&at, 0, sizeof at);
        at.ctx = &am;
        at.bo_alloc = hm_bo_alloc;
        at.bo_free = hm_bo_free;
        at.ctx_create = hm_ctx_create;
        at.submit_ib = hm_submit_ib;
        at.wait_seq = hm_wait_seq;
        nvmtl_native_async_maps maps;
        memset(&maps, 0, sizeof maps);
        maps.ctx = &am;
        maps.bo_alloc_window = hm_alloc_window;
        maps.bo_cpu_map = hm_map;

        nvmtl_native_async *rt = NULL;
        CHECK(nvmtl_native_async_open(&rt, at, maps, HM_LOW_BASE, HM_LOW_LAST,
                                      HM_HIGH_BASE, HM_HIGH_LAST, 2000000000ull) == 0);

        uint64_t isa_va = 0;
        CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                                 NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);

        const uint32_t pitch = nvmtl_gfx11_tex_linear_pitch(64u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM);
        const size_t img_bytes = (size_t)pitch * 32u * 2u; /* 2 layers */
        uint8_t *src_img = (uint8_t *)calloc(1, img_bytes);
        uint8_t *dst_img = (uint8_t *)calloc(1, img_bytes);
        CHECK(src_img != NULL && dst_img != NULL);

        nvmtl_native_async_buffer bufs[2];
        memset(bufs, 0, sizeof bufs);
        bufs[0].host = src_img; bufs[0].size = img_bytes; bufs[0].input = 1;
        bufs[1].host = dst_img; bufs[1].size = img_bytes; bufs[1].output = 1;

        nvmtl_native_async_dispatch ad;
        memset(&ad, 0, sizeof ad);
        ad.d = make_base_dispatch(isa_va, 1u);
        ad.set0_ptr_sgprs = 1u;
        ad.set0_mixed = 1;
        ad.n_set0_entries = 3u;

        ad.set0_entries[0].binding = 0u;
        ad.set0_entries[0].kind = NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY;
        ad.set0_entries[0].buffer_index = 0u;
        ad.set0_entries[0].tex_format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        ad.set0_entries[0].tex_width = 64u;
        ad.set0_entries[0].tex_height = 32u;
        ad.set0_entries[0].tex_array_len = 2u;
        ad.set0_entries[0].tex_row_pitch = pitch;

        ad.set0_entries[1].binding = 1u;
        ad.set0_entries[1].kind = NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY;
        ad.set0_entries[1].buffer_index = 1u;
        ad.set0_entries[1].tex_format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        ad.set0_entries[1].tex_width = 64u;
        ad.set0_entries[1].tex_height = 32u;
        ad.set0_entries[1].tex_array_len = 2u;
        ad.set0_entries[1].tex_row_pitch = pitch;
        ad.set0_entries[1].tex_sample_count = 1u;
        ad.set0_entries[1].tex_mip_levels = 1u;
        ad.set0_entries[1].uav_writable = 1;
        ad.set0_entries[1].p3_uav_strict = 1;

        ad.set0_entries[2].binding = 2u;
        ad.set0_entries[2].kind = NVMTL_SET0_DESC_SAMPLER;
        ad.set0_entries[2].sampler = make_simple_sampler();

        ad.p3_uav_store = 1;
        ad.p3_uav_trailing_flush = 1;

        nvmtl_native_async_submit_desc sdesc;
        memset(&sdesc, 0, sizeof sdesc);
        sdesc.buffers = bufs;
        sdesc.n_buffers = 2u;
        sdesc.dispatches = &ad;
        sdesc.n_dispatches = 1u;

        uint64_t seq = 0;
        CHECK_EQ_U32(nvmtl_native_async_submit(rt, &sdesc, &seq), NVMTL_PM4_OK);
        CHECK(seq != 0u);
        CHECK(nvmtl_native_async_drain_all(rt, 2000000000ull) == 0);

        nvmtl_native_p3_ib_audit audit;
        CHECK_EQ_U32(nvmtl_native_p3_audit_ib(am.last_ib, am.last_ib_dwords, &audit), NVMTL_PM4_OK);
        CHECK(audit.has_trailing_uav_flush == 1);
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_UAV_IMG_FILTER, &audit),
                     NVMTL_NATIVE_P3_REJECT_NONE);

        nvmtl_native_async_stats astats;
        nvmtl_native_async_stats_get(rt, &astats);
        CHECK_EQ_U64(astats.dispatches_p3_uav, 1u);
        CHECK_EQ_U64(astats.p3_uav_coherency_flushes, 1u);
        CHECK_EQ_U64(astats.dispatches_textures, 1u);

        /* Fail-closed async refusal: read-only UAV in strict P3 entry must submit nothing. */
        ad.set0_entries[1].uav_writable = 0;
        const uint64_t sub_before = am.submit_count;
        CHECK(nvmtl_native_async_submit(rt, &sdesc, &seq) != NVMTL_PM4_OK);
        CHECK_EQ_U64(am.submit_count, sub_before);

        free(src_img);
        free(dst_img);
        nvmtl_native_async_close(rt);
        async_mock_destroy(&am);
    }

    CHECK_EQ_U64(p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_RMSNORM_SOFTMAX], 1u);
    CHECK_EQ_U64(p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_QUANT_MATMUL], 1u);
    CHECK_EQ_U64(p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_MOE_INDIRECT], 1u);
    CHECK_EQ_U64(p3_stats.p3_pattern_verified[NVMTL_P3_PATTERN_UAV_IMG_FILTER], 1u);
    CHECK_EQ_U64(p3_stats.p3_rejects[NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB], 1u);
}

/* ---- Test 6: Default-OFF Env Gate, Kill Switch & WindowServer Exclusion ------------------------ */

static void test_p3_env_gate_and_safety(void)
{
    nvmtl_native_p3_reject why = NVMTL_NATIVE_P3_REJECT_NONE;

    /* Default unset -> OFF. */
    CHECK(nvmtl_native_p3_enabled_env("llama-cli", NULL, NULL, NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);

    /* Backend native without NVMTL_COMPUTE_P3=1 -> OFF. */
    CHECK(nvmtl_native_p3_enabled_env("llama-cli", "native", NULL, NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);
    CHECK(nvmtl_native_p3_enabled_env("llama-cli", "native", "0", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);

    /* Backend radv with NVMTL_COMPUTE_P3=1 -> OFF. */
    CHECK(nvmtl_native_p3_enabled_env("llama-cli", "radv", "1", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);

    /* Explicit opt-in on non-excluded process -> ON. */
    CHECK(nvmtl_native_p3_enabled_env("llama-cli", "native", "1", NULL, &why) == 1);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_NONE);

    /* Kill-switch overrides everything. */
    CHECK(nvmtl_native_p3_enabled_env("llama-cli", "native", "1", "1", &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_KILL_SWITCH);

    /* WindowServer & system processes are always excluded. */
    CHECK(nvmtl_native_p3_enabled_env("WindowServer", "native", "1", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);
    CHECK(nvmtl_native_p3_enabled_env("Dock", "native", "1", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);

    /* Reject name table returns non-NULL strings for all enum values. */
    for (int r = 0; r < (int)NVMTL_NATIVE_P3_REJECT_REASON_COUNT; r++) {
        CHECK(nvmtl_native_p3_reject_name((nvmtl_native_p3_reject)r) != NULL);
    }
}

/* ---- Test 7: P3 Live Gate + Wave32 Interlock + Process Opt-In Default-OFF ---------------------- */

extern int nvmtl_vk_native_p3_optin_process(void);

static void test_p3_wave32_interlock_and_optin_process(void)
{
    nvmtl_native_p3_reject why = NVMTL_NATIVE_P3_REJECT_NONE;

    /* Default unset -> OFF. */
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", NULL, NULL, NULL, NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);

    /* Native + P3=1 without Wave32 interlock -> refused fail-closed. */
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", "native", "1", NULL, NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK);
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", "native", "1", "64", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK);
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", "native", "1", "16", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK);

    /* Explicit opt-in with Wave32 interlock -> ON. */
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", "native", "1", "32", NULL, &why) == 1);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_NONE);

    /* P3=0 or radv even with Wave32 -> OFF. */
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", "native", "0", "32", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", "radv", "1", "32", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);

    /* Kill switch & excluded system processes always refuse even with Wave32. */
    CHECK(nvmtl_native_p3_live_enabled_env("llama-cli", "native", "1", "32", "1", &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_KILL_SWITCH);
    CHECK(nvmtl_native_p3_live_enabled_env("WindowServer", "native", "1", "32", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);
    CHECK(nvmtl_native_p3_live_enabled_env("CoreDisplay", "native", "1", "32", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P3_REJECT_DISABLED);

    /* Process-level cached opt-in under default clean offline environment stays OFF. */
    if (!getenv("NVMTL_COMPUTE_P3")) {
        CHECK(nvmtl_vk_native_p3_optin_process() == 0);
    }
}

/* ---- Test 8: Private Buffer & 2D-Array Texture P3 Eligibility + Fail-Closed -------------------- */

static void test_p3_private_buf_and_tex2darray_eligibility(void)
{
    /* nvmtl_native_buf_eligible_p3: P3=0 keeps Shared-only; P3=1 admits bounded Private. */
    CHECK(nvmtl_native_buf_eligible_p3(1, 0, 1, 0, 1, 4096u) == 1);
    CHECK(nvmtl_native_buf_eligible_p3(1, 0, 0, 1, 1, 4096u) == 0);
    CHECK(nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 1, 4096u) == 1);
    CHECK(nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 1, NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES) == 1);
    CHECK(nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 1, NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES + 1u) == 0);
    CHECK(nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 0, 4096u) == 0);
    CHECK(nvmtl_native_buf_eligible_p3(0, 1, 0, 1, 1, 4096u) == 0);
    CHECK(nvmtl_native_buf_eligible_p3(1, 1, 0, 1, 1, 0u) == 0);

    /* Private buffer record-time gate: valid vs fail-closed refusals. */
    uint8_t dummy_host[64] = {0};
    nvmtl_native_p3_reject rej = NVMTL_NATIVE_P3_REJECT_NONE;
    CHECK(nvmtl_native_p3_check_private_buf(1, 4096u, 0u, 0x0000000100100000ull, 7u, dummy_host, 1, &rej) == 1);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_NONE);

    CHECK(nvmtl_native_p3_check_private_buf(0, 4096u, 0u, 0x0000000100100000ull, 7u, dummy_host, 1, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_DISABLED);

    CHECK(nvmtl_native_p3_check_private_buf(1, NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES + 1u, 0u,
                                            0x0000000100100000ull, 7u, dummy_host, 1, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PRIVATE_BOUNDS);

    CHECK(nvmtl_native_p3_check_private_buf(1, 4096u, 4096u, 0x0000000100100000ull, 7u, dummy_host, 1, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PRIVATE_BOUNDS);

    CHECK(nvmtl_native_p3_check_private_buf(1, 4096u, 0u, 0ull, 7u, dummy_host, 1, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PRIVATE_NO_VA);

    CHECK(nvmtl_native_p3_check_private_buf(1, 4096u, 0u, 0x0000000100100002ull, 7u, dummy_host, 1, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PRIVATE_NO_VA);

    CHECK(nvmtl_native_p3_check_private_buf(1, 4096u, 0u, 0x0000000100100000ull, 0u, dummy_host, 1, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PRIVATE_NO_VA);

    CHECK(nvmtl_native_p3_check_private_buf(1, 4096u, 0u, 0x0000000100100000ull, 7u, NULL, 1, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PRIVATE_NO_VA);

    CHECK(nvmtl_native_p3_check_private_buf(1, 4096u, 0u, 0x0000000100100000ull, 7u, dummy_host, 0, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_PRIVATE_DESYNC);

    /* Texture recording gate: Private 2D & 2D-Array admitted only under P3=1; invalid bounds/MSAA/mip fail closed. */
    CHECK(nvmtl_native_p3_check_tex_record(0, 1, 0, 0u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 32u, 1u, 1u, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_TEX_STORAGE_MODE);

    CHECK(nvmtl_native_p3_check_tex_record(1, 1, 1, 2u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 32u, 1u, 1u, &rej) == 1);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_NONE);

    CHECK(nvmtl_native_p3_check_tex_record(1, 1, 1, 2u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 32u, 1u, 4u, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_MSAA);

    CHECK(nvmtl_native_p3_check_tex_record(1, 1, 1, 2u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 32u, 2u, 1u, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_MIP);

    CHECK(nvmtl_native_p3_check_tex_record(1, 1, 1, 0u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 32u, 1u, 1u, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS);

    CHECK(nvmtl_native_p3_check_tex_record(1, 1, 1, 8193u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 32u, 1u, 1u, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS);

    /* Oversized linear staging > 64 MiB fails closed. */
    CHECK(nvmtl_native_p3_check_tex_record(1, 1, 1, 16u, NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT, 1024u, 1024u, 1u, 1u, &rej) == 0);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS);
}

/* ---- Test 9: P3 UAV Flag Propagation, Async Routing, Trailing Flush & Live Telemetry ----------- */

static void test_p3_uav_populate_and_live_async_routing(void)
{
    const uint32_t pitch = nvmtl_gfx11_tex_linear_pitch(64u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM);
    nvmtl_native_p3_reject rej = NVMTL_NATIVE_P3_REJECT_NONE;

    /* 1. P3 OFF preserves P2 behavior byte-for-byte and refuses 2D-Array UAV. */
    {
        nvmtl_native_async_set0_entry e;
        nvmtl_native_async_dispatch ad;
        memset(&ad, 0, sizeof ad);
        CHECK(nvmtl_native_p3_populate_uav_entry(&e, &ad, 481u, 0u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,
                                                 64u, 32u, 0u, pitch, 0, 1, 0, &rej) == 1);
        CHECK_EQ_U32(e.kind, NVMTL_SET0_DESC_STORAGE_IMAGE);
        CHECK(e.uav_writable == 0);
        CHECK(e.p3_uav_strict == 0);
        CHECK(ad.p3_uav_store == 0);
        CHECK(ad.p3_uav_trailing_flush == 0);

        CHECK(nvmtl_native_p3_populate_uav_entry(&e, &ad, 481u, 0u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,
                                                 64u, 32u, 2u, pitch, 1, 1, 0, &rej) == 0);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_DISABLED);
    }

    /* 2. P3 ON populates p3_uav_store, p3_uav_trailing_flush, uav_writable, p3_uav_strict and refuses bad UAVs. */
    {
        nvmtl_native_async_set0_entry e;
        nvmtl_native_async_dispatch ad;
        memset(&ad, 0, sizeof ad);
        CHECK(nvmtl_native_p3_populate_uav_entry(&e, &ad, 481u, 1u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,
                                                 64u, 32u, 2u, pitch, 1, 1, 1, &rej) == 1);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_NONE);
        CHECK_EQ_U32(e.kind, NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY);
        CHECK_EQ_U32(e.tex_array_len, 2u);
        CHECK(e.uav_writable == 1);
        CHECK(e.p3_uav_strict == 1);
        CHECK(ad.p3_uav_store == 1);
        CHECK(ad.p3_uav_trailing_flush == 1);

        /* Fail-closed: read-only UAV rejected. */
        CHECK(nvmtl_native_p3_populate_uav_entry(&e, &ad, 481u, 1u, NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,
                                                 64u, 32u, 2u, pitch, 1, 0, 1, &rej) == 0);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY);

        /* Fail-closed: sRGB UAV rejected. */
        CHECK(nvmtl_native_p3_populate_uav_entry(&e, &ad, 481u, 1u, NVMTL_GFX11_TEX_FMT_RGBA8_SRGB,
                                                 64u, 32u, 2u, pitch, 1, 1, 1, &rej) == 0);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB);
    }

    /* 3. End-to-end nvmtl_native_p3_async_submit() with Private buffer + 2D-Array UAV + trailing flush + telemetry. */
    {
        nvmtl_native_p3_live_stats_reset();
        async_mock am;
        async_mock_init(&am);
        nvmtl_pm4_transport at;
        memset(&at, 0, sizeof at);
        at.ctx = &am;
        at.bo_alloc = hm_bo_alloc;
        at.bo_free = hm_bo_free;
        at.ctx_create = hm_ctx_create;
        at.submit_ib = hm_submit_ib;
        at.wait_seq = hm_wait_seq;
        nvmtl_native_async_maps maps;
        memset(&maps, 0, sizeof maps);
        maps.ctx = &am;
        maps.bo_alloc_window = hm_alloc_window;
        maps.bo_cpu_map = hm_map;

        nvmtl_native_async *rt = NULL;
        CHECK(nvmtl_native_async_open(&rt, at, maps, HM_LOW_BASE, HM_LOW_LAST,
                                      HM_HIGH_BASE, HM_HIGH_LAST, 2000000000ull) == 0);

        uint64_t isa_va = 0;
        CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                                 NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);

        /* Allocate a persistent VMID B BO simulating a P3-admitted Private buffer. */
        uint32_t priv_h = 0;
        uint64_t priv_va = 0, priv_got = 0;
        CHECK(hm_bo_alloc(&am, 4096u, 4096u, 0, &priv_h, &priv_va, &priv_got) == 1);
        void *priv_host = hm_map(&am, priv_h);
        CHECK(priv_host != NULL);

        const size_t img_bytes = (size_t)pitch * 32u * 2u;
        uint8_t *src_img = (uint8_t *)calloc(1, img_bytes);
        uint8_t *dst_img = (uint8_t *)calloc(1, img_bytes);
        CHECK(src_img != NULL && dst_img != NULL);

        nvmtl_native_async_buffer bufs[3];
        memset(bufs, 0, sizeof bufs);
        bufs[0].host = priv_host; bufs[0].size = 4096u;
        bufs[0].is_native_backed = 1; bufs[0].native_va = priv_va; bufs[0].native_handle = priv_h;
        bufs[1].host = src_img; bufs[1].size = img_bytes; bufs[1].input = 1;
        bufs[2].host = dst_img; bufs[2].size = img_bytes; bufs[2].input = 1; bufs[2].output = 1;

        nvmtl_native_async_dispatch ad;
        memset(&ad, 0, sizeof ad);
        ad.d = make_base_dispatch(isa_va, 1u);
        ad.set0_ptr_sgprs = 1u;
        ad.set0_mixed = 1;
        ad.n_set0_entries = 4u;

        ad.set0_entries[0].binding = 0u;
        ad.set0_entries[0].kind = NVMTL_SET0_DESC_STORAGE_BUFFER;
        ad.set0_entries[0].buffer_index = 0u;
        ad.set0_entries[0].stride_bytes = 4u;

        ad.set0_entries[1].binding = 32u;
        ad.set0_entries[1].kind = NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY;
        ad.set0_entries[1].buffer_index = 1u;
        ad.set0_entries[1].tex_format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        ad.set0_entries[1].tex_width = 64u;
        ad.set0_entries[1].tex_height = 32u;
        ad.set0_entries[1].tex_array_len = 2u;
        ad.set0_entries[1].tex_row_pitch = pitch;

        CHECK(nvmtl_native_p3_populate_uav_entry(&ad.set0_entries[2], &ad, 481u, 2u,
                                                 NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,
                                                 64u, 32u, 2u, pitch, 1, 1, 1, &rej) == 1);

        ad.set0_entries[3].binding = 160u;
        ad.set0_entries[3].kind = NVMTL_SET0_DESC_SAMPLER;
        ad.set0_entries[3].buffer_index = NVMTL_NATIVE_ASYNC_UNBOUND;
        ad.set0_entries[3].sampler = make_simple_sampler();

        nvmtl_native_async_submit_desc sdesc;
        memset(&sdesc, 0, sizeof sdesc);
        sdesc.buffers = bufs;
        sdesc.n_buffers = 3u;
        sdesc.dispatches = &ad;
        sdesc.n_dispatches = 1u;

        nvmtl_native_p3_submit_summary sum;
        uint64_t seq = 0;
        CHECK_EQ_U32(nvmtl_native_p3_async_submit(rt, &sdesc, 1u, &rej, &sum, &seq), NVMTL_PM4_OK);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_NONE);
        CHECK(seq != 0u);
        CHECK_EQ_U32(sum.p3_dispatches, 1u);
        CHECK_EQ_U32(sum.uav_2d_array_dispatches, 1u);
        CHECK_EQ_U32(sum.trailing_flushes, 1u);
        CHECK(nvmtl_native_async_drain_all(rt, 2000000000ull) == 0);

        nvmtl_native_p3_ib_audit audit;
        CHECK_EQ_U32(nvmtl_native_p3_audit_ib(am.last_ib, am.last_ib_dwords, &audit), NVMTL_PM4_OK);
        CHECK(audit.has_trailing_uav_flush == 1);
        CHECK_EQ_U32(nvmtl_native_p3_verify_pattern(NVMTL_P3_PATTERN_UAV_IMG_FILTER, &audit),
                     NVMTL_NATIVE_P3_REJECT_NONE);

        nvmtl_native_p3_stats live_st;
        nvmtl_native_p3_live_stats_get(&live_st);
        CHECK_EQ_U64(live_st.dispatches_p3_live, 1u);
        CHECK_EQ_U64(live_st.dispatches_p3_uav_2d_array, 1u);
        CHECK_EQ_U64(live_st.p3_private_buf_hits, 1u);
        CHECK_EQ_U64(live_st.p3_trailing_flushes, 1u);
        CHECK_EQ_U64(live_st.p3_uav_coherency_flushes, 1u);

        /* Fold into NVMTLNativeComputeStats and verify additive P3 fields. */
        NVMTLNativeComputeStats cstats;
        nvmtl_compute_backend_stats_reset(&cstats);
        nvmtl_native_compute_stats_note_p3(&cstats, sum.p3_dispatches, 1u,
                                           sum.uav_2d_array_dispatches, sum.trailing_flushes);
        CHECK_EQ_U64(cstats.dispatches_native_p3, 1u);
        CHECK_EQ_U64(cstats.p3_private_buf_hits, 1u);
        CHECK_EQ_U64(cstats.p3_uav_2d_array_hits, 1u);
        CHECK_EQ_U64(cstats.p3_trailing_flushes, 1u);

        /* Fail-closed Wave64 NN refusal via nvmtl_native_p3_async_submit submits nothing. */
        const uint64_t sub_before = am.submit_count;
        ad.d.wave_size = 64u;
        ad.d.nn_shader = 1;
        CHECK_EQ_U32(nvmtl_native_p3_async_submit(rt, &sdesc, 1u, &rej, &sum, &seq), NVMTL_PM4_ERR_WAVE64_NN);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK);
        CHECK_EQ_U64(am.submit_count, sub_before);

        /* Fail-closed sRGB UAV refusal via nvmtl_native_p3_async_submit submits nothing. */
        ad.d.wave_size = 32u;
        ad.d.nn_shader = 0;
        ad.set0_entries[2].tex_format = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;
        CHECK_EQ_U32(nvmtl_native_p3_async_submit(rt, &sdesc, 1u, &rej, &sum, &seq), NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(rej, NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB);
        CHECK_EQ_U64(am.submit_count, sub_before);

        nvmtl_native_p3_live_stats_get(&live_st);
        CHECK_EQ_U64(live_st.p3_rejects[NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK], 1u);
        CHECK_EQ_U64(live_st.p3_rejects[NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB], 1u);

        free(src_img);
        free(dst_img);
        (void)hm_bo_free(&am, priv_h);
        nvmtl_native_async_close(rt);
        async_mock_destroy(&am);
    }
}

int main(void)
{
    test_uav_writable_srd_formats();
    test_uav_fail_closed_refusals();
    test_uav_coherency_and_mixed_set0();
    test_air_nir_p3_abi_bridge();
    test_llm_patterns_sync_and_async();
    test_p3_env_gate_and_safety();
    test_p3_wave32_interlock_and_optin_process();
    test_p3_private_buf_and_tex2darray_eligibility();
    test_p3_uav_populate_and_live_async_routing();

    if (g_failures) {
        fprintf(stderr, "test_native_compute_p3: FAILED (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("test_native_compute_p3: OK (%d checks)\n", g_checks);
    return 0;
}
