/*
 * test_native_compute_p2.c - Offline unit tests for Native Compute P2 (Item 172 / P5-4):
 *   1. GFX11 COMPUTE_PGM_RSRC2.LDS_SIZE 512-byte block encoding (0B -> 0, 1B -> 1, 512B -> 1,
 *      513B -> 2, 32 KiB -> 64, 64 KiB -> 128, 64 KiB + 1 -> fail-closed)
 *   2. Multi-index dynamic threadgroup LDS packing (`setThreadgroupMemoryLength:atIndex:`):
 *      alignment padding, static + dynamic LDS sum, slot reset to 0, out-of-range index >= 32,
 *      non-power-of-two alignment, and > 64 KiB overflow fail-closed rejection
 *   3. `same_pipeline` RSRC2 re-emission when consecutive dispatches differ in dynamic LDS size
 *   4. Atomics gate (supported u32 buffer & threadgroup ops, unsupported fail-closed) +
 *      mandatory GFX11 `EVENT_WRITE(CS_PARTIAL_FLUSH)` (`0xC0004600, 0x0407`) +
 *      `ACQUIRE_MEM` (`0xC0065800`, GCR_CNTL `0x0000C381`) barrier emission between consecutive
 *      dispatches touching shared atomic buffers
 *   5. Batched `PKT3_DISPATCH_INDIRECT` in both `nvmtl_native_submit_batch_p2()` and the async
 *      ring (`nvmtl_native_async_submit()`): 4+ consecutive indirect dispatches + mixed direct &
 *      indirect dispatches in one CB/IB, verifying GFX11 3-payload 64-bit VA `0xC0021602`,
 *      ZERO `PKT3_SET_BASE`, single-EOP-fence/single-submit completion, and unaligned/OOB
 *      indirect buffer fail-closed rejection
 *   6. Default OFF (`unset` / `radv`), `NVMTL_COMPUTE_P2=1` opt-in, `WindowServer` exclusion,
 *      `NVMTL_NO_NATIVE_COMPUTE=1` kill-switch, and P2 telemetry counters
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
#include "nvmtl_native_compute.h"
#include "nvmtl_native_async.h"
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

/* ---- IB packet scanner helpers --------------------------------------------------------------- */

typedef struct {
    uint32_t dispatch_direct_count;
    uint32_t dispatch_indirect_count;
    uint32_t set_base_count;
    uint32_t cs_partial_flush_count;
    uint32_t acquire_mem_gcr_c381_count;
    uint32_t rsrc2_writes;
    uint32_t rsrc2_values[16];
    uint64_t indirect_vas[16];
} ib_scan_result;

static int scan_gfx11_ib(const uint32_t *ib, size_t n_dwords, ib_scan_result *out)
{
    memset(out, 0, sizeof *out);
    size_t i = 0;
    while (i < n_dwords) {
        const uint32_t hdr = ib[i];
        /* Proven GFX11 MEC tail terminator: 0xFFFF1000 NOP pair (type-3 NOP with count 0x3FFF -> 1 dword). */
        if (hdr == 0xFFFF1000u) {
            i++;
            continue;
        }
        const uint32_t type = hdr >> 30;
        if (type != 3u) return -1;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (i + 1u + count > n_dwords) return -1;

        if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) {
            out->dispatch_direct_count++;
        } else if (op == NVMTL_PKT3_OP_DISPATCH_INDIRECT) {
            if (count != 3u) return -1;
            const uint64_t va = (uint64_t)ib[i + 1u] | ((uint64_t)ib[i + 2u] << 32);
            if (out->dispatch_indirect_count < 16u) {
                out->indirect_vas[out->dispatch_indirect_count] = va;
            }
            out->dispatch_indirect_count++;
        } else if (op == NVMTL_PKT3_OP_SET_BASE) {
            out->set_base_count++;
        } else if (op == NVMTL_PKT3_OP_EVENT_WRITE) {
            if (count >= 1u && ib[i + 1u] == NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH) {
                out->cs_partial_flush_count++;
            }
        } else if (op == NVMTL_PKT3_OP_ACQUIRE_MEM) {
            if (count == 7u && ib[i + 7u] == NVMTL_ACQUIRE_GCR_CNTL) {
                out->acquire_mem_gcr_c381_count++;
            }
        } else if (op == NVMTL_PKT3_OP_SET_SH_REG && count >= 2u) {
            const uint32_t reg_off = ib[i + 1u] & 0xFFFFu;
            const uint32_t n_regs = count - 1u;
            for (uint32_t r = 0; r < n_regs; r++) {
                if (reg_off + r == NVMTL_SH_COMPUTE_PGM_RSRC2) {
                    if (out->rsrc2_writes < 16u) {
                        out->rsrc2_values[out->rsrc2_writes] = ib[i + 2u + r];
                    }
                    out->rsrc2_writes++;
                }
            }
        }

        i += 1u + count;
    }
    return 0;
}

