/*
 * Offline unit tests for the P0 zero-copy native compute path.
 *
 * CPU only, ASan + UBSan. No Vulkan, no Metal, no IOKit, no device, no GPU submit: the async runtime runs
 * against the in-memory host-backed mock transport. What is proved:
 *
 *   - nvmtl_native_buf_coh.h state machine: every transition (RADV -> NATIVE -> NATIVE with zero copies ->
 *     RADV drain + sync -> NATIVE), reference counts, deferred free, eligibility gate;
 *   - 16-CB async zero-copy batch: staged_copies == 0, zero_copy_bindings > 0, FIFO retirement, MTLSharedEvent
 *     chain, backpressure;
 *   - mixed-path data consistency: blit -> compute -> blit, compute -> texture fallback, compute -> indirect
 *     fallback, driven through the same coherence state machine the driver uses;
 *   - a buffer released while native submissions are still in flight: deferred VMID B BO release, no UAF/leak;
 *   - VMID A poison interception with zero-copy enabled: a VMID A address that collides with a native binding is
 *     still refused with NVMTL_NATIVE_FALLBACK_VMID_LEAK / vmid_refusals, and nothing is submitted;
 *   - default radv path: eligibility is 0 without the opt-in and no zero-copy binding is ever made.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_native_buf_coh.h"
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
        fprintf(stderr, "FAIL %s:%d: %s == 0x%08X, expected 0x%08X\n", __FILE__, __LINE__, #a, a_, b_); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
    g_checks++; \
    const uint64_t a_ = (uint64_t)(a), b_ = (uint64_t)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == %llu, expected %llu\n", __FILE__, __LINE__, #a, \
                (unsigned long long)a_, (unsigned long long)b_); \
        g_failures++; \
    } \
} while (0)

/* ---- host-backed mock transport (same shape as test_native_compute_backend.c) ---------------------------------- */

#define HM_MAX_BOS 512
#define HM_LOW_BASE  0x0000000100000000ull
#define HM_LOW_LAST  (HM_LOW_BASE + 0x40000000ull)
#define HM_HIGH_BASE 0xFFFF800000000000ull
#define HM_HIGH_LAST (HM_HIGH_BASE + 0x40000000ull)

typedef void (*hm_submit_hook)(void *user, uint64_t seq, uint32_t submit_index);

typedef struct {
    pthread_mutex_t lock;
    int auto_retire;
    int fail_submit;
    uint32_t next_handle;
    uint64_t next_seqno;
    uint64_t retired_seqno;
    uint64_t submit_count;
    uint32_t live_bos;
    uint64_t low_next, high_next;
    hm_submit_hook hook;
    void *hook_user;
    struct { uint32_t handle; uint64_t gpu_va, size; void *mem; int live, high; } bo[HM_MAX_BOS];
    uint32_t n_bo;
} host_mock;

static uint64_t hm_align_up(uint64_t v, uint64_t a)
{
    if (!a) a = 4096;
    return (v + a - 1u) & ~(a - 1u);
}

static void host_mock_init(host_mock *m)
{
    memset(m, 0, sizeof *m);
    pthread_mutex_init(&m->lock, NULL);
    m->auto_retire = 1;
    m->low_next = HM_LOW_BASE;
    m->high_next = HM_HIGH_BASE;
}

static void host_mock_destroy(host_mock *m)
{
    if (!m) return;
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live) { free(m->bo[i].mem); m->bo[i].live = 0; }
    }
    pthread_mutex_destroy(&m->lock);
}

static void host_mock_release_all(host_mock *m)
{
    pthread_mutex_lock(&m->lock);
    m->auto_retire = 1;
    m->retired_seqno = m->next_seqno;
    pthread_mutex_unlock(&m->lock);
}

static uint32_t host_mock_live(host_mock *m)
{
    pthread_mutex_lock(&m->lock);
    const uint32_t v = m->live_bos;
    pthread_mutex_unlock(&m->lock);
    return v;
}

static int host_mock_handle_live(host_mock *m, uint32_t handle)
{
    int live = 0;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) { live = 1; break; }
    }
    pthread_mutex_unlock(&m->lock);
    return live;
}

static int host_mock_alloc_window(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                                  uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    host_mock *m = (host_mock *)ctx;
    (void)domain;
    if (!m || !size || !handle || !gpu_va || !out_size) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->n_bo >= HM_MAX_BOS) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t rounded = hm_align_up(size, 4096u);
    const uint64_t step = align < 0x10000u ? 0x10000u : align;
    uint64_t base = high ? m->high_next : m->low_next;
    const uint64_t last = high ? HM_HIGH_LAST : HM_LOW_LAST;
    uint64_t va = hm_align_up(base, step);
    if (va + rounded - 1u < va || va + rounded - 1u > last) { pthread_mutex_unlock(&m->lock); return 0; }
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
    m->bo[slot].high = high ? 1 : 0;
    if (high) m->high_next = hm_align_up(va + rounded, 0x10000u);
    else m->low_next = hm_align_up(va + rounded, 0x10000u);
    m->live_bos++;
    pthread_mutex_unlock(&m->lock);
    *handle = h;
    *gpu_va = va;
    *out_size = rounded;
    return 1;
}

static int host_mock_bo_alloc_cb(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                                 uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    return host_mock_alloc_window(ctx, size, align, domain, 0, handle, gpu_va, out_size);
}

static int host_mock_bo_free_cb(void *ctx, uint32_t handle)
{
    host_mock *m = (host_mock *)ctx;
    if (!m || !handle) return 0;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) {
            free(m->bo[i].mem);
            m->bo[i].mem = NULL;
            m->bo[i].live = 0;
            if (m->live_bos) m->live_bos--;
            pthread_mutex_unlock(&m->lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void *host_mock_cpu_map_cb(void *ctx, uint32_t handle)
{
    host_mock *m = (host_mock *)ctx;
    if (!m || !handle) return NULL;
    void *mem = NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) { mem = m->bo[i].mem; break; }
    }
    pthread_mutex_unlock(&m->lock);
    return mem;
}

static int host_mock_ctx_create(void *ctx, uint32_t *ctx_id)
{
    (void)ctx;
    if (!ctx_id) return 0;
    *ctx_id = 1;
    return 1;
}

static int host_mock_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                               nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    host_mock *m = (host_mock *)ctx;
    (void)ip;
    if (!m || !seqno || ctx_id != 1 || !ib_dwords || (ib_gpu_va & 3u)) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->fail_submit) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t seq = ++m->next_seqno;
    m->submit_count++;
    const uint32_t idx = (uint32_t)m->submit_count;
    if (m->auto_retire) m->retired_seqno = seq;
    hm_submit_hook hook = m->hook;
    void *hook_user = m->hook_user;
    pthread_mutex_unlock(&m->lock);
    if (hook) hook(hook_user, seq, idx);
    *seqno = seq;
    return 1;
}

static int host_mock_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    host_mock *m = (host_mock *)ctx;
    (void)timeout_ns;
    if (!m || !retired) return 0;
    pthread_mutex_lock(&m->lock);
    *retired = (seqno && seqno <= m->retired_seqno) ? 1 : 0;
    pthread_mutex_unlock(&m->lock);
    return 1;
}

static void host_mock_transport(host_mock *m, nvmtl_pm4_transport *t)
{
    memset(t, 0, sizeof *t);
    t->bo_alloc = host_mock_bo_alloc_cb;
    t->bo_free = host_mock_bo_free_cb;
    t->ctx_create = host_mock_ctx_create;
    t->submit_ib = host_mock_submit_ib;
    t->wait_seq = host_mock_wait_seq;
    t->ctx = m;
}

static int zc_open(host_mock *m, nvmtl_native_async **rt)
{
    nvmtl_pm4_transport t;
    host_mock_transport(m, &t);
    const nvmtl_native_async_maps maps = { host_mock_alloc_window, host_mock_cpu_map_cb, m };
    return nvmtl_native_async_open(rt, t, maps, HM_LOW_BASE, HM_LOW_LAST, HM_HIGH_BASE, HM_HIGH_LAST,
                                   1000000000ull);
}

static void zc_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

#define ZC_N 256u
#define ZC_BYTES (ZC_N * sizeof(uint32_t))

static void zc_make_dispatch(nvmtl_native_async_dispatch *ad, uint64_t isa_va, uint32_t n)
{
    memset(ad, 0, sizeof *ad);
    ad->d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    ad->d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    ad->d.isa_gpu_va = isa_va;
    ad->d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    ad->d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    ad->d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    ad->d.resource_limits = 0;
    ad->d.wave_size = 32;
    ad->d.tg_size[0] = 64; ad->d.tg_size[1] = 1; ad->d.tg_size[2] = 1;
    ad->d.grid[0] = (n + 63u) / 64u; ad->d.grid[1] = 1; ad->d.grid[2] = 1;
    ad->set0_ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
    ad->n_set0_bindings = 3;
    ad->set0_buffer_index[0] = 0; ad->set0_buffer_index[1] = 1; ad->set0_buffer_index[2] = 2;
    ad->n_scalars = 1;
    ad->scalars[0] = n;
}

/* ---- 1. coherence state machine -------------------------------------------------------------------------------- */

static void test_coh_state_machine(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);
    CHECK_EQ_U32(c.in_flight_native_refs, 0u);
    CHECK_EQ_U32(c.in_flight_radv_refs, 0u);
    CHECK(strcmp(nvmtl_coh_state_name(NVMTL_COH_RADV), "RADV") == 0);
    CHECK(strcmp(nvmtl_coh_state_name(NVMTL_COH_NATIVE), "NATIVE") == 0);
    CHECK(strcmp(nvmtl_coh_state_name(NVMTL_COH_BOTH_CLEAN), "BOTH_CLEAN") == 0);

    /* BOTH_CLEAN -> NATIVE acquire needs no copy. */
    CHECK_EQ_U32(nvmtl_coh_native_acquire(&c), 0u);
    CHECK(c.state == NVMTL_COH_NATIVE);
    CHECK_EQ_U32(c.in_flight_native_refs, 1u);
    CHECK_EQ_U64(c.sync_in_copies, 0u);
    CHECK_EQ_U64(c.copies_skipped, 1u);
    CHECK_EQ_U32(nvmtl_coh_native_release(&c, 1), 0u);
    CHECK_EQ_U32(c.in_flight_native_refs, 0u);
    CHECK(c.state == NVMTL_COH_NATIVE);

    /* Consecutive NATIVE submits: zero copies in either direction. */
    for (int i = 0; i < 16; i++) {
        CHECK_EQ_U32(nvmtl_coh_native_acquire(&c), 0u);
        CHECK_EQ_U32(nvmtl_coh_native_release(&c, 1), 0u);
    }
    CHECK_EQ_U64(c.sync_in_copies, 0u);
    CHECK_EQ_U64(c.sync_out_copies, 0u);
    CHECK_EQ_U32(c.in_flight_native_refs, 0u);
    CHECK_EQ_U32(c.native_submits, 17u);

    /* NATIVE -> RADV: one sync out, then RADV -> NATIVE: one sync in + writeback. */
    CHECK_EQ_U32(nvmtl_coh_radv_acquire(&c), 1u);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);
    CHECK_EQ_U32(c.in_flight_radv_refs, 1u);
    nvmtl_coh_radv_synced(&c);
    CHECK_EQ_U32(nvmtl_coh_radv_release(&c, 1), 1u);
    CHECK(c.state == NVMTL_COH_RADV);
    CHECK_EQ_U32(c.in_flight_radv_refs, 0u);
    nvmtl_coh_radv_writeback_done(&c);
    CHECK(c.state == NVMTL_COH_NATIVE);
    CHECK_EQ_U64(c.sync_out_copies, 1u);

    nvmtl_coh_mark_radv(&c);   /* a RADV write left A authoritative */
    CHECK_EQ_U32(nvmtl_coh_native_acquire(&c), 1u);   /* state RADV: copy A -> B */
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);
    nvmtl_coh_native_synced(&c);
    CHECK(c.state == NVMTL_COH_NATIVE);
    CHECK_EQ_U64(c.sync_in_copies, 1u);
    CHECK_EQ_U32(nvmtl_coh_native_release(&c, 1), 0u);

    /* A RADV acquire while a native submission is in flight fails closed. */
    CHECK_EQ_U32(nvmtl_coh_native_acquire(&c), 0u);
    CHECK_EQ_U32(nvmtl_coh_radv_acquire(&c), (uint32_t)-1);
    CHECK_EQ_U32(c.in_flight_radv_refs, 0u);
    CHECK_EQ_U32(nvmtl_coh_native_release(&c, 0), 0u);

    /* Deferred free: pending_free waits for the last native reference. */
    CHECK_EQ_U32(nvmtl_coh_native_acquire(&c), 0u);
    CHECK_EQ_U32(nvmtl_coh_native_acquire(&c), 0u);
    CHECK_EQ_U32(nvmtl_coh_request_free(&c), 0u);
    CHECK_EQ_U32(nvmtl_coh_should_free(&c), 0u);
    CHECK_EQ_U32(nvmtl_coh_native_release(&c, 1), 0u);
    CHECK_EQ_U32(nvmtl_coh_should_free(&c), 0u);
    CHECK_EQ_U32(nvmtl_coh_native_release(&c, 1), 1u);
    CHECK_EQ_U32(nvmtl_coh_should_free(&c), 1u);

    /* RADV abort leaves B authoritative when it had been synced; a failed RADV release does the same. */
    nvmtl_coh_init(&c);
    nvmtl_coh_mark_native(&c);
    CHECK_EQ_U32(nvmtl_coh_radv_acquire(&c), 1u);
    nvmtl_coh_radv_abort(&c);
    CHECK(c.state == NVMTL_COH_NATIVE);
    CHECK_EQ_U32(c.in_flight_radv_refs, 0u);
    CHECK_EQ_U32(nvmtl_coh_radv_acquire(&c), 1u);
    nvmtl_coh_radv_synced(&c);
    CHECK_EQ_U32(nvmtl_coh_radv_release(&c, 0), 0u);
    CHECK(c.state == NVMTL_COH_NATIVE);

    /* RADV authoritative -> RADV acquire needs no copy. */
    nvmtl_coh_mark_radv(&c);
    const uint64_t before_out = c.sync_out_copies;
    CHECK_EQ_U32(nvmtl_coh_radv_acquire(&c), 0u);
    CHECK_EQ_U64(c.sync_out_copies, before_out);
    CHECK_EQ_U32(nvmtl_coh_radv_release(&c, 0), 0u);
    CHECK(c.state == NVMTL_COH_RADV);
}