/* ---- Simple synchronous mock transport (captures submitted IB verbatim) ---------------------- */

typedef struct {
    uint32_t submits;
    uint32_t waits;
    uint64_t next_seq;
    const uint32_t *ib_cpu_ptr;
    uint32_t last_ib[4096];
    size_t   last_ib_dwords;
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

/* ---- Host-backed mock transport for async ring tests ----------------------------------------- */

#define HM_MAX_BOS 256u
#define HM_LOW_BASE  0x0000000100000000ull
#define HM_LOW_LAST  (HM_LOW_BASE + 0x40000000ull)
#define HM_HIGH_BASE 0xFFFF800000000000ull
#define HM_HIGH_LAST (HM_HIGH_BASE + 0x40000000ull)

typedef struct {
    pthread_mutex_t lock;
    uint32_t next_handle;
    uint64_t next_seqno;
    uint64_t submit_count;
    uint64_t low_next, high_next;
    uint32_t last_ib[4096];
    size_t   last_ib_dwords;
    struct { uint32_t handle; uint64_t gpu_va, size; void *mem; int live; } bo[HM_MAX_BOS];
    uint32_t n_bo;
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
            const uint8_t *src = (const uint8_t *)m->bo[i].mem + (size_t)(ib_va - m->bo[i].gpu_va);
            memcpy(m->last_ib, src, (size_t)n_dwords * sizeof(uint32_t));
            m->last_ib_dwords = n_dwords;
            break;
        }
    }
    m->submit_count++;
    *out_seqno = ++m->next_seqno;
    pthread_mutex_unlock(&m->lock);
    return 1;
}

static int hm_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    (void)ctx; (void)seqno; (void)timeout_ns;
    if (retired) *retired = 1;
    return 1;
}

/* ---- Test 1: GFX11 COMPUTE_PGM_RSRC2.LDS_SIZE 512-byte block encoding ------------------------ */

static void test_lds_blocks_and_rsrc2(void)
{
    uint32_t blocks = 0xDEADBEEFu;

    CHECK(nvmtl_native_p2_lds_blocks_gfx11(0u, &blocks) == 0);
    CHECK_EQ_U32(blocks, 0u);

    CHECK(nvmtl_native_p2_lds_blocks_gfx11(1u, &blocks) == 0);
    CHECK_EQ_U32(blocks, 1u);

    CHECK(nvmtl_native_p2_lds_blocks_gfx11(512u, &blocks) == 0);
    CHECK_EQ_U32(blocks, 1u);

    CHECK(nvmtl_native_p2_lds_blocks_gfx11(513u, &blocks) == 0);
    CHECK_EQ_U32(blocks, 2u);

    CHECK(nvmtl_native_p2_lds_blocks_gfx11(1024u, &blocks) == 0);
    CHECK_EQ_U32(blocks, 2u);

    CHECK(nvmtl_native_p2_lds_blocks_gfx11(32768u, &blocks) == 0);
    CHECK_EQ_U32(blocks, 64u);

    CHECK(nvmtl_native_p2_lds_blocks_gfx11(65536u, &blocks) == 0);
    CHECK_EQ_U32(blocks, 128u);

    /* Fail-closed overflow (> 64 KiB) */
    CHECK(nvmtl_native_p2_lds_blocks_gfx11(65537u, &blocks) != 0);
    CHECK(nvmtl_native_p2_lds_blocks_gfx11(131072u, &blocks) != 0);
    CHECK(nvmtl_native_p2_lds_blocks_gfx11(0u, NULL) != 0);

    /* Patching COMPUTE_PGM_RSRC2 preserves TGID/TIDIG/USER_SGPR/EXCP_EN bits outside [23:15] */
    const uint32_t base_rsrc2 =
        ((4u << NVMTL_RSRC2_USER_SGPR_SHIFT) & NVMTL_RSRC2_USER_SGPR_MASK) |
        NVMTL_RSRC2_TGID_X_EN |
        ((2u << NVMTL_RSRC2_TIDIG_COMP_CNT_SHIFT) & NVMTL_RSRC2_TIDIG_COMP_CNT_MASK) |
        (1u << 24);
    uint32_t patched = 0u;
    CHECK(nvmtl_native_p2_rsrc2_set_lds(base_rsrc2, 513u, &patched) == 0);
    CHECK_EQ_U32((patched >> 15u) & 0x1FFu, 2u);
    CHECK_EQ_U32(patched & ~0x00FF8000u, base_rsrc2 & ~0x00FF8000u);

    CHECK(nvmtl_native_p2_rsrc2_set_lds(base_rsrc2, 65536u, &patched) == 0);
    CHECK_EQ_U32((patched >> 15u) & 0x1FFu, 128u);
    CHECK_EQ_U32(patched & ~0x00FF8000u, base_rsrc2 & ~0x00FF8000u);

    CHECK(nvmtl_native_p2_rsrc2_set_lds(base_rsrc2, 65537u, &patched) != 0);
}