static void test_eligibility_and_default_radv(void)
{
    CHECK_EQ_U32(nvmtl_native_buf_eligible(0, 1, 1, 4096), 0u);
    CHECK_EQ_U32(nvmtl_native_buf_eligible(1, 0, 1, 4096), 0u);
    CHECK_EQ_U32(nvmtl_native_buf_eligible(1, 1, 0, 4096), 0u);
    CHECK_EQ_U32(nvmtl_native_buf_eligible(1, 1, 1, 0), 0u);
    CHECK_EQ_U32(nvmtl_native_buf_eligible(1, 1, 1, 4096), 1u);
    CHECK_EQ_U32(nvmtl_native_buf_eligible(1, 1, 1, NVMTL_NATIVE_BUF_MAX_BYTES), 1u);
    CHECK_EQ_U32(nvmtl_native_buf_eligible(1, 1, 1, NVMTL_NATIVE_BUF_MAX_BYTES + 1u), 0u);

    nvmtl_native_fallback why = NVMTL_NATIVE_OK;
    CHECK(nvmtl_compute_backend_select("ZeroCopyTest", NULL, 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("ZeroCopyTest", "radv", 1, &why) == NVMTL_BACKEND_RADV);
}

/* ---- callback tracking helpers --------------------------------------------------------------------------------- */

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int n;
    int completed;
    int errors;
    int order[256];
} cb_log;

typedef struct {
    cb_log *log;
    int tag;
} cb_item;

static void cb_log_init(cb_log *l)
{
    memset(l, 0, sizeof *l);
    pthread_mutex_init(&l->lock, NULL);
    pthread_cond_init(&l->cond, NULL);
}

static void cb_log_destroy(cb_log *l)
{
    pthread_cond_destroy(&l->cond);
    pthread_mutex_destroy(&l->lock);
}

static void cb_on_complete(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    cb_item *it = (cb_item *)user;
    pthread_mutex_lock(&it->log->lock);
    if (it->log->n < 256) it->log->order[it->log->n] = it->tag;
    it->log->n++;
    it->log->completed++;
    if (status != NVMTL_PM4_OK) it->log->errors++;
    pthread_cond_broadcast(&it->log->cond);
    pthread_mutex_unlock(&it->log->lock);
}

static void cb_log_wait(cb_log *l, int want)
{
    pthread_mutex_lock(&l->lock);
    while (l->completed < want) pthread_cond_wait(&l->cond, &l->lock);
    pthread_mutex_unlock(&l->lock);
}

/* ---- 2. 16-CB async zero-copy: no staging copies, FIFO, bit-exact ---------------------------------------------- */

typedef struct {
    uint32_t *a, *b;
    uint32_t *c[32];
    uint32_t n;
} vecadd_ctx;

static void vecadd_hook(void *user, uint64_t seq, uint32_t submit_index)
{
    (void)seq;
    vecadd_ctx *v = (vecadd_ctx *)user;
    if (submit_index < 1u || submit_index > 32u) return;
    uint32_t *dst = v->c[submit_index - 1u];
    if (!dst) return;
    for (uint32_t i = 0; i < v->n; i++) dst[i] = v->a[i] + v->b[i];
}

typedef struct {
    nvmtl_native_async *rt;
    nvmtl_native_async_submit_desc *d;
    int rc;
    uint64_t seq;
} bp_arg;

static void *bp_trampoline(void *p)
{
    bp_arg *a = (bp_arg *)p;
    a->rc = (int)nvmtl_native_async_submit(a->rt, a->d, &a->seq);
    return NULL;
}

static void test_zerocopy_16cb_async(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(zc_open(&m, &rt) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    nvmtl_native_async_dispatch ad;
    zc_make_dispatch(&ad, isa_va, ZC_N);

    enum { kCB = 16 };
    uint32_t ha = 0, hb = 0, hc[kCB];
    uint64_t vaa = 0, vab = 0, vac[kCB];
    uint64_t sza = 0, szb = 0, szc = 0;
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &ha, &vaa, &sza) == 1);
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &hb, &vab, &szb) == 1);
    uint32_t *a = (uint32_t *)host_mock_cpu_map_cb(&m, ha);
    uint32_t *b = (uint32_t *)host_mock_cpu_map_cb(&m, hb);
    CHECK(a != NULL && b != NULL);
    vecadd_ctx vctx;
    memset(&vctx, 0, sizeof vctx);
    vctx.a = a; vctx.b = b; vctx.n = ZC_N;
    for (uint32_t i = 0; i < ZC_N; i++) { a[i] = i; b[i] = i * 3u; }
    for (int i = 0; i < kCB; i++) {
        CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &hc[i], &vac[i], &szc) == 1);
        vctx.c[i] = (uint32_t *)host_mock_cpu_map_cb(&m, hc[i]);
        CHECK(vctx.c[i] != NULL);
        memset(vctx.c[i], 0xA5, ZC_BYTES);
    }
    m.hook = vecadd_hook;
    m.hook_user = &vctx;

    /* Hold retirement so all 16 are genuinely in flight, then release them in FIFO order. */
    m.auto_retire = 0;
    cb_log log;
    cb_log_init(&log);
    cb_item items[kCB];
    uint64_t last_seq = 0;
    for (int i = 0; i < kCB; i++) {
        items[i].log = &log;
        items[i].tag = i;
        const nvmtl_native_async_buffer bufs[3] = {
            { a, ZC_BYTES, 0x0000800000100000ull + 0x10000ull, 0, 0, 1, vaa, ha },
            { b, ZC_BYTES, 0x0000800000200000ull + 0x10000ull, 0, 0, 1, vab, hb },
            { vctx.c[i], ZC_BYTES, 0x0000800000300000ull + (uint64_t)i * 0x10000ull, 0, 0, 1, vac[i], hc[i] },
        };
        nvmtl_native_async_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.buffers = bufs;
        desc.n_buffers = 3;
        desc.dispatches = &ad;
        desc.n_dispatches = 1;
        desc.on_complete = cb_on_complete;
        desc.user = &items[i];
        uint64_t seq = 0;
        CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
        CHECK(seq != 0);
        CHECK(seq > last_seq);
        last_seq = seq;
    }
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), kCB);

    /* Backpressure: a 17th submission blocks until a slot retires. */
    {
        uint32_t h17 = 0;
        uint64_t va17 = 0, sz17 = 0;
        CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &h17, &va17, &sz17) == 1);
        uint32_t *c17 = (uint32_t *)host_mock_cpu_map_cb(&m, h17);
        CHECK(c17 != NULL);
        vctx.c[16] = c17;
        memset(c17, 0xA5, ZC_BYTES);
        const nvmtl_native_async_buffer bufs17[3] = {
            { a, ZC_BYTES, 0x0000800000100000ull + 0x10000ull, 0, 0, 1, vaa, ha },
            { b, ZC_BYTES, 0x0000800000200000ull + 0x10000ull, 0, 0, 1, vab, hb },
            { c17, ZC_BYTES, 0x0000800000300000ull + 16ull * 0x10000ull, 0, 0, 1, va17, h17 },
        };
        nvmtl_native_async_submit_desc d17;
        memset(&d17, 0, sizeof d17);
        d17.buffers = bufs17; d17.n_buffers = 3; d17.dispatches = &ad; d17.n_dispatches = 1;
        cb_item it17 = { &log, 16 };
        d17.on_complete = cb_on_complete; d17.user = &it17;
        struct bp_arg { nvmtl_native_async *rt; nvmtl_native_async_submit_desc *d; int rc; uint64_t seq; } bp = { rt, &d17, -99, 0 };
        pthread_t th;
        CHECK(pthread_create(&th, NULL, bp_trampoline, &bp) == 0);
        zc_sleep_ms(30);
        nvmtl_native_async_stats mid;
        nvmtl_native_async_stats_get(rt, &mid);
        CHECK(mid.backpressure_waits >= 1u);
        CHECK_EQ_U32(nvmtl_native_async_inflight(rt), kCB);
        /* Release all 16; the 17th then submits and retires. */
        host_mock_release_all(&m);
        pthread_join(th, NULL);
        CHECK(bp.rc == (int)NVMTL_PM4_OK);
        CHECK(bp.seq != 0);
        CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
        CHECK_EQ_U32(log.completed, kCB + 1);
        CHECK_EQ_U32(log.errors, 0);
        /* The first 16 callbacks are FIFO; the 17th is last. */
        int fifo_ok = 1;
        for (int i = 0; i < kCB; i++) if (log.order[i] != i) fifo_ok = 0;
        CHECK(fifo_ok);
        CHECK(log.order[kCB] == 16);
        for (uint32_t i = 0; i < ZC_N; i++) if (c17[i] != i * 4u) { CHECK(0); break; }
        CHECK(host_mock_bo_free_cb(&m, h17) == 1);
    }

    __sync_synchronize();
    for (int i = 0; i < kCB; i++) {
        uint32_t bad = 0;
        for (uint32_t j = 0; j < ZC_N; j++) if (vctx.c[i][j] != j * 4u) bad++;
        CHECK_EQ_U32(bad, 0u);
    }

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U64(st.submits, kCB + 1);
    CHECK_EQ_U64(st.completed, kCB + 1);
    CHECK_EQ_U64(st.failed, 0u);
    CHECK_EQ_U64(st.bytes_staged_in, 0u);
    CHECK_EQ_U64(st.bytes_staged_out, 0u);
    CHECK_EQ_U64(st.staged_copies, 0u);
    CHECK(st.zero_copy_bindings >= (uint64_t)(3 * (kCB + 1)));
    CHECK_EQ_U64(st.vmid_refusals, 0u);
    CHECK(st.backpressure_waits >= 1u);

    nvmtl_native_async_close(rt);
    CHECK(host_mock_bo_free_cb(&m, ha) == 1);
    CHECK(host_mock_bo_free_cb(&m, hb) == 1);
    for (int i = 0; i < kCB; i++) CHECK(host_mock_bo_free_cb(&m, hc[i]) == 1);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    cb_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- 3. MTLSharedEvent (nvmtl_native_event) 2-CB zero-copy chain ------------------------------------------------ */