/* ---- Test 2: Dynamic multi-index threadgroup LDS packing & fail-closed boundaries ------------ */

static void test_dynamic_lds_packing(void)
{
    nvmtl_native_p2_lds_state st;
    nvmtl_native_p2_lds_reset(&st);

    /* Index 0: 1024B @ 16B align; Index 2: 2048B @ 64B align; static = 500B */
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&st, 0u, 1024u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&st, 2u, 2048u, 64u), NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_lds_pack(&st, 500u), NVMTL_NATIVE_P2_REJECT_NONE);

    /* 500 rounded to 16 -> 512; +1024 -> 1536 (already 64B aligned); +2048 -> 3584 */
    CHECK_EQ_U32(st.offset[0], 512u);
    CHECK_EQ_U32(st.offset[2], 1536u);
    CHECK_EQ_U32(st.static_lds_bytes, 500u);
    CHECK_EQ_U32(st.total_lds_bytes, 3584u);
    CHECK_EQ_U32(st.lds_blocks_gfx11, 7u); /* 3584 / 512 = 7 */

    /* Re-setting index 2 to 0 clears that binding */
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&st, 2u, 0u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_lds_pack(&st, 500u), NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(st.total_lds_bytes, 1536u);
    CHECK_EQ_U32(st.lds_blocks_gfx11, 3u);

    /* Exact 64 KiB boundary succeeds */
    nvmtl_native_p2_lds_reset(&st);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&st, 0u, 32768u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_lds_pack(&st, 32768u), NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(st.total_lds_bytes, 65536u);
    CHECK_EQ_U32(st.lds_blocks_gfx11, 128u);

    /* Static + dynamic overflow (> 64 KiB) fails closed */
    CHECK_EQ_U32(nvmtl_native_p2_lds_pack(&st, 32769u), NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW);

    /* Single huge/negative-wrapped uint64_t length fails closed */
    nvmtl_native_p2_lds_reset(&st);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&st, 0u, (uint64_t)(int64_t)-16, 16u),
                 NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW);
    CHECK(st.invalid == 1);
    CHECK_EQ_U32(nvmtl_native_p2_lds_pack(&st, 0u), NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW);

    /* Out-of-range index (>= 32) fails closed */
    nvmtl_native_p2_lds_reset(&st);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&st, 32u, 256u, 16u), NVMTL_NATIVE_P2_REJECT_LDS_INDEX);

    /* Non-power-of-two alignment fails closed */
    nvmtl_native_p2_lds_reset(&st);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&st, 0u, 256u, 24u), NVMTL_NATIVE_P2_REJECT_LDS_ALIGN);
}

/* ---- Test 3: Environment gate, kill switch, and telemetry counters --------------------------- */