typedef struct {
    uint32_t *a, *b;
    uint32_t *c1, *c2;
    uint32_t n;
} chain_ctx;

static void chain_hook(void *user, uint64_t seq, uint32_t submit_index)
{
    (void)seq;
    chain_ctx *v = (chain_ctx *)user;
    for (uint32_t i = 0; i < v->n; i++) {
        if (submit_index == 1u) v->c1[i] = v->a[i] + v->b[i];
        else if (submit_index == 2u) v->c2[i] = v->c1[i] + v->b[i];
    }
}

static void test_zerocopy_event_chain(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(zc_open(&m, &rt) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    nvmtl_native_async_dispatch ad;
    zc_make_dispatch(&ad, isa_va, ZC_N);

    uint32_t ha = 0, hb = 0, h1 = 0, h2 = 0;
    uint64_t vaa = 0, vab = 0, va1 = 0, va2 = 0, sz = 0;
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &ha, &vaa, &sz) == 1);
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &hb, &vab, &sz) == 1);
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &h1, &va1, &sz) == 1);
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &h2, &va2, &sz) == 1);
    uint32_t *a = (uint32_t *)host_mock_cpu_map_cb(&m, ha);
    uint32_t *b = (uint32_t *)host_mock_cpu_map_cb(&m, hb);
    uint32_t *c1 = (uint32_t *)host_mock_cpu_map_cb(&m, h1);
    uint32_t *c2 = (uint32_t *)host_mock_cpu_map_cb(&m, h2);
    CHECK(a && b && c1 && c2);
    for (uint32_t i = 0; i < ZC_N; i++) { a[i] = i; b[i] = i * 2u; c1[i] = 0xEE; c2[i] = 0xEE; }
    chain_ctx cc = { a, b, c1, c2, ZC_N };
    m.hook = chain_hook;
    m.hook_user = &cc;
    m.auto_retire = 0;

    nvmtl_native_event e1, e2;
    nvmtl_native_event_init(&e1);
    nvmtl_native_event_init(&e2);
    cb_log log;
    cb_log_init(&log);
    cb_item it1 = { &log, 1 }, it2 = { &log, 2 };

    const nvmtl_native_async_buffer b1[3] = {
        { a, ZC_BYTES, 0x0000800000100000ull, 0, 0, 1, vaa, ha },
        { b, ZC_BYTES, 0x0000800000200000ull, 0, 0, 1, vab, hb },
        { c1, ZC_BYTES, 0x0000800000300000ull, 0, 0, 1, va1, h1 },
    };
    const nvmtl_native_async_buffer b2[3] = {
        { c1, ZC_BYTES, 0x0000800000300000ull, 0, 0, 1, va1, h1 },
        { b, ZC_BYTES, 0x0000800000200000ull, 0, 0, 1, vab, hb },
        { c2, ZC_BYTES, 0x0000800000400000ull, 0, 0, 1, va2, h2 },
    };
    nvmtl_native_async_submit_desc d1, d2;
    memset(&d1, 0, sizeof d1); memset(&d2, 0, sizeof d2);
    d1.buffers = b1; d1.n_buffers = 3; d1.dispatches = &ad; d1.n_dispatches = 1;
    d1.signal_event = &e1; d1.signal_value = 1;
    d1.on_complete = cb_on_complete; d1.user = &it1;
    d2.buffers = b2; d2.n_buffers = 3; d2.dispatches = &ad; d2.n_dispatches = 1;
    d2.wait_event = &e1; d2.wait_value = 1;
    d2.signal_event = &e2; d2.signal_value = 2;
    d2.on_complete = cb_on_complete; d2.user = &it2;
    uint64_t s1 = 0, s2 = 99;
    CHECK(nvmtl_native_async_submit(rt, &d1, &s1) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_submit(rt, &d2, &s2) == NVMTL_PM4_OK);
    CHECK(s1 != 0);
    CHECK_EQ_U64(s2, 0u);   /* deferred behind e1 */
    nvmtl_native_async_stats mid;
    nvmtl_native_async_stats_get(rt, &mid);
    CHECK_EQ_U64(mid.deferred, 1u);

    /* Let CB1 retire; its completion signals e1, which unblocks CB2. */
    host_mock_release_all(&m);
    /* CB2 is deferred; after CB1 retires, auto_retire is 1 so CB2 retires too. */
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    cb_log_wait(&log, 2);
    CHECK_EQ_U32(log.errors, 0);
    CHECK_EQ_U32(log.order[0], 1u);
    CHECK_EQ_U32(log.order[1], 2u);
    CHECK_EQ_U64(nvmtl_native_event_value(&e1), 1u);
    CHECK_EQ_U64(nvmtl_native_event_value(&e2), 2u);
    for (uint32_t i = 0; i < ZC_N; i++) {
        if (c1[i] != i * 3u || c2[i] != i * 5u) { CHECK(0); break; }
    }
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U64(st.staged_copies, 0u);
    CHECK(st.zero_copy_bindings >= 6u);

    nvmtl_native_event_destroy(&e1);
    nvmtl_native_event_destroy(&e2);
    nvmtl_native_async_close(rt);
    CHECK(host_mock_bo_free_cb(&m, ha) == 1);
    CHECK(host_mock_bo_free_cb(&m, hb) == 1);
    CHECK(host_mock_bo_free_cb(&m, h1) == 1);
    CHECK(host_mock_bo_free_cb(&m, h2) == 1);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    cb_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- 4. mixed-path coherence model (blit -> compute -> blit, fallbacks) ----------------------------------------- */

typedef struct {
    host_mock *m;
    uint32_t handle;
    uint64_t va;
    size_t size;
    uint32_t *native;   /* VMID B CPU map */
    uint32_t *radv;     /* VMID A copy (malloc) */
    nvmtl_buf_coh coh;
    int owner_gone;
    int freed;
} tbuf;

typedef struct {
    tbuf *in0, *in1, *out;
    uint32_t n;
    uint32_t handle_count;
} tcb_ctx;

static void tbuf_init(tbuf *b, host_mock *m, uint32_t fill)
{
    memset(b, 0, sizeof *b);
    b->m = m;
    b->size = ZC_BYTES;
    uint64_t got = 0;
    if (!host_mock_alloc_window(m, ZC_BYTES, 4096u, 0, 0, &b->handle, &b->va, &got)) return;
    b->native = (uint32_t *)host_mock_cpu_map_cb(m, b->handle);
    b->radv = (uint32_t *)calloc(1, ZC_BYTES);
    nvmtl_coh_init(&b->coh);
    nvmtl_coh_mark_native(&b->coh);
    for (uint32_t i = 0; i < ZC_N; i++) { b->native[i] = fill + i; b->radv[i] = fill + i; }
}

static void tbuf_destroy(tbuf *b)
{
    if (!b) return;
    if (!b->freed && b->handle) {
        host_mock_bo_free_cb(b->m, b->handle);
        b->freed = 1;
    }
    free(b->radv);
    b->radv = NULL;
}

/* App release while in-flight: free now when idle, else defer to the retirement path. */
static int tbuf_release_if_ready(tbuf *b)
{
    if (!b->owner_gone) return 0;
    if (!nvmtl_coh_should_free(&b->coh)) return 0;
    if (!b->freed) {
        host_mock_bo_free_cb(b->m, b->handle);
        b->freed = 1;
    }
    return 1;
}

static void tbuf_acquire_native(tbuf *b)
{
    const int need = nvmtl_coh_native_acquire(&b->coh);
    if (need) memcpy(b->native, b->radv, b->size);
    nvmtl_coh_native_synced(&b->coh);
}

static void tbuf_release_native_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    tcb_ctx *c = (tcb_ctx *)user;
    tbuf *all[3] = { c->in0, c->in1, c->out };
    for (int i = 0; i < 3; i++) {
        tbuf *b = all[i];
        if (!b) continue;
        int dup = 0;
        for (int k = 0; k < i; k++) if (all[k] == b) dup = 1;
        if (dup) continue;
        (void)nvmtl_coh_native_release(&b->coh, status == NVMTL_PM4_OK);
        (void)tbuf_release_if_ready(b);
    }
    c->handle_count++;
}

static void tbuf_native_vecadd(nvmtl_native_async *rt, uint64_t isa_va, tbuf *in0, tbuf *in1, tbuf *out)
{
    nvmtl_native_async_dispatch ad;
    zc_make_dispatch(&ad, isa_va, ZC_N);
    tbuf *all[3] = { in0, in1, out };
    for (int i = 0; i < 3; i++) {
        int dup = 0;
        for (int k = 0; k < i; k++) if (all[k] == all[i]) dup = 1;
        if (!dup) tbuf_acquire_native(all[i]);
    }
    const nvmtl_native_async_buffer bufs[3] = {
        { in0->native, ZC_BYTES, 0x0000800000100000ull, 0, 0, 1, in0->va, in0->handle },
        { in1->native, ZC_BYTES, 0x0000800000200000ull, 0, 0, 1, in1->va, in1->handle },
        { out->native, ZC_BYTES, 0x0000800000300000ull, 0, 0, 1, out->va, out->handle },
    };
    tcb_ctx c = { in0, in1, out, ZC_N, 0 };
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
    desc.on_complete = tbuf_release_native_cb; desc.user = &c;
    CHECK(nvmtl_native_async_submit(rt, &desc, NULL) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    /* The mock hook computed on the native maps at submit time; this is the GPU write. */
    for (uint32_t i = 0; i < ZC_N; i++) out->native[i] = in0->native[i] + in1->native[i];
}

/* Enter a RADV submission: drain native refs (the runtime wait does that in this model), sync B -> A when
 * needed, run the CPU-simulated RADV op on the VMID A copies, then sync A -> B. */
static void tbuf_radv_enter(tbuf **bufs, int n)
{
    for (int i = 0; i < n; i++) {
        tbuf *b = bufs[i];
        int dup = 0;
        for (int k = 0; k < i; k++) if (bufs[k] == b) dup = 1;
        if (dup) continue;
        int need = nvmtl_coh_radv_acquire(&b->coh);
        CHECK(need >= 0);
        if (need == 1) memcpy(b->radv, b->native, b->size);
        nvmtl_coh_radv_synced(&b->coh);
    }
}

static void tbuf_radv_exit(tbuf **bufs, int n, int ok)
{
    for (int i = 0; i < n; i++) {
        tbuf *b = bufs[i];
        int dup = 0;
        for (int k = 0; k < i; k++) if (bufs[k] == b) dup = 1;
        if (dup) continue;
        const int need = nvmtl_coh_radv_release(&b->coh, ok ? 1 : 0);
        if (need) {
            memcpy(b->native, b->radv, b->size);
            nvmtl_coh_radv_writeback_done(&b->coh);
        }
        (void)tbuf_release_if_ready(b);
    }
}

static void test_mixed_paths(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(zc_open(&m, &rt) == 0);
    if (!rt) { host_mock_destroy(&m); return; }
    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);

    tbuf A, B, C, D, E;
    tbuf_init(&A, &m, 0);
    tbuf_init(&B, &m, 1000);
    tbuf_init(&C, &m, 0);
    tbuf_init(&D, &m, 0);
    tbuf_init(&E, &m, 0);
    CHECK(A.native && B.native && C.native && D.native && E.native);

    /* blit (RADV) -> compute (native) -> blit (RADV) */
    {
        tbuf *blit1[2] = { &A, &B };
        tbuf_radv_enter(blit1, 2);
        for (uint32_t i = 0; i < ZC_N; i++) A.radv[i] = i;              /* blit writes A on VMID A */
        for (uint32_t i = 0; i < ZC_N; i++) B.radv[i] = i * 3u;
        tbuf_radv_exit(blit1, 2, 1);

        /* Native compute reads A, B from VMID B (zero-copy, synced from the RADV blit). */
        tbuf_native_vecadd(rt, isa_va, &A, &B, &C);
        for (uint32_t i = 0; i < ZC_N; i++) if (C.native[i] != i * 4u) { CHECK(0); break; }

        /* Second blit copies C (native result) to D on VMID A. */
        tbuf *blit2[2] = { &C, &D };
        tbuf_radv_enter(blit2, 2);
        memcpy(D.radv, C.radv, ZC_BYTES);
        tbuf_radv_exit(blit2, 2, 1);
        for (uint32_t i = 0; i < ZC_N; i++) {
            if (C.radv[i] != i * 4u || D.radv[i] != i * 4u || D.native[i] != i * 4u) { CHECK(0); break; }
        }
    }

    /* compute (native) -> texture-bound compute fallback (RADV reads C, writes D) */
    {
        tbuf_native_vecadd(rt, isa_va, &A, &B, &C);
        tbuf *fallback[2] = { &C, &D };
        tbuf_radv_enter(fallback, 2);
        for (uint32_t i = 0; i < ZC_N; i++) D.radv[i] = C.radv[i] + 1u;   /* simulated fallback kernel */
        tbuf_radv_exit(fallback, 2, 1);
        for (uint32_t i = 0; i < ZC_N; i++) {
            if (C.native[i] != i * 4u || D.native[i] != i * 4u + 1u || D.radv[i] != i * 4u + 1u) { CHECK(0); break; }
        }
    }

    /* compute (native) -> indirect-dispatch fallback (RADV reads D, writes E) */
    {
        tbuf_native_vecadd(rt, isa_va, &D, &B, &E);
        tbuf *fallback[2] = { &E, &C };
        tbuf_radv_enter(fallback, 2);
        for (uint32_t i = 0; i < ZC_N; i++) C.radv[i] = E.radv[i] * 2u;   /* simulated indirect fallback kernel */
        tbuf_radv_exit(fallback, 2, 1);
        for (uint32_t i = 0; i < ZC_N; i++) {
            const uint32_t want = (i * 4u + 1u + i * 3u) * 2u;
            if (C.native[i] != want || C.radv[i] != want) { CHECK(0); break; }
        }
    }

    /* CPU write through the native copy after RADV use must reach the next RADV boundary. */
    {
        for (uint32_t i = 0; i < ZC_N; i++) A.native[i] = 77u + i;   /* contents/cached pointer write */
        tbuf *blit[2] = { &A, &E };
        tbuf_radv_enter(blit, 2);
        for (uint32_t i = 0; i < ZC_N; i++) if (A.radv[i] != 77u + i) { CHECK(0); break; }
        memcpy(E.radv, A.radv, ZC_BYTES);
        tbuf_radv_exit(blit, 2, 1);
        for (uint32_t i = 0; i < ZC_N; i++) if (E.native[i] != 77u + i) { CHECK(0); break; }
    }

    nvmtl_native_async_close(rt);
    tbuf_destroy(&A); tbuf_destroy(&B); tbuf_destroy(&C); tbuf_destroy(&D); tbuf_destroy(&E);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

/* ---- 5. buffer released while native submissions are still in flight ------------------------------------------- */

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int done;
} rel_state;