static void test_env_gate_and_telemetry(void)
{
    nvmtl_native_p2_reject why = NVMTL_NATIVE_P2_REJECT_NONE;

    /* Default unset / radv -> OFF */
    CHECK(nvmtl_native_p2_enabled_env("probe", NULL, NULL, NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_DISABLED);
    CHECK(nvmtl_native_p2_enabled_env("probe", "radv", "1", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_DISABLED);

    /* native without NVMTL_COMPUTE_P2=1 -> OFF */
    CHECK(nvmtl_native_p2_enabled_env("probe", "native", NULL, NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_DISABLED);
    CHECK(nvmtl_native_p2_enabled_env("probe", "native", "0", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_DISABLED);

    /* Excluded process (WindowServer) stays OFF even with all flags */
    CHECK(nvmtl_native_p2_enabled_env("WindowServer", "native", "1", NULL, &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_DISABLED);

    /* Kill switch overrides everything */
    CHECK(nvmtl_native_p2_enabled_env("probe", "native", "1", "1", &why) == 0);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_KILL_SWITCH);

    /* Exact opt-in -> ON */
    CHECK(nvmtl_native_p2_enabled_env("probe", "native", "1", NULL, &why) == 1);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK(nvmtl_native_p2_enabled_env("probe", "native", "1", "0", &why) == 1);
    CHECK_EQ_U32(why, NVMTL_NATIVE_P2_REJECT_NONE);

    /* Atomics gate check */
    CHECK_EQ_U32(nvmtl_native_p2_check_atomic(NVMTL_NATIVE_ATOMIC_NONE, 0, 0),
                 NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_check_atomic(NVMTL_NATIVE_ATOMIC_BUF_U32_ADD, 0, 0),
                 NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_check_atomic(NVMTL_NATIVE_ATOMIC_BUF_U32_ADD, 1, 0),
                 NVMTL_NATIVE_P2_REJECT_ATOMIC_UNCOHERENT);
    CHECK_EQ_U32(nvmtl_native_p2_check_atomic(NVMTL_NATIVE_ATOMIC_BUF_U32_ADD, 1, 1),
                 NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_check_atomic(NVMTL_NATIVE_ATOMIC_TG_U32, 1, 0),
                 NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(nvmtl_native_p2_check_atomic(NVMTL_NATIVE_ATOMIC_UNSUPPORTED, 0, 1),
                 NVMTL_NATIVE_P2_REJECT_ATOMIC_OP);

    /* Telemetry counters */
    nvmtl_native_stats st;
    nvmtl_native_stats_reset(&st);
    nvmtl_native_stats_note_p2_lds(&st, 2u);
    nvmtl_native_stats_note_p2_atomics(&st, 3u);
    nvmtl_native_stats_note_p2_indirect_batched(&st, 4u);
    nvmtl_native_stats_note_p2_reject(&st, NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW);
    nvmtl_native_stats_note_p2_reject(&st, NVMTL_NATIVE_P2_REJECT_ATOMIC_OP);
    CHECK_EQ_U64(st.dispatches_p2_lds, 2u);
    CHECK_EQ_U64(st.dispatches_p2_atomics, 3u);
    CHECK_EQ_U64(st.dispatches_p2_indirect_batched, 4u);
    CHECK_EQ_U64(st.p2_rejects[NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW], 1u);
    CHECK_EQ_U64(st.p2_rejects[NVMTL_NATIVE_P2_REJECT_ATOMIC_OP], 1u);
    CHECK(strcmp(nvmtl_native_p2_reject_name(NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW),
                 "LDS size exceeds 64 KiB") == 0);
}

/* ---- Test 4: Sync batch P2: dynamic LDS RSRC2 patching, atomic barrier, batched indirect ----- */

static nvmtl_pm4_bda_dispatch make_bda_disp(uint32_t gx, uint32_t tg_x, int indirect,
                                            uint64_t ind_va, uint64_t ind_size, uint32_t ind_off)
{
    nvmtl_pm4_bda_dispatch d;
    memset(&d, 0, sizeof d);
    d.d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    d.d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    d.d.isa_gpu_va = 0x0000000100100000ull;
    d.d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    d.d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    d.d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    d.d.wave_size = 32u;
    d.d.grid[0] = gx; d.d.grid[1] = 1u; d.d.grid[2] = 1u;
    d.d.tg_size[0] = tg_x; d.d.tg_size[1] = 1u; d.d.tg_size[2] = 1u;
    d.d.n_user_data = 2u;
    d.d.user_data[0] = 0x00200000u;
    d.d.user_data[1] = 0x00000001u;
    d.d.indirect = indirect;
    d.d.indirect_va = ind_va;
    d.d.indirect_buffer_size = ind_size;
    d.d.indirect_offset = ind_off;
    return d;
}

static void test_sync_batch_p2_lds_atomics_and_indirect(void)
{
    uint32_t ib[2048];
    sync_mock mock;
    memset(&mock, 0, sizeof mock);
    mock.ib_cpu_ptr = ib;
    nvmtl_pm4_transport t;
    memset(&t, 0, sizeof t);
    t.ctx = &mock;
    t.submit_ib = sync_mock_submit_ib;
    t.wait_seq = sync_mock_wait_seq;

    /* Batch of 6 dispatches in ONE IB:
     *   0: direct with dynamic LDS = 1024B (2 blocks) + shared atomic ADD
     *   1: direct same pipeline/ISA but dynamic LDS = 4096B (8 blocks) + shared atomic ADD
     *      (no caller barrier -> P2 MUST auto-emit CS_PARTIAL_FLUSH + ACQUIRE_MEM 0xC381
     *      AND re-emit COMPUTE_PGM_RSRC2 because LDS_SIZE changed!)
     *   2..5: 4 consecutive PKT3_DISPATCH_INDIRECT dispatches at offsets 0, 12, 24, 36
     *      with barrier between indirect dispatches */
    nvmtl_pm4_bda_dispatch disps[6];
    nvmtl_native_p2_dispatch_meta meta[6];
    int barriers[6] = { 0, 0, 1, 1, 1, 1 };
    int same_pl[6]  = { 0, 1, 0, 1, 1, 1 };
    memset(meta, 0, sizeof meta);

    disps[0] = make_bda_disp(16u, 256u, 0, 0ull, 0ull, 0u);
    nvmtl_native_p2_lds_reset(&meta[0].lds);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&meta[0].lds, 0u, 1024u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
    meta[0].has_dynamic_lds = 1;
    meta[0].static_lds_bytes = 0u;
    meta[0].atomic_op = NVMTL_NATIVE_ATOMIC_BUF_U32_ADD;
    meta[0].atomic_shared_buffer = 1;

    disps[1] = make_bda_disp(16u, 256u, 0, 0ull, 0ull, 0u);
    nvmtl_native_p2_lds_reset(&meta[1].lds);
    CHECK_EQ_U32(nvmtl_native_p2_lds_set(&meta[1].lds, 0u, 4096u, 16u), NVMTL_NATIVE_P2_REJECT_NONE);
    meta[1].has_dynamic_lds = 1;
    meta[1].static_lds_bytes = 512u; /* total = 4608B = 9 blocks */
    meta[1].atomic_op = NVMTL_NATIVE_ATOMIC_BUF_U32_ADD;
    meta[1].atomic_shared_buffer = 1;

    const uint64_t ind_base = 0x0000000100400000ull;
    for (uint32_t k = 0; k < 4u; k++) {
        disps[2u + k] = make_bda_disp(0u, 64u, 1, ind_base, 64u, k * 12u);
    }

    nvmtl_native_batch_request req;
    memset(&req, 0, sizeof req);
    req.dispatches = disps;
    req.n_dispatches = 6u;
    req.barriers = barriers;
    req.same_pipeline = same_pl;
    req.ib = ib;
    req.ib_capacity_dwords = 2048u;
    req.ib_gpu_va = 0x0000000100300000ull;
    req.ip = NVMTL_PM4_IP_COMPUTE;
    req.timeout_ns = 1000000000ull;

    nvmtl_native_p2_reject rej = NVMTL_NATIVE_P2_REJECT_DISABLED;
    nvmtl_native_batch_result res;
    CHECK_EQ_U32(nvmtl_native_submit_batch_p2(&t, 1u, &req, meta, &rej, &res), NVMTL_PM4_OK);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P2_REJECT_NONE);
    CHECK_EQ_U32(res.retired, 1u);
    CHECK_EQ_U32(res.indirect_dispatches, 4u);
    CHECK_EQ_U32(res.p2_lds_dispatches, 2u);
    CHECK_EQ_U32(res.p2_atomic_dispatches, 2u);
    CHECK_EQ_U32(res.p2_barriers_emitted, 5u); /* auto-atomic barrier on #1 + 4 barriers on #2..5 */
    /* Single IB submit + single fence wait for all 6 dispatches */
    CHECK_EQ_U32(mock.submits, 1u);
    CHECK_EQ_U32(mock.waits, 1u);

    ib_scan_result scan;
    CHECK(scan_gfx11_ib(mock.last_ib, mock.last_ib_dwords, &scan) == 0);
    CHECK_EQ_U32(scan.dispatch_direct_count, 2u);
    CHECK_EQ_U32(scan.dispatch_indirect_count, 4u);
    CHECK_EQ_U32(scan.set_base_count, 0u);
    CHECK_EQ_U32(scan.cs_partial_flush_count, 5u);
    /* Preamble emits 1 initial ACQUIRE_MEM + 5 inter-dispatch ACQUIRE_MEM = 6 total. */
    CHECK_EQ_U32(scan.acquire_mem_gcr_c381_count, 6u);

    /* Verify RSRC2 was emitted for disp 0 (2 blocks) AND re-emitted for disp 1 (9 blocks) */
    CHECK(scan.rsrc2_writes >= 2u);
    CHECK_EQ_U32((scan.rsrc2_values[0] >> 15u) & 0x1FFu, 2u);
    CHECK_EQ_U32((scan.rsrc2_values[1] >> 15u) & 0x1FFu, 9u);

    /* Verify each indirect packet encodes exact 64-bit VA (base + offset) */
    for (uint32_t k = 0; k < 4u; k++) {
        CHECK_EQ_U64(scan.indirect_vas[k], ind_base + (uint64_t)(k * 12u));
    }

    /* Fail-closed checks: nothing submitted on LDS overflow, unsupported atomic, or bad indirect */
    const uint32_t submits_before = mock.submits;

    /* (a) Oversized dynamic LDS > 64 KiB */
    nvmtl_native_p2_dispatch_meta bad_lds = meta[0];
    nvmtl_native_p2_lds_reset(&bad_lds.lds);
    (void)nvmtl_native_p2_lds_set(&bad_lds.lds, 0u, 65536u, 16u);
    bad_lds.static_lds_bytes = 512u; /* 64 KiB + 512B -> overflow */
    req.n_dispatches = 1u;
    CHECK_EQ_U32(nvmtl_native_submit_batch_p2(&t, 1u, &req, &bad_lds, &rej, &res), NVMTL_PM4_ERR_LDS);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW);
    CHECK_EQ_U32(mock.submits, submits_before);

    /* (b) Unsupported atomic op */
    nvmtl_native_p2_dispatch_meta bad_atom;
    memset(&bad_atom, 0, sizeof bad_atom);
    bad_atom.atomic_op = NVMTL_NATIVE_ATOMIC_UNSUPPORTED;
    CHECK_EQ_U32(nvmtl_native_submit_batch_p2(&t, 1u, &req, &bad_atom, &rej, &res), NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P2_REJECT_ATOMIC_OP);
    CHECK_EQ_U32(mock.submits, submits_before);

    /* (c) Misaligned indirect offset (offset % 4 != 0) */
    nvmtl_pm4_bda_dispatch bad_ind = make_bda_disp(0u, 64u, 1, ind_base, 64u, 2u);
    req.dispatches = &bad_ind;
    req.n_dispatches = 1u;
    CHECK_EQ_U32(nvmtl_native_submit_batch_p2(&t, 1u, &req, NULL, &rej, &res), NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P2_REJECT_INDIRECT_ALIGN);
    CHECK_EQ_U32(mock.submits, submits_before);

    /* (d) Indirect offset + 12 > buffer size */
    bad_ind = make_bda_disp(0u, 64u, 1, ind_base, 16u, 8u);
    CHECK_EQ_U32(nvmtl_native_submit_batch_p2(&t, 1u, &req, NULL, &rej, &res), NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32(rej, NVMTL_NATIVE_P2_REJECT_INDIRECT_BOUNDS);
    CHECK_EQ_U32(mock.submits, submits_before);
}

/* ---- Test 5: Async ring P2 batched indirect + LDS + atomic coherency ------------------------- */

static void test_async_ring_p2_batch(void)
{
    async_mock mock;
    async_mock_init(&mock);

    nvmtl_pm4_transport t;
    memset(&t, 0, sizeof t);
    t.ctx = &mock;
    t.bo_alloc = hm_bo_alloc;
    t.bo_free = hm_bo_free;
    t.ctx_create = hm_ctx_create;
    t.submit_ib = hm_submit_ib;
    t.wait_seq = hm_wait_seq;

    nvmtl_native_async_maps maps = { hm_alloc_window, hm_map, &mock };
    nvmtl_native_async *rt = NULL;
    CHECK(nvmtl_native_async_open(&rt, t, maps, HM_LOW_BASE, HM_LOW_LAST,
                                  HM_HIGH_BASE, HM_HIGH_LAST, 2000000000ull) == 0);
    CHECK(rt != NULL);

    /* Allocate persistent VMID B BOs: 3 data buffers + 1 indirect args buffer (4 * 12B = 48B) */
    uint32_t h_a = 0, h_b = 0, h_c = 0, h_ind = 0;
    uint64_t va_a = 0, va_b = 0, va_c = 0, va_ind = 0, sz = 0;
    CHECK(hm_bo_alloc(&mock, 4096u, 4096u, 0u, &h_a, &va_a, &sz) == 1);
    CHECK(hm_bo_alloc(&mock, 4096u, 4096u, 0u, &h_b, &va_b, &sz) == 1);
    CHECK(hm_bo_alloc(&mock, 4096u, 4096u, 0u, &h_c, &va_c, &sz) == 1);
    CHECK(hm_bo_alloc(&mock, 4096u, 4096u, 0u, &h_ind, &va_ind, &sz) == 1);

    nvmtl_native_async_buffer bufs[4];
    memset(bufs, 0, sizeof bufs);
    bufs[0].host = hm_map(&mock, h_a); bufs[0].size = 4096u; bufs[0].is_native_backed = 1; bufs[0].native_va = va_a; bufs[0].native_handle = h_a;
    bufs[1].host = hm_map(&mock, h_b); bufs[1].size = 4096u; bufs[1].is_native_backed = 1; bufs[1].native_va = va_b; bufs[1].native_handle = h_b;
    bufs[2].host = hm_map(&mock, h_c); bufs[2].size = 4096u; bufs[2].is_native_backed = 1; bufs[2].native_va = va_c; bufs[2].native_handle = h_c;
    bufs[3].host = hm_map(&mock, h_ind); bufs[3].size = 4096u; bufs[3].is_native_backed = 1; bufs[3].native_va = va_ind; bufs[3].native_handle = h_ind;

    /* Submit 1 CB with 5 dispatches:
     *   0: direct with dynamic LDS 2048B (4 blocks) + shared atomic ADD
     *   1..4: 4 consecutive indirect dispatches at offsets 0, 12, 24, 36; disp 1 also shared atomic ADD
     *         with need_barrier=0 -> async runtime MUST automatically enforce CS_PARTIAL_FLUSH + ACQUIRE_MEM */
    nvmtl_native_async_dispatch disps[5];
    memset(disps, 0, sizeof disps);
    for (uint32_t i = 0; i < 5u; i++) {
        disps[i].d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
        disps[i].d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
        disps[i].d.isa_gpu_va = 0x0000000100100000ull;
        disps[i].d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
        disps[i].d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
        disps[i].d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
        disps[i].d.wave_size = 32u;
        disps[i].d.tg_size[0] = 64u; disps[i].d.tg_size[1] = 1u; disps[i].d.tg_size[2] = 1u;
        disps[i].set0_ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
        disps[i].n_set0_bindings = 3u;
        disps[i].set0_buffer_index[0] = 0u; disps[i].set0_stride_bytes[0] = 4u;
        disps[i].set0_buffer_index[1] = 1u; disps[i].set0_stride_bytes[1] = 4u;
        disps[i].set0_buffer_index[2] = 2u; disps[i].set0_stride_bytes[2] = 4u;
        disps[i].n_scalars = 1u;
        disps[i].scalars[0] = 256u;
        if (i == 0u) {
            disps[i].d.grid[0] = 4u; disps[i].d.grid[1] = 1u; disps[i].d.grid[2] = 1u;
            disps[i].p2_lds_enable = 1;
            disps[i].p2_static_lds_bytes = 0u;
            nvmtl_native_p2_lds_reset(&disps[i].p2_lds_state);
            CHECK_EQ_U32(nvmtl_native_p2_lds_set(&disps[i].p2_lds_state, 0u, 2048u, 16u),
                         NVMTL_NATIVE_P2_REJECT_NONE);
            disps[i].p2_atomic_op = NVMTL_NATIVE_ATOMIC_BUF_U32_ADD;
            disps[i].p2_atomic_shared = 1;
        } else {
            disps[i].indirect = 1;
            disps[i].indirect_buffer_index = 3u;
            disps[i].indirect_offset = (i - 1u) * 12u;
            disps[i].same_pipeline = (i > 1u) ? 1 : 0;
            if (i == 1u) {
                disps[i].p2_atomic_op = NVMTL_NATIVE_ATOMIC_BUF_U32_ADD;
                disps[i].p2_atomic_shared = 1;
                disps[i].need_barrier = 0; /* auto-inserted by P2 coherency gate */
            } else {
                disps[i].need_barrier = 1;
            }
        }
    }

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs;
    desc.n_buffers = 4u;
    desc.dispatches = disps;
    desc.n_dispatches = 5u;

    uint64_t seqno = 0;
    CHECK_EQ_U32(nvmtl_native_async_submit(rt, &desc, &seqno), NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    CHECK_EQ_U64(mock.submit_count, 1u);

    ib_scan_result scan;
    CHECK(scan_gfx11_ib(mock.last_ib, mock.last_ib_dwords, &scan) == 0);
    CHECK_EQ_U32(scan.dispatch_direct_count, 1u);
    CHECK_EQ_U32(scan.dispatch_indirect_count, 4u);
    CHECK_EQ_U32(scan.set_base_count, 0u);
    CHECK_EQ_U32(scan.cs_partial_flush_count, 4u);
    /* Preamble emits 1 initial ACQUIRE_MEM + 4 inter-dispatch ACQUIRE_MEM = 5 total. */
    CHECK_EQ_U32(scan.acquire_mem_gcr_c381_count, 5u);
    CHECK(scan.rsrc2_writes >= 1u);
    CHECK_EQ_U32((scan.rsrc2_values[0] >> 15u) & 0x1FFu, 4u); /* 2048B / 512B = 4 blocks */
    for (uint32_t k = 0; k < 4u; k++) {
        CHECK_EQ_U64(scan.indirect_vas[k], va_ind + (uint64_t)(k * 12u));
    }

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U64(st.dispatches_indirect, 4u);
    CHECK_EQ_U64(st.dispatches_p2_lds, 1u);
    CHECK_EQ_U64(st.dispatches_p2_atomics, 2u);
    CHECK_EQ_U64(st.dispatches_p2_indirect_batched, 4u);
    CHECK_EQ_U64(st.p2_barriers_emitted, 4u);

    /* Fail-closed in async ring: oversized dynamic LDS -> NVMTL_PM4_ERR_LDS + counted reject */
    nvmtl_native_async_dispatch bad_d = disps[0];
    bad_d.p2_static_lds_bytes = 65536u;
    nvmtl_native_p2_lds_reset(&bad_d.p2_lds_state);
    (void)nvmtl_native_p2_lds_set(&bad_d.p2_lds_state, 0u, 16u, 16u);
    desc.dispatches = &bad_d;
    desc.n_dispatches = 1u;
    CHECK_EQ_U32(nvmtl_native_async_submit(rt, &desc, &seqno), NVMTL_PM4_ERR_LDS);
    CHECK_EQ_U64(mock.submit_count, 1u);

    /* Fail-closed in async ring: unsupported atomic op -> NVMTL_PM4_ERR_STATE + counted reject */
    nvmtl_native_async_dispatch bad_a = disps[0];
    bad_a.p2_lds_enable = 0;
    bad_a.p2_atomic_op = NVMTL_NATIVE_ATOMIC_UNSUPPORTED;
    desc.dispatches = &bad_a;
    CHECK_EQ_U32(nvmtl_native_async_submit(rt, &desc, &seqno), NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U64(mock.submit_count, 1u);

    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U64(st.p2_rejects[NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW], 1u);
    CHECK_EQ_U64(st.p2_rejects[NVMTL_NATIVE_P2_REJECT_ATOMIC_OP], 1u);

    nvmtl_native_async_close(rt);
    (void)hm_bo_free(&mock, h_a);
    (void)hm_bo_free(&mock, h_b);
    (void)hm_bo_free(&mock, h_c);
    (void)hm_bo_free(&mock, h_ind);
    async_mock_destroy(&mock);
}

int main(void)
{
    test_lds_blocks_and_rsrc2();
    test_dynamic_lds_packing();
    test_env_gate_and_telemetry();
    test_sync_batch_p2_lds_atomics_and_indirect();
    test_async_ring_p2_batch();

    if (g_failures) {
        fprintf(stderr, "test_native_compute_p2: FAIL (%d failures out of %d checks)\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_native_compute_p2: OK (%d checks)\n", g_checks);
    return 0;
}