typedef struct {
    rel_state *st;
    tbuf *buf;
    int dup;
} rel_ctx;

static void rel_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    rel_ctx *c = (rel_ctx *)user;
    (void)nvmtl_coh_native_release(&c->buf->coh, status == NVMTL_PM4_OK);
    (void)tbuf_release_if_ready(c->buf);
    pthread_mutex_lock(&c->st->lock);
    c->st->done++;
    pthread_cond_broadcast(&c->st->cond);
    pthread_mutex_unlock(&c->st->lock);
}

static void test_deferred_release_inflight(void)
{
    host_mock m;
    host_mock_init(&m);
    m.auto_retire = 0;
    nvmtl_native_async *rt = NULL;
    CHECK(zc_open(&m, &rt) == 0);
    if (!rt) { host_mock_destroy(&m); return; }
    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    nvmtl_native_async_dispatch ad;
    zc_make_dispatch(&ad, isa_va, ZC_N);

    tbuf A, B, C;
    tbuf_init(&A, &m, 0);
    tbuf_init(&B, &m, 500);
    tbuf_init(&C, &m, 0);
    CHECK(A.native && B.native && C.native);
    const uint32_t live_before = host_mock_live(&m);
    CHECK(live_before >= 3u);

    rel_state st;
    memset(&st, 0, sizeof st);
    pthread_mutex_init(&st.lock, NULL);
    pthread_cond_init(&st.cond, NULL);
    rel_ctx rc = { &st, &C, 0 };

    /* Two native submissions reference C (refcount 2). */
    for (int k = 0; k < 2; k++) {
        tbuf *all[3] = { &A, &B, &C };
        for (int i = 0; i < 3; i++) {
            int dup = 0;
            for (int j = 0; j < i; j++) if (all[j] == all[i]) dup = 1;
            if (!dup) tbuf_acquire_native(all[i]);
        }
        const nvmtl_native_async_buffer bufs[3] = {
            { A.native, ZC_BYTES, 0x0000800000100000ull, 0, 0, 1, A.va, A.handle },
            { B.native, ZC_BYTES, 0x0000800000200000ull, 0, 0, 1, B.va, B.handle },
            { C.native, ZC_BYTES, 0x0000800000300000ull, 0, 0, 1, C.va, C.handle },
        };
        nvmtl_native_async_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
        desc.on_complete = rel_cb; desc.user = &rc;
        CHECK(nvmtl_native_async_submit(rt, &desc, NULL) == NVMTL_PM4_OK);
    }
    CHECK_EQ_U32(C.coh.in_flight_native_refs, 2u);

    /* App releases C while both submissions are still in flight: BO must stay alive. */
    C.owner_gone = 1;
    CHECK_EQ_U32(nvmtl_coh_request_free(&C.coh), 0u);
    CHECK_EQ_U32(tbuf_release_if_ready(&C), 0u);
    CHECK_EQ_U32(C.freed, 0u);
    CHECK_EQ_U32(host_mock_handle_live(&m, C.handle), 1);

    /* Retire only the first submission: one reference remains, still not freed. */
    pthread_mutex_lock(&m.lock);
    m.retired_seqno = 1;
    pthread_mutex_unlock(&m.lock);
    pthread_mutex_lock(&st.lock);
    while (st.done < 1) pthread_cond_wait(&st.cond, &st.lock);
    pthread_mutex_unlock(&st.lock);
    CHECK_EQ_U32(C.coh.in_flight_native_refs, 1u);
    CHECK_EQ_U32(C.freed, 0u);
    CHECK_EQ_U32(host_mock_handle_live(&m, C.handle), 1);

    /* Retire the second: the deferred free releases the VMID B BO exactly once. */
    host_mock_release_all(&m);
    pthread_mutex_lock(&st.lock);
    while (st.done < 2) pthread_cond_wait(&st.cond, &st.lock);
    pthread_mutex_unlock(&st.lock);
    CHECK_EQ_U32(C.coh.in_flight_native_refs, 0u);
    CHECK_EQ_U32(C.freed, 1u);
    CHECK_EQ_U32(host_mock_handle_live(&m, C.handle), 0);
    CHECK_EQ_U32(host_mock_bo_free_cb(&m, C.handle), 0u);   /* already freed: no double free */
    C.handle = 0;

    /* A, B are still owned and in flight count 0 after both retired. */
    nvmtl_native_async_close(rt);
    tbuf_destroy(&A); tbuf_destroy(&B); tbuf_destroy(&C);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    pthread_cond_destroy(&st.cond);
    pthread_mutex_destroy(&st.lock);
    host_mock_destroy(&m);
}

/* ---- 6. VMID A poison interception with zero-copy enabled ------------------------------------------------------ */

static void test_vmid_poison_with_zerocopy(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(zc_open(&m, &rt) == 0);
    if (!rt) { host_mock_destroy(&m); return; }
    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    nvmtl_native_async_dispatch ad;
    zc_make_dispatch(&ad, isa_va, ZC_N);

    uint32_t ha = 0, hb = 0, hc = 0;
    uint64_t vaa = 0, vab = 0, vac = 0, sz = 0;
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &ha, &vaa, &sz) == 1);
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &hb, &vab, &sz) == 1);
    CHECK(host_mock_alloc_window(&m, ZC_BYTES, 4096u, 0, 0, &hc, &vac, &sz) == 1);
    void *ma = host_mock_cpu_map_cb(&m, ha);
    void *mb = host_mock_cpu_map_cb(&m, hb);
    void *mc = host_mock_cpu_map_cb(&m, hc);
    CHECK(ma && mb && mc);

    /* Disjoint VMID A poison addresses (upper half, as RADV uses) leave the zero-copy path intact. */
    const nvmtl_native_async_buffer good[3] = {
        { ma, ZC_BYTES, 0x0000800000100000ull, 0, 0, 1, vaa, ha },
        { mb, ZC_BYTES, 0x0000800000200000ull, 0, 0, 1, vab, hb },
        { mc, ZC_BYTES, 0x0000800000300000ull, 0, 0, 1, vac, hc },
    };
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = good; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
    uint64_t seq = 77;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    CHECK_EQ_U64(m.submit_count, 1u);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U64(st.staged_copies, 0u);
    CHECK(st.zero_copy_bindings >= 3u);
    CHECK_EQ_U64(st.completed, 1u);

    /* Worst case: a native-backed buffer whose vmid_a is ALSO a VMID A poison address equal to its own native
     * VMID B address. Poison is checked before the arena, so this is refused and NOTHING is submitted. */
    const nvmtl_native_async_buffer poisoned[3] = {
        { ma, ZC_BYTES, vaa, 0, 0, 1, vaa, ha },
        { mb, ZC_BYTES, 0x0000800000200000ull, 0, 0, 1, vab, hb },
        { mc, ZC_BYTES, 0x0000800000300000ull, 0, 0, 1, vac, hc },
    };
    desc.buffers = poisoned;
    seq = 77;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);
    CHECK_EQ_U64(seq, 0u);
    CHECK_EQ_U64(m.submit_count, 1u);
    nvmtl_native_async_stats_get(rt, &st);
    CHECK(st.vmid_refusals >= 1u);
    CHECK_EQ_U64(st.staged_copies, 0u);

    /* Another buffer's VMID A poison address equal to C's native address also refuses C's binding. */
    const nvmtl_native_async_buffer cross[3] = {
        { ma, ZC_BYTES, 0x0000800000100000ull, 0, 0, 1, vaa, ha },
        { mb, ZC_BYTES, 0x0000800000200000ull, 0, 0, 1, vab, hb },
        { mc, ZC_BYTES, vac, 0, 0, 1, vac, hc },
    };
    desc.buffers = cross;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);
    CHECK_EQ_U64(m.submit_count, 1u);

    nvmtl_native_async_close(rt);
    CHECK(host_mock_bo_free_cb(&m, ha) == 1);
    CHECK(host_mock_bo_free_cb(&m, hb) == 1);
    CHECK(host_mock_bo_free_cb(&m, hc) == 1);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

/* ---- 7. staged path still works and reports staged copies ------------------------------------------------------ */

static void test_staged_path_reports_copies(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(zc_open(&m, &rt) == 0);
    if (!rt) { host_mock_destroy(&m); return; }
    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    nvmtl_native_async_dispatch ad;
    zc_make_dispatch(&ad, isa_va, ZC_N);
    uint32_t a[ZC_N], b[ZC_N], c[ZC_N];
    for (uint32_t i = 0; i < ZC_N; i++) { a[i] = i; b[i] = i; c[i] = 0xDEADBEEFu; }
    const nvmtl_native_async_buffer bufs[3] = {
        { a, ZC_BYTES, 0x0000800000100000ull, 1, 0, 0, 0, 0 },
        { b, ZC_BYTES, 0x0000800000200000ull, 1, 0, 0, 0, 0 },
        { c, ZC_BYTES, 0x0000800000300000ull, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
    CHECK(nvmtl_native_async_submit(rt, &desc, NULL) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U64(st.staged_copies, 3u);   /* two inputs + one output */
    CHECK_EQ_U64(st.zero_copy_bindings, 0u);
    CHECK_EQ_U64(st.bytes_staged_in, 2u * ZC_BYTES);
    CHECK_EQ_U64(st.bytes_staged_out, ZC_BYTES);
    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

int main(void)
{
    test_coh_state_machine();
    test_eligibility_and_default_radv();
    test_zerocopy_16cb_async();
    test_zerocopy_event_chain();
    test_mixed_paths();
    test_deferred_release_inflight();
    test_vmid_poison_with_zerocopy();
    test_staged_path_reports_copies();

    if (g_failures) {
        fprintf(stderr, "\n%d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_native_compute_zerocopy: OK (%d checks)\n", g_checks);
    return 0;
}
