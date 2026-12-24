/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_async.c - Stage 2D: the async multi-command-buffer native compute runtime.
 *
 * See nvmtl_native_async.h for the contract. Everything here is pure C11 + pthreads: the transport is the
 * five-operation vtable, the BO arena and poison list are the runtime's own growable tables, and the BO reuse
 * pool is a bounded bucket cache. Nothing in this file opens a device.
 */
#include "nvmtl_native_async.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvmtl_native_runtime.h"   /* nvmtl_native_pool_bucket / nvmtl_native_pool_bucket_bytes */

/* Set while a completion callback runs on the retirement thread. A callback that tries to submit into a full
 * ring is refused instead of waiting on the ring slot it is itself holding. */
static _Thread_local int tls_in_async_callback;

/* ---- time helpers ----------------------------------------------------------------------------------------------- */

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void realtime_deadline_ms(struct timespec *ts, uint64_t ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    const uint64_t add_ns = ms * 1000000ull;
    const uint64_t nsec = (uint64_t)ts->tv_nsec + add_ns;
    ts->tv_sec += (time_t)(nsec / 1000000000ull);
    ts->tv_nsec = (long)(nsec % 1000000000ull);
}

/* ---- nvmtl_native_event ----------------------------------------------------------------------------------------- */

int nvmtl_native_event_init(nvmtl_native_event *e)
{
    if (!e) return -1;
    memset(e, 0, sizeof *e);
    if (pthread_mutex_init(&e->lock, NULL) != 0) return -1;
    if (pthread_cond_init(&e->cond, NULL) != 0) {
        pthread_mutex_destroy(&e->lock);
        return -1;
    }
    e->value = 0;
    e->initialized = 1;
    return 0;
}

void nvmtl_native_event_destroy(nvmtl_native_event *e)
{
    if (!e) return;
    if (e->initialized) {
        pthread_cond_destroy(&e->cond);
        pthread_mutex_destroy(&e->lock);
    }
    memset(e, 0, sizeof *e);
}

void nvmtl_native_event_signal(nvmtl_native_event *e, uint64_t value)
{
    if (!e || !e->initialized) return;
    pthread_mutex_lock(&e->lock);
    if (value > e->value) e->value = value;
    pthread_cond_broadcast(&e->cond);
    pthread_mutex_unlock(&e->lock);
}

int nvmtl_native_event_wait(nvmtl_native_event *e, uint64_t wanted, uint64_t timeout_ns)
{
    if (!e || !e->initialized) return -1;
    pthread_mutex_lock(&e->lock);
    if (timeout_ns == 0) {
        const int ok = e->value >= wanted;
        pthread_mutex_unlock(&e->lock);
        return ok ? 1 : 0;
    }
    struct timespec deadline;
    const int forever = (timeout_ns == NVMTL_NATIVE_ASYNC_WAIT_FOREVER);
    if (!forever) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        const uint64_t add_ns = timeout_ns;
        const uint64_t nsec = (uint64_t)deadline.tv_nsec + (add_ns % 1000000000ull);
        deadline.tv_sec += (time_t)(add_ns / 1000000000ull) + (time_t)(nsec / 1000000000ull);
        deadline.tv_nsec = (long)(nsec % 1000000000ull);
    }
    while (e->value < wanted) {
        const int rc = forever ? pthread_cond_wait(&e->cond, &e->lock)
                               : pthread_cond_timedwait(&e->cond, &e->lock, &deadline);
        if (!forever && rc == ETIMEDOUT) break;
    }
    const int ok = e->value >= wanted;
    pthread_mutex_unlock(&e->lock);
    return ok ? 1 : 0;
}

uint64_t nvmtl_native_event_value(nvmtl_native_event *e)
{
    if (!e || !e->initialized) return 0;
    pthread_mutex_lock(&e->lock);
    const uint64_t v = e->value;
    pthread_mutex_unlock(&e->lock);
    return v;
}

/* ---- runtime structures ---------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t id;
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;
    void    *host;
    int      owned;
    int      live;
} async_arena_entry;

typedef struct {
    uint64_t va;
    uint64_t size;
} async_poison_entry;

typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;
    void    *cpu;
} async_pool_bo;

typedef struct {
    async_pool_bo bo[NVMTL_NATIVE_POOL_BUCKETS][NVMTL_NATIVE_POOL_MAX_BOS];
    uint32_t      n[NVMTL_NATIVE_POOL_BUCKETS];
} async_pool;

typedef struct {
    int         is_native_backed;
    int         input;
    int         output;
    const void *host;
    size_t      host_size;
    uint32_t    handle;
    uint64_t    gpu_va;
    uint64_t    bo_size;
    void       *cpu;
    int         pooled;
    uint64_t    arena_id;
    uint32_t    arena_slot;
} async_binding;

typedef struct {
    int      in_use;
    int      submitted;
    int      submit_failed;
    nvmtl_pm4_status status;
    uint64_t seqno;
    uint64_t submit_ns;
    uint64_t enqueue_ns;

    /* Persistent slot-owned BOs. */
    uint32_t ib_handle;
    uint64_t ib_gpu_va;
    uint32_t *ib_cpu;
    size_t   ib_capacity_dwords;
    uint64_t ib_arena_id;

    uint32_t table_handle;
    uint64_t table_gpu_va;
    uint32_t *table_cpu;
    uint64_t table_size;
    uint64_t table_arena_id;

    /* Stage 3 Phase 5C: persistent slot-owned AIR BOs (allocated lazily, reused while the slot lives).
     * air_arg_* holds one 1024-byte padded argument table per AIR dispatch index; scratch_* holds the GFX11
     * compute scratch allocation for AIR dispatches that declare scratch_bytes_per_wave. */
    uint32_t air_arg_handle;
    uint64_t air_arg_gpu_va;
    uint8_t *air_arg_cpu;
    uint64_t air_arg_size;
    uint64_t air_arg_arena_id;

    uint32_t scratch_handle;
    uint64_t scratch_gpu_va;
    uint64_t scratch_size;
    uint64_t scratch_arena_id;

    /* Per-submission bindings, acquired on submit and released after completion. */
    async_binding bindings[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_bindings;
    /* Staged bindings only: the zero-copy fast path skips both loops entirely when these are zero. */
    uint32_t staged_in[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_staged_in;
    uint32_t staged_out[NVMTL_NATIVE_ASYNC_MAX_BINDINGS];
    uint32_t n_staged_out;

    nvmtl_native_event *wait_event;
    uint64_t wait_value;
    nvmtl_native_event *signal_event;
    uint64_t signal_value;
    nvmtl_native_async_complete_fn on_complete;
    void *user;
    size_t ib_dwords;
    nvmtl_pm4_ip_type ip;    /* Item 166: submit IP (COMPUTE default, GFX for native render raw IB) */
} async_slot;

typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;
    uint64_t arena_id;
    /* Wave 14E (Item 259): exact ISA identity for content-addressed dedup. `isa_copy` is an owned copy of the
     * registered bytes so a later registration can be matched with hash + length + memcmp regardless of the BO's
     * CPU mapping lifetime. */
    uint32_t *isa_copy;
    uint32_t  isa_dwords;
    uint64_t  isa_hash;
    /* Wave 16 W16-NM2: LRU timestamp and registration submit-epoch for safe idle eviction. */
    uint64_t  last_use;
    uint64_t  epoch;
} async_shader;

struct nvmtl_native_async {
    pthread_mutex_t lock;
    pthread_mutex_t retire_lock;
    pthread_cond_t  cond_work;
    pthread_cond_t  cond_progress;
    pthread_t       thread;
    int             thread_started;
    int             opened;
    int             closing;

    nvmtl_pm4_transport        t;
    nvmtl_native_async_maps    maps;
    uint32_t                   ctx_id;
    uint64_t                   timeout_ns;

    uint64_t low_first, low_last;
    uint64_t high_first, high_last;
    int      have_low, have_high;

    async_slot slots[NVMTL_NATIVE_ASYNC_DEPTH];
    uint32_t   head;
    uint32_t   count;
    uint32_t   n_submitted;

    async_arena_entry *arena;
    uint32_t           arena_n;
    uint32_t           arena_cap;
    uint64_t           next_arena_id;

    async_poison_entry *poison;
    uint32_t            poison_n;
    uint32_t            poison_cap;
    uint64_t            poison_min, poison_max;   /* fast reject bounds: no hit outside [min, max) */
    uint32_t            poison_hint;              /* last matched/added entry for repeated shared buffers */

    async_pool pool;
    async_shader shaders[NVMTL_NATIVE_ASYNC_MAX_SHADERS];
    uint32_t     n_shaders;
    uint64_t     shader_use_seq;   /* Wave 16: monotonic LRU clock */
    uint64_t     submit_epoch;     /* Wave 16: bumped on every enqueued IB; only older shaders are evictable */

    nvmtl_native_async_stats stats;
};

/* ---- arena and poison ------------------------------------------------------------------------------------------ */

static int async_range_ok(const nvmtl_native_async *rt, uint64_t va, uint64_t size)
{
    if (!va || !size) return 0;
    if (va + size - 1u < va) return 0;
    if (rt->have_low && va >= rt->low_first && va + size - 1u <= rt->low_last) return 1;
    if (rt->have_high && va >= rt->high_first && va + size - 1u <= rt->high_last) return 1;
    return (!rt->have_low && !rt->have_high);
}

static int async_arena_add(nvmtl_native_async *rt, uint32_t handle, uint64_t gpu_va, uint64_t size,
                           void *host, int owned, uint64_t *out_id, uint32_t *out_slot)
{
    if (!rt || !gpu_va || !size) return 0;
    if (!async_range_ok(rt, gpu_va, size)) return 0;
    uint32_t slot = rt->arena_n;
    for (uint32_t i = 0; i < rt->arena_n; i++) {
        if (!rt->arena[i].live) { slot = i; break; }
    }
    if (slot == rt->arena_n) {
        if (rt->arena_n == rt->arena_cap) {
            const uint32_t cap = rt->arena_cap ? rt->arena_cap * 2u : 64u;
            async_arena_entry *grown = (async_arena_entry *)realloc(rt->arena, (size_t)cap * sizeof *grown);
            if (!grown) return 0;
            rt->arena = grown;
            rt->arena_cap = cap;
        }
        rt->arena_n++;
    }
    async_arena_entry *e = &rt->arena[slot];
    memset(e, 0, sizeof *e);
    e->id = ++rt->next_arena_id;
    if (!e->id) e->id = ++rt->next_arena_id;
    e->handle = handle;
    e->gpu_va = gpu_va;
    e->size = size;
    e->host = host;
    e->owned = owned ? 1 : 0;
    e->live = 1;
    if (out_id) *out_id = e->id;
    if (out_slot) *out_slot = slot;
    return 1;
}

static void async_arena_remove(nvmtl_native_async *rt, uint64_t id)
{
    if (!rt || !id) return;
    for (uint32_t i = 0; i < rt->arena_n; i++) {
        if (rt->arena[i].live && rt->arena[i].id == id) {
            rt->arena[i].live = 0;
            return;
        }
    }
}

/* O(1) release for a binding that kept the slot async_arena_add handed back. The id check makes a stale slot
 * index harmless if the entry was already reused. */
static void async_arena_remove_slot(nvmtl_native_async *rt, uint32_t slot, uint64_t id)
{
    if (!rt || !id || slot >= rt->arena_n) return;
    if (rt->arena[slot].live && rt->arena[slot].id == id) rt->arena[slot].live = 0;
}

static int async_arena_owner(const nvmtl_native_async *rt, uint64_t va)
{
    if (!rt || !va) return 0;
    for (uint32_t i = 0; i < rt->arena_n; i++) {
        const async_arena_entry *e = &rt->arena[i];
        if (!e->live) continue;
        if (va >= e->gpu_va && va < e->gpu_va + e->size) return 1;
    }
    return 0;
}

static int async_poison_add(nvmtl_native_async *rt, uint64_t va, uint64_t size)
{
    if (!rt || !va || !size) return 1;
    if (rt->poison_hint < rt->poison_n && rt->poison[rt->poison_hint].va == va) {
        if (size > rt->poison[rt->poison_hint].size) {
            rt->poison[rt->poison_hint].size = size;
            const uint64_t hi = va + size;
            if (hi > va && hi > rt->poison_max) rt->poison_max = hi;
        }
        return 1;
    }
    for (uint32_t i = 0; i < rt->poison_n; i++) {
        if (rt->poison[i].va == va) {
            rt->poison_hint = i;
            if (size > rt->poison[i].size) {
                rt->poison[i].size = size;
                const uint64_t hi = va + size;
                if (hi > va && hi > rt->poison_max) rt->poison_max = hi;
            }
            return 1;
        }
    }
    if (rt->poison_n == rt->poison_cap) {
        const uint32_t cap = rt->poison_cap ? rt->poison_cap * 2u : 64u;
        async_poison_entry *grown = (async_poison_entry *)realloc(rt->poison, (size_t)cap * sizeof *grown);
        if (!grown) return 0;
        rt->poison = grown;
        rt->poison_cap = cap;
    }
    rt->poison[rt->poison_n].va = va;
    rt->poison[rt->poison_n].size = size;
    rt->poison_hint = rt->poison_n;
    if (rt->poison_n == 0 || va < rt->poison_min) rt->poison_min = va;
    const uint64_t hi = va + size;
    if (rt->poison_n == 0 || (hi > va && hi > rt->poison_max)) rt->poison_max = hi > va ? hi : va;
    rt->poison_n++;
    return 1;
}

static int async_poison_hits(const nvmtl_native_async *rt, uint64_t va)
{
    if (!rt || !rt->poison_n) return 0;
    /* Most IB dwords are small register values or indices. The bounds check rejects them without touching the
     * table, which is the common case during the whole-IB scan. */
    if (va < rt->poison_min || va >= rt->poison_max) return 0;
    const uint32_t hint = rt->poison_hint;
    if (hint < rt->poison_n) {
        const uint64_t lo = rt->poison[hint].va;
        const uint64_t hi = lo + rt->poison[hint].size;
        if (hi >= lo && va >= lo && va < hi) return 1;
    }
    for (uint32_t i = 0; i < rt->poison_n; i++) {
        if (i == hint) continue;
        const uint64_t lo = rt->poison[i].va;
        const uint64_t hi = lo + rt->poison[i].size;
        if (hi < lo) continue;
        if (va >= lo && va < hi) return 1;
    }
    return 0;
}

static int async_ib_scan_poison(const nvmtl_native_async *rt, const uint32_t *ib, size_t dwords,
                                size_t *bad_at)
{
    if (bad_at) *bad_at = dwords;
    if (!rt || !ib || !rt->poison_n) return 0;
    for (size_t i = 0; i < dwords; i++) {
        if (async_poison_hits(rt, (uint64_t)ib[i])) { if (bad_at) *bad_at = i; return 1; }
        if (i + 1u < dwords) {
            const uint64_t wide = (uint64_t)ib[i] | ((uint64_t)ib[i + 1u] << 32);
            if (async_poison_hits(rt, wide)) { if (bad_at) *bad_at = i; return 1; }
        }
    }
    return 0;
}

/* ---- BO allocation and the reuse pool -------------------------------------------------------------------------- */

static int async_bo_alloc(nvmtl_native_async *rt, uint64_t size, uint32_t align, int high,
                          uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    if (!rt || !handle || !gpu_va || !out_size || !size) return 0;
    int ok = 0;
    if (rt->maps.bo_alloc_window) {
        ok = rt->maps.bo_alloc_window(rt->maps.ctx, size, align, 0, high, handle, gpu_va, out_size);
    } else if (!high) {
        ok = rt->t.bo_alloc(rt->t.ctx, size, align, 0, handle, gpu_va, out_size);
    }
    if (!ok) return 0;
    if (!*handle || !*gpu_va || !*out_size) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, *handle);
        return 0;
    }
    if (high && rt->have_high && !(*gpu_va >= rt->high_first && *gpu_va + *out_size - 1u <= rt->high_last)) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, *handle);
        return 0;
    }
    rt->stats.bo_allocs++;
    return 1;
}

static int async_pool_acquire(nvmtl_native_async *rt, uint64_t size, uint32_t *handle, uint64_t *gpu_va,
                              uint64_t *out_size, void **cpu)
{
    if (!rt || !size) return -1;
    const uint32_t bucket = nvmtl_native_pool_bucket(size);
    if (bucket < NVMTL_NATIVE_POOL_BUCKETS && rt->pool.n[bucket]) {
        const async_pool_bo *b = &rt->pool.bo[bucket][rt->pool.n[bucket] - 1u];
        rt->pool.n[bucket]--;
        *handle = b->handle;
        *gpu_va = b->gpu_va;
        *out_size = b->size;
        *cpu = b->cpu;
        rt->stats.bo_pool_hits++;
        return 0;
    }
    const uint64_t want = (bucket < NVMTL_NATIVE_POOL_BUCKETS)
        ? nvmtl_native_pool_bucket_bytes(bucket) : size;
    uint32_t h = 0;
    uint64_t va = 0, got = 0;
    if (!async_bo_alloc(rt, want, 256u, 0, &h, &va, &got)) return -1;
    void *m = rt->maps.bo_cpu_map ? rt->maps.bo_cpu_map(rt->maps.ctx, h) : NULL;
    if (!m) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        return -1;
    }
    *handle = h;
    *gpu_va = va;
    *out_size = got;
    *cpu = m;
    return 0;
}

static void async_pool_release(nvmtl_native_async *rt, uint32_t handle, uint64_t gpu_va, uint64_t size,
                               void *cpu)
{
    if (!rt || !handle) return;
    const uint32_t bucket = nvmtl_native_pool_bucket(size);
    if (bucket < NVMTL_NATIVE_POOL_BUCKETS && rt->pool.n[bucket] < NVMTL_NATIVE_POOL_MAX_BOS) {
        async_pool_bo *b = &rt->pool.bo[bucket][rt->pool.n[bucket]++];
        b->handle = handle;
        b->gpu_va = gpu_va;
        b->size = size;
        b->cpu = cpu;
        return;
    }
    if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, handle);
    rt->stats.bo_frees++;
}

static void async_pool_drain(nvmtl_native_async *rt)
{
    if (!rt) return;
    for (uint32_t b = 0; b < NVMTL_NATIVE_POOL_BUCKETS; b++) {
        for (uint32_t i = 0; i < rt->pool.n[b]; i++) {
            if (rt->pool.bo[b][i].handle) {
                if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, rt->pool.bo[b][i].handle);
                rt->stats.bo_frees++;
            }
        }
        rt->pool.n[b] = 0;
    }
}

/* ---- slot helpers ---------------------------------------------------------------------------------------------- */

static void async_slot_reset_transient(async_slot *s)
{
    if (!s) return;
    s->submitted = 0;
    s->submit_failed = 0;
    s->status = NVMTL_PM4_OK;
    s->seqno = 0;
    s->submit_ns = 0;
    s->enqueue_ns = 0;
    for (uint32_t i = 0; i < s->n_bindings; i++) memset(&s->bindings[i], 0, sizeof s->bindings[i]);
    s->n_bindings = 0;
    s->n_staged_in = 0;
    s->n_staged_out = 0;
    s->wait_event = NULL;
    s->wait_value = 0;
    s->signal_event = NULL;
    s->signal_value = 0;
    s->on_complete = NULL;
    s->user = NULL;
    s->ib_dwords = 0;
    s->ip = NVMTL_PM4_IP_COMPUTE;
}

static int async_slot_ensure_table(nvmtl_native_async *rt, async_slot *s)
{
    if (!rt || !s) return 0;
    if (s->table_handle) return 1;
    if (!rt->have_high) return 0;
    const uint64_t want = (uint64_t)NVMTL_NATIVE_ASYNC_TABLE_SLOTS * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
    uint32_t h = 0;
    uint64_t va = 0, got = 0;
    if (!async_bo_alloc(rt, want, 4096u, 1, &h, &va, &got)) return 0;
    if ((uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH || got < NVMTL_NATIVE_ASYNC_TABLE_STRIDE) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        return 0;
    }
    void *cpu = rt->maps.bo_cpu_map ? rt->maps.bo_cpu_map(rt->maps.ctx, h) : NULL;
    if (!cpu) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        return 0;
    }
    uint64_t aid = 0;
    if (!async_arena_add(rt, h, va, got, cpu, 1, &aid, NULL)) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        return 0;
    }
    memset(cpu, 0, (size_t)got);
    s->table_handle = h;
    s->table_gpu_va = va;
    s->table_cpu = (uint32_t *)cpu;
    s->table_size = got;
    s->table_arena_id = aid;
    return 1;
}

static void async_slot_drop_air_arg(nvmtl_native_async *rt, async_slot *s)
{
    if (!rt || !s) return;
    if (s->air_arg_handle) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, s->air_arg_handle);
        rt->stats.bo_frees++;
        if (s->air_arg_arena_id) async_arena_remove(rt, s->air_arg_arena_id);
    }
    s->air_arg_handle = 0;
    s->air_arg_gpu_va = 0;
    s->air_arg_cpu = NULL;
    s->air_arg_size = 0;
    s->air_arg_arena_id = 0;
}

static void async_slot_drop_scratch(nvmtl_native_async *rt, async_slot *s)
{
    if (!rt || !s) return;
    if (s->scratch_handle) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, s->scratch_handle);
        rt->stats.bo_frees++;
        if (s->scratch_arena_id) async_arena_remove(rt, s->scratch_arena_id);
    }
    s->scratch_handle = 0;
    s->scratch_gpu_va = 0;
    s->scratch_size = 0;
    s->scratch_arena_id = 0;
}

static int async_slot_ensure_air_arg(nvmtl_native_async *rt, async_slot *s, uint32_t n_dispatches)
{
    if (!rt || !s || !n_dispatches) return 0;
    const uint64_t need = (uint64_t)n_dispatches * (uint64_t)NULLARC_AIR_NIR_ARG_BUFFER_MAX;
    if (need < n_dispatches) return 0;
    if (s->air_arg_handle && s->air_arg_size >= need) return 1;
    async_slot_drop_air_arg(rt, s);
    uint32_t h = 0;
    uint64_t va = 0, got = 0;
    if (!async_bo_alloc(rt, need, 4096u, 0, &h, &va, &got) || got < need) {
        if (h) {
            if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
            rt->stats.bo_frees++;
        }
        return 0;
    }
    void *cpu = rt->maps.bo_cpu_map ? rt->maps.bo_cpu_map(rt->maps.ctx, h) : NULL;
    if (!cpu) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        return 0;
    }
    uint64_t aid = 0;
    if (!async_arena_add(rt, h, va, got, cpu, 1, &aid, NULL)) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        return 0;
    }
    memset(cpu, 0, (size_t)got);
    s->air_arg_handle = h;
    s->air_arg_gpu_va = va;
    s->air_arg_cpu = (uint8_t *)cpu;
    s->air_arg_size = got;
    s->air_arg_arena_id = aid;
    return 1;
}

static int async_slot_ensure_scratch(nvmtl_native_async *rt, async_slot *s, uint64_t need)
{
    if (!rt || !s || !need) return 0;
    if (s->scratch_handle && s->scratch_size >= need) return 1;
    async_slot_drop_scratch(rt, s);
    uint32_t h = 0;
    uint64_t va = 0, got = 0;
    if (!async_bo_alloc(rt, need, NVMTL_GFX11_SCRATCH_ALIGN, 0, &h, &va, &got) || got < need ||
        (va & (NVMTL_GFX11_SCRATCH_ALIGN - 1u)) != 0u) {
        if (h) {
            if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
            rt->stats.bo_frees++;
        }
        return 0;
    }
    void *cpu = rt->maps.bo_cpu_map ? rt->maps.bo_cpu_map(rt->maps.ctx, h) : NULL;
    uint64_t aid = 0;
    if (!async_arena_add(rt, h, va, got, cpu, 1, &aid, NULL)) {
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        return 0;
    }
    s->scratch_handle = h;
    s->scratch_gpu_va = va;
    s->scratch_size = got;
    s->scratch_arena_id = aid;
    return 1;
}

/* Required linear backing bytes for one AIR texture slot (row_pitch * height * layers); 0 when the slot's
 * kind/dimensions/layer count are invalid or overflow. Samplers return 0. */
static uint64_t async_air_tex_required_bytes(const nvmtl_native_async_air_tex_slot *ts)
{
    if (!ts) return 0;
    uint32_t layers;
    if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D) {
        if (ts->tex_array_len != 0u) return 0;
        layers = 1u;
    } else if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) {
        if (ts->tex_array_len == 0u || ts->tex_array_len > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) return 0;
        layers = ts->tex_array_len;
    } else {
        return 0;
    }
    if (!ts->tex_width || ts->tex_width > NVMTL_GFX11_TEX_MAX_DIM ||
        !ts->tex_height || ts->tex_height > NVMTL_GFX11_TEX_MAX_DIM ||
        ts->tex_row_pitch == 0u || (ts->tex_row_pitch % NVMTL_GFX11_TEX_PITCH_ALIGN) != 0u)
        return 0;
    const uint64_t slice = (uint64_t)ts->tex_row_pitch * (uint64_t)ts->tex_height;
    if (!slice || slice > UINT64_MAX / layers) return 0;
    return slice * (uint64_t)layers;
}

static int async_air_tex_desc_valid(const nvmtl_native_async_air_tex_slot *ts, uint64_t gpu_va,
                                    uint64_t size_bytes)
{
    if (!ts) return 0;
    if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D) {
        if (ts->access_write > 1u || ts->tex_array_len != 0u) return 0;
        nvmtl_gfx11_tex2d_linear_desc td;
        memset(&td, 0, sizeof td);
        td.gpu_va = gpu_va;
        td.size_bytes = size_bytes;
        td.format = ts->tex_format;
        td.width = ts->tex_width;
        td.height = ts->tex_height;
        td.row_pitch_bytes = ts->tex_row_pitch;
        uint32_t out[NVMTL_GFX11_TEX_DESC_DWORDS];
        return nvmtl_pm4_write_gfx11_tex2d_linear(&td, out) == NVMTL_PM4_OK;
    }
    if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) {
        if (ts->access_write > 1u) return 0;
        nvmtl_gfx11_tex2d_array_linear_desc td;
        memset(&td, 0, sizeof td);
        td.gpu_va = gpu_va;
        td.size_bytes = size_bytes;
        td.format = ts->tex_format;
        td.width = ts->tex_width;
        td.height = ts->tex_height;
        td.array_len = ts->tex_array_len;
        td.row_pitch_bytes = ts->tex_row_pitch;
        uint32_t out[NVMTL_GFX11_TEX_DESC_DWORDS];
        return nvmtl_pm4_write_gfx11_tex2d_array_linear(&td, out) == NVMTL_PM4_OK;
    }
    if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER) {
        if (ts->access_write != 0u) return 0;
        uint32_t out[NVMTL_GFX11_SAMP_DESC_DWORDS];
        return nvmtl_pm4_write_gfx11_sampler(&ts->sampler, out) == NVMTL_PM4_OK;
    }
    return 0;
}

/* Validate one AIR layout against the bounded runtime contract. Mirrors the loader's compiled-layout rules so
 * a synthetic caller cannot hand the encoder an overlapping/holey/out-of-range slot list. */
static nvmtl_pm4_status async_air_layout_validate(const nvmtl_native_async_air_layout *l, uint32_t n_buffers)
{
    if (!l) return NVMTL_PM4_ERR_ARG;
    if (l->n_buffers > NULLARC_AIR_NIR_MAX_BUFFERS || l->n_scalars > NULLARC_AIR_NIR_MAX_SCALARS ||
        l->n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS || l->has_textures > 1u)
        return NVMTL_PM4_ERR_STATE;
    if (l->n_buffers > n_buffers) return NVMTL_PM4_ERR_STATE;
    const uint32_t desc_slots = l->has_textures ? 1u : 0u;
    if (l->n_arg_slots != l->n_buffers + l->n_scalars + desc_slots) return NVMTL_PM4_ERR_STATE;
    for (uint32_t k = 0; k < l->n_buffers; k++)
        if (l->buffer_index[k] >= n_buffers) return NVMTL_PM4_ERR_STATE;

    /* Opt-in AIR 2D texture/sampler descriptor-table metadata: either absent (all-zero) or a complete,
     * 32-byte-aligned, non-overlapping table whose T#/S# encodings validate fail-closed. */
    if (!l->has_textures) {
        if (l->n_tex_slots != 0u || l->desc_table_bytes != 0u || l->n_textures != 0u ||
            l->n_samplers != 0u)
            return NVMTL_PM4_ERR_STATE;
    } else {
        if (l->n_tex_slots == 0u || l->n_tex_slots > NVMTL_NATIVE_ASYNC_AIR_MAX_TEX_SLOTS ||
            l->n_textures > l->n_tex_slots || l->n_samplers > l->n_tex_slots ||
            l->n_textures + l->n_samplers != l->n_tex_slots ||
            l->desc_table_bytes == 0u ||
            l->desc_table_bytes > NVMTL_NATIVE_ASYNC_TABLE_STRIDE ||
            (l->desc_table_bytes & 31u) != 0u ||
            l->desc_table_bytes != l->n_tex_slots * 32u)
            return NVMTL_PM4_ERR_STATE;
        uint32_t units = 0u, seen_t = 0u, seen_s = 0u;
        for (uint32_t k = 0; k < l->n_tex_slots; k++) {
            const nvmtl_native_async_air_tex_slot *ts = &l->tex_slots[k];
            if ((ts->table_byte_off & 31u) != 0u || ts->table_byte_off + 32u > l->desc_table_bytes)
                return NVMTL_PM4_ERR_STATE;
            const uint32_t u = ts->table_byte_off >> 5;
            if (u >= 32u || (units & (1u << u))) return NVMTL_PM4_ERR_STATE;
            units |= 1u << u;
            if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D ||
                ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) {
                seen_t++;
                if (ts->buffer_index >= n_buffers) return NVMTL_PM4_ERR_STATE;
                const uint64_t bytes = async_air_tex_required_bytes(ts);
                if (!bytes || !async_air_tex_desc_valid(ts, 0x1000ull, bytes))
                    return NVMTL_PM4_ERR_STATE;
            } else if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER) {
                seen_s++;
                if (!async_air_tex_desc_valid(ts, 0u, 0u)) return NVMTL_PM4_ERR_STATE;
            } else {
                return NVMTL_PM4_ERR_STATE;
            }
        }
        if (seen_t != l->n_textures || seen_s != l->n_samplers) return NVMTL_PM4_ERR_STATE;
    }

    uint64_t seen_b = 0, seen_s = 0;
    uint32_t seen_desc = 0;
    if (l->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT) {
        if (l->user_sgpr_count == 0u || l->user_sgpr_count > NVMTL_PM4_MAX_USER_DATA ||
            l->user_sgpr_count != l->n_buffers * 2u + l->n_scalars + desc_slots * 2u ||
            l->arg_buffer_bytes != 0u)
            return NVMTL_PM4_ERR_STATE;
        uint32_t mask = 0;
        for (uint32_t i = 0; i < l->n_arg_slots; i++) {
            const nullarc_air_nir_arg_slot *s = &l->slots[i];
            uint32_t want;
            if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                want = 2u;
                if (s->index >= l->n_buffers || (seen_b & (1ull << s->index))) return NVMTL_PM4_ERR_STATE;
                seen_b |= 1ull << s->index;
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
                want = 1u;
                if (s->index >= l->n_scalars || (seen_s & (1ull << s->index))) return NVMTL_PM4_ERR_STATE;
                seen_s |= 1ull << s->index;
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                want = 2u;
                if (!l->has_textures || s->index != 0u || seen_desc ||
                    l->desc_table_sgpr_offset != s->offset)
                    return NVMTL_PM4_ERR_STATE;
                seen_desc = 1u;
            } else {
                return NVMTL_PM4_ERR_STATE;
            }
            if (s->size != want || s->offset + s->size > l->user_sgpr_count) return NVMTL_PM4_ERR_STATE;
            for (uint32_t w = 0; w < s->size; w++) {
                if (mask & (1u << (s->offset + w))) return NVMTL_PM4_ERR_STATE;
                mask |= 1u << (s->offset + w);
            }
        }
        const uint32_t full = (1u << l->user_sgpr_count) - 1u;
        const uint64_t all_b = l->n_buffers ? ((1ull << l->n_buffers) - 1ull) : 0ull;
        const uint64_t all_s = l->n_scalars ? ((1ull << l->n_scalars) - 1ull) : 0ull;
        if (mask != full || seen_b != all_b || seen_s != all_s || seen_desc != desc_slots)
            return NVMTL_PM4_ERR_STATE;
    } else if (l->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
        if (l->user_sgpr_count != 2u + desc_slots * 2u || l->arg_buffer_bytes == 0u ||
            l->arg_buffer_bytes > NULLARC_AIR_NIR_ARG_BUFFER_MAX ||
            (l->arg_buffer_bytes & (NULLARC_AIR_NIR_ARG_BUFFER_ALIGN - 1u)) != 0u)
            return NVMTL_PM4_ERR_STATE;
        for (uint32_t i = 0; i < l->n_arg_slots; i++) {
            const nullarc_air_nir_arg_slot *s = &l->slots[i];
            uint32_t want;
            if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                want = 8u;
                if (s->index >= l->n_buffers || (seen_b & (1ull << s->index))) return NVMTL_PM4_ERR_STATE;
                seen_b |= 1ull << s->index;
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
                want = 4u;
                if (s->index >= l->n_scalars || (seen_s & (1ull << s->index))) return NVMTL_PM4_ERR_STATE;
                seen_s |= 1ull << s->index;
            } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                if (!l->has_textures || s->index != 0u || s->offset != 2u || s->size != 2u ||
                    seen_desc || l->desc_table_sgpr_offset != 2u)
                    return NVMTL_PM4_ERR_STATE;
                seen_desc = 1u;
                continue;
            } else {
                return NVMTL_PM4_ERR_STATE;
            }
            if (s->size != want || (s->offset & (want - 1u)) != 0u ||
                s->offset + s->size > l->arg_buffer_bytes)
                return NVMTL_PM4_ERR_STATE;
        }
        const uint64_t all_b = l->n_buffers ? ((1ull << l->n_buffers) - 1ull) : 0ull;
        const uint64_t all_s = l->n_scalars ? ((1ull << l->n_scalars) - 1ull) : 0ull;
        if (seen_b != all_b || seen_s != all_s || seen_desc != desc_slots) return NVMTL_PM4_ERR_STATE;
    } else {
        return NVMTL_PM4_ERR_STATE;
    }

    if (l->scratch_bytes_per_wave == 0u) {
        if (l->scratch_size != 0u) return NVMTL_PM4_ERR_SCRATCH;
    } else {
        if ((l->scratch_bytes_per_wave % NVMTL_GFX11_SCRATCH_GRANULE) != 0u || l->scratch_size == 0u)
            return NVMTL_PM4_ERR_SCRATCH;
        uint32_t tmpring = 0;
        if (nvmtl_pm4_gfx11_tmpring(l->scratch_bytes_per_wave, l->scratch_size, &tmpring, NULL) != NVMTL_PM4_OK)
            return NVMTL_PM4_ERR_SCRATCH;
    }
    return NVMTL_PM4_OK;
}

static void async_slot_release_bindings(nvmtl_native_async *rt, async_slot *s)
{
    if (!rt || !s) return;
    for (uint32_t i = 0; i < s->n_bindings; i++) {
        async_binding *b = &s->bindings[i];
        if (b->arena_id) async_arena_remove_slot(rt, b->arena_slot, b->arena_id);
        if (b->pooled && b->handle) async_pool_release(rt, b->handle, b->gpu_va, b->bo_size, b->cpu);
        memset(b, 0, sizeof *b);
    }
    s->n_bindings = 0;
    s->n_staged_in = 0;
    s->n_staged_out = 0;
}

static void async_fill_uav_desc(const nvmtl_native_async_set0_entry *src,
                                uint64_t gpu_va, uint64_t size_bytes,
                                nvmtl_gfx11_uav_tex_desc *out)
{
    memset(out, 0, sizeof *out);
    out->gpu_va = gpu_va;
    out->size_bytes = size_bytes;
    out->tex_type = (src->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY)
        ? NVMTL_GFX11_TEX_TYPE_2D_ARRAY : NVMTL_GFX11_TEX_TYPE_2D;
    out->format = src->tex_format;
    out->width = src->tex_width;
    out->height = src->tex_height;
    out->array_len = (src->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY) ? src->tex_array_len : 0u;
    out->row_pitch_bytes = src->tex_row_pitch;
    out->slice_stride_bytes = src->tex_slice_stride;
    out->sample_count = src->tex_sample_count ? src->tex_sample_count : 1u;
    out->mip_levels = src->tex_mip_levels ? src->tex_mip_levels : 1u;
    out->writable = src->uav_writable ? 1 : 0;
}

static int async_dispatch_has_p3_uav(const nvmtl_native_async_dispatch *ad)
{
    if (!ad) return 0;
    if (ad->p3_uav_store) return 1;
    if (ad->air && ad->air_layout.has_textures) {
        for (uint32_t k = 0; k < ad->air_layout.n_tex_slots && k < NVMTL_NATIVE_ASYNC_AIR_MAX_TEX_SLOTS; k++) {
            const nvmtl_native_async_air_tex_slot *ts = &ad->air_layout.tex_slots[k];
            if ((ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D ||
                 ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) &&
                ts->access_write != 0u)
                return 1;
        }
    }
    if (ad->set0_mixed) {
        for (uint32_t k = 0; k < ad->n_set0_entries && k < NVMTL_SET0_MIXED_MAX_ENTRIES; k++) {
            const nvmtl_native_async_set0_entry *e = &ad->set0_entries[k];
            if (e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY ||
                (e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE && e->p3_uav_strict))
                return 1;
        }
    }
    return 0;
}

/* Emit exact 10-dword GFX11 post-UAV-store coherency flush (CS_PARTIAL_FLUSH + ACQUIRE_MEM 0xC381)
 * directly into an open batch command stream before nvmtl_pm4_batch_end(). */
static nvmtl_pm4_status async_emit_uav_coherency(nvmtl_pm4_cmd *cmd)
{
    if (!cmd || !cmd->buf) return NVMTL_PM4_ERR_ARG;
    if (cmd->overflow) return NVMTL_PM4_ERR_OVERFLOW;
    const uint32_t need = NVMTL_EVENT_WRITE_DWORDS + NVMTL_ACQUIRE_MEM_DWORDS;
    if (cmd->count_dwords > cmd->capacity_dwords ||
        cmd->capacity_dwords - cmd->count_dwords < need)
        return NVMTL_PM4_ERR_OVERFLOW;
    uint32_t *p = cmd->buf + cmd->count_dwords;
    p[0] = NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH;
    p[1] = NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH;
    p[2] = NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_ACQUIRE_MEM, 7); /* 0xC0065800 */
    p[3] = 0u;
    p[4] = 0xFFFFFFFFu;
    p[5] = 0x00FFFFFFu;
    p[6] = 0u;
    p[7] = 0u;
    p[8] = 0x0000000Au;
    p[9] = NVMTL_ACQUIRE_GCR_CNTL; /* 0x0000C381: GLI/GLK/GLV/GL1/GL2 inv + GL2 wb */
    cmd->count_dwords += need;
    return NVMTL_PM4_OK;
}

/* Build the nvmtl_pm4_set0_mixed_table for dispatch `i` from the slot's bindings. Returns 0 on a bad entry. */
static int async_build_set0_mixed_table(const nvmtl_native_async *rt, const async_slot *s,
                                        const nvmtl_native_async_dispatch *ad, uint32_t dispatch_index,
                                        nvmtl_pm4_set0_mixed_table *out)
{
    (void)rt;
    if (!s || !ad || !out) return 0;
    if (!ad->set0_mixed || ad->n_set0_entries == 0u || ad->n_set0_entries > NVMTL_SET0_MIXED_MAX_ENTRIES)
        return 0;
    memset(out, 0, sizeof *out);
    out->table_va = s->table_gpu_va + (uint64_t)dispatch_index * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
    out->ptr_sgprs = ad->set0_ptr_sgprs;
    out->n_entries = ad->n_set0_entries;
    out->n_scalars = ad->n_scalars;
    for (uint32_t k = 0; k < ad->n_scalars && k < NVMTL_PM4_MAX_USER_DATA; k++) out->scalars[k] = ad->scalars[k];

    for (uint32_t k = 0; k < ad->n_set0_entries; k++) {
        const nvmtl_native_async_set0_entry *src = &ad->set0_entries[k];
        nvmtl_pm4_set0_mixed_entry *dst = &out->entries[k];
        dst->binding = src->binding;
        dst->kind = src->kind;
        if (src->kind == NVMTL_SET0_DESC_STORAGE_BUFFER) {
            if (src->buffer_index == NVMTL_NATIVE_ASYNC_UNBOUND) {
                dst->bound = 0;
                continue;
            }
            if (src->buffer_index >= s->n_bindings) return 0;
            const async_binding *b = &s->bindings[src->buffer_index];
            dst->bound = 1;
            dst->u.buf.gpu_va = b->gpu_va;
            dst->u.buf.size_bytes = (uint64_t)b->host_size;
            dst->u.buf.stride_bytes = src->stride_bytes ? src->stride_bytes : 4u;
        } else if (src->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE) {
            if (src->buffer_index == NVMTL_NATIVE_ASYNC_UNBOUND) {
                dst->bound = 0;
                continue;
            }
            if (src->buffer_index >= s->n_bindings) return 0;
            const async_binding *b = &s->bindings[src->buffer_index];
            dst->bound = 1;
            dst->u.tex.gpu_va = b->gpu_va;
            dst->u.tex.size_bytes = (uint64_t)b->host_size;
            dst->u.tex.format = src->tex_format;
            dst->u.tex.width = src->tex_width;
            dst->u.tex.height = src->tex_height;
            dst->u.tex.row_pitch_bytes = src->tex_row_pitch;
        } else if (src->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY) {
            if (src->buffer_index == NVMTL_NATIVE_ASYNC_UNBOUND) {
                dst->bound = 0;
                continue;
            }
            if (src->buffer_index >= s->n_bindings) return 0;
            const async_binding *b = &s->bindings[src->buffer_index];
            dst->bound = 1;
            dst->u.tex_array.gpu_va = b->gpu_va;
            dst->u.tex_array.size_bytes = (uint64_t)b->host_size;
            dst->u.tex_array.format = src->tex_format;
            dst->u.tex_array.width = src->tex_width;
            dst->u.tex_array.height = src->tex_height;
            dst->u.tex_array.array_len = src->tex_array_len;
            dst->u.tex_array.row_pitch_bytes = src->tex_row_pitch;
        } else if (src->kind == NVMTL_SET0_DESC_STORAGE_IMAGE) {
            if (src->buffer_index == NVMTL_NATIVE_ASYNC_UNBOUND) {
                dst->bound = 0;
                continue;
            }
            if (src->buffer_index >= s->n_bindings) return 0;
            const async_binding *b = &s->bindings[src->buffer_index];
            dst->bound = 1;
            if (src->p3_uav_strict) {
                /* Strict P3 UAV path: validate writable format/type/alignment/bounds via UAV builder. */
                nvmtl_gfx11_uav_tex_desc ud;
                async_fill_uav_desc(src, b->gpu_va, (uint64_t)b->host_size, &ud);
                uint32_t probe_uav[8];
                if (nvmtl_pm4_write_gfx11_uav_tex_srd(&ud, probe_uav, NULL) != NVMTL_PM4_OK) return 0;
            }
            dst->u.tex.gpu_va = b->gpu_va;
            dst->u.tex.size_bytes = (uint64_t)b->host_size;
            dst->u.tex.format = src->tex_format;
            dst->u.tex.width = src->tex_width;
            dst->u.tex.height = src->tex_height;
            dst->u.tex.row_pitch_bytes = src->tex_row_pitch;
        } else if (src->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY) {
            if (src->buffer_index == NVMTL_NATIVE_ASYNC_UNBOUND) {
                dst->bound = 0;
                continue;
            }
            if (src->buffer_index >= s->n_bindings) return 0;
            const async_binding *b = &s->bindings[src->buffer_index];
            dst->bound = 1;
            async_fill_uav_desc(src, b->gpu_va, (uint64_t)b->host_size, &dst->u.uav);
        } else if (src->kind == NVMTL_SET0_DESC_SAMPLER) {
            dst->bound = 1;
            dst->u.samp = src->sampler;
        } else {
            return 0;
        }
    }
    return 1;
}

static int async_dispatch_has_textures(const nvmtl_native_async_dispatch *ad)
{
    if (!ad) return 0;
    if (ad->air) return ad->air_layout.has_textures ? 1 : 0;
    if (!ad->set0_mixed) return 0;
    for (uint32_t k = 0; k < ad->n_set0_entries && k < NVMTL_SET0_MIXED_MAX_ENTRIES; k++) {
        const nvmtl_set0_desc_kind kind = ad->set0_entries[k].kind;
        if (kind == NVMTL_SET0_DESC_SAMPLED_IMAGE || kind == NVMTL_SET0_DESC_STORAGE_IMAGE ||
            kind == NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY || kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY ||
            kind == NVMTL_SET0_DESC_SAMPLER)
            return 1;
    }
    return 0;
}

/* Build the nvmtl_pm4_set0_table for dispatch `i` from the slot's bindings. Returns 0 on a bad index. */
static int async_build_set0_table(const nvmtl_native_async *rt, const async_slot *s,
                                  const nvmtl_native_async_dispatch *ad, uint32_t dispatch_index,
                                  nvmtl_pm4_set0_table *out)
{
    (void)rt;
    if (!s || !ad || !out) return 0;
    memset(out, 0, sizeof *out);
    out->table_va = s->table_gpu_va + (uint64_t)dispatch_index * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
    out->ptr_sgprs = ad->set0_ptr_sgprs;
    out->n_bindings = ad->n_set0_bindings;
    out->n_scalars = ad->n_scalars;
    for (uint32_t k = 0; k < ad->n_scalars && k < NVMTL_PM4_MAX_USER_DATA; k++) out->scalars[k] = ad->scalars[k];
    for (uint32_t k = 0; k < ad->n_set0_bindings && k < NVMTL_PM4_SET0_MAX_BINDINGS; k++) {
        const uint32_t idx = ad->set0_buffer_index[k];
        if (idx == NVMTL_NATIVE_ASYNC_UNBOUND) continue;
        if (idx >= s->n_bindings) return 0;
        const async_binding *b = &s->bindings[idx];
        out->binding[k].gpu_va = b->gpu_va;
        out->binding[k].size_bytes = (uint64_t)b->host_size;
        out->binding[k].stride_bytes = ad->set0_stride_bytes[k] ? ad->set0_stride_bytes[k] : 4u;
    }
    return 1;
}

/* ---- submission validation (no side effects) ------------------------------------------------------------------- */

static nvmtl_pm4_status async_prevalidate(const nvmtl_native_async_submit_desc *desc,
                                          nvmtl_native_p2_reject *out_p2_reject)
{
    if (out_p2_reject) *out_p2_reject = NVMTL_NATIVE_P2_REJECT_NONE;
    if (!desc || !desc->dispatches || desc->n_dispatches == 0 ||
        desc->n_dispatches > NVMTL_NATIVE_ASYNC_MAX_DISPATCHES)
        return NVMTL_PM4_ERR_ARG;
    if (desc->n_buffers > NVMTL_NATIVE_ASYNC_MAX_BINDINGS) return NVMTL_PM4_ERR_ARG;
    if (desc->n_buffers && !desc->buffers) return NVMTL_PM4_ERR_ARG;

    for (uint32_t i = 0; i < desc->n_buffers; i++) {
        const nvmtl_native_async_buffer *b = &desc->buffers[i];
        if (!b->size) return NVMTL_PM4_ERR_ARG;
        if (b->is_native_backed) {
            if (!b->native_va) return NVMTL_PM4_ERR_ARG;
        } else if ((b->input || b->output) && !b->host) {
            return NVMTL_PM4_ERR_ARG;
        }
    }

    int prior_atomic_shared = 0;
    for (uint32_t i = 0; i < desc->n_dispatches; i++) {
        const nvmtl_native_async_dispatch *ad = &desc->dispatches[i];
        nvmtl_pm4_stage1c_dispatch probe = ad->d;
        memset(probe.user_data, 0, sizeof probe.user_data);

        /* P2 dynamic threadgroup LDS validation & RSRC2.LDS_SIZE patching. */
        if (ad->p2_lds_enable || ad->p2_lds_state.bound_mask != 0u || ad->p2_lds_state.invalid) {
            nvmtl_native_p2_lds_state lds_copy = ad->p2_lds_state;
            const nvmtl_native_p2_reject lr = nvmtl_native_p2_lds_pack(&lds_copy, ad->p2_static_lds_bytes);
            if (lr != NVMTL_NATIVE_P2_REJECT_NONE) {
                if (out_p2_reject) *out_p2_reject = lr;
                return (lr == NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW) ? NVMTL_PM4_ERR_LDS : NVMTL_PM4_ERR_STATE;
            }
            if (nvmtl_native_p2_rsrc2_set_lds(probe.rsrc2, lds_copy.total_lds_bytes, &probe.rsrc2) != 0) {
                if (out_p2_reject) *out_p2_reject = NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW;
                return NVMTL_PM4_ERR_LDS;
            }
        }
        /* P2 atomics gate: reject unsupported ops; shared atomic hazards are resolved by automatic
         * CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381) barrier insertion during IB encoding. */
        if (ad->p2_atomic_op != NVMTL_NATIVE_ATOMIC_NONE) {
            const nvmtl_native_p2_reject ar = nvmtl_native_p2_check_atomic(
                ad->p2_atomic_op, prior_atomic_shared && ad->p2_atomic_shared,
                (i > 0u) && (ad->need_barrier || ad->p2_atomic_shared));
            if (ar != NVMTL_NATIVE_P2_REJECT_NONE) {
                if (out_p2_reject) *out_p2_reject = ar;
                return NVMTL_PM4_ERR_STATE;
            }
            if (ad->p2_atomic_shared) prior_atomic_shared = 1;
        }
        if (ad->air) {
            if (ad->indirect) return NVMTL_PM4_ERR_STATE;
            if (ad->set0_ptr_sgprs || ad->n_set0_bindings || ad->set0_mixed || ad->n_set0_entries ||
                ad->n_bda_buffers || ad->bda_has_scalar || ad->n_scalars)
                return NVMTL_PM4_ERR_STATE;
            if (ad->d.wave_size != 32u) return NVMTL_PM4_ERR_WAVE_SIZE;
            const nvmtl_native_async_air_layout *l = &ad->air_layout;
            const nvmtl_pm4_status ast =
                async_air_layout_validate(l, desc->n_buffers);
            if (ast != NVMTL_PM4_OK) return ast;
            if (l->has_textures) {
                for (uint32_t k = 0; k < l->n_tex_slots; k++) {
                    const nvmtl_native_async_air_tex_slot *ts = &l->tex_slots[k];
                    if (ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D &&
                        ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) continue;
                    if (ts->buffer_index >= desc->n_buffers) return NVMTL_PM4_ERR_STATE;
                    const nvmtl_native_async_buffer *tb = &desc->buffers[ts->buffer_index];
                    const uint64_t need = async_air_tex_required_bytes(ts);
                    if (!tb->size || !need || need > (uint64_t)tb->size ||
                        !async_air_tex_desc_valid(ts, 0x1000ull, (uint64_t)tb->size))
                        return NVMTL_PM4_ERR_STATE;
                }
            }
            probe.n_user_data = l->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT
                ? l->user_sgpr_count : (l->has_textures ? 4u : 2u);
            probe.scratch_bytes_per_wave = ad->air_layout.scratch_bytes_per_wave;
            if (probe.scratch_bytes_per_wave) {
                probe.scratch_va = 0x1000ull;   /* validate-only placeholder: aligned, non-zero */
                probe.scratch_size = ad->air_layout.scratch_size;
            } else {
                probe.scratch_va = 0;
                probe.scratch_size = 0;
            }
            const nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(&probe);
            if (st != NVMTL_PM4_OK) return st;
            continue;
        }
        /* P1: indirect dispatches carry their args in a native-backed zero-copy buffer; resolve it here so the
         * encoder validation checks the real GPU VA, buffer size and offset before any BO is acquired. A staged
         * (non-zero-copy) args buffer has no known VMID B VA yet and is refused fail-closed. */
        probe.indirect = ad->indirect ? 1 : 0;
        if (ad->indirect) {
            if (ad->indirect_buffer_index >= desc->n_buffers) return NVMTL_PM4_ERR_STATE;
            const nvmtl_native_async_buffer *ib = &desc->buffers[ad->indirect_buffer_index];
            if (!ib->is_native_backed || !ib->native_va || !ib->size) return NVMTL_PM4_ERR_STATE;
            probe.indirect_va = ib->native_va;
            probe.indirect_buffer_size = (uint64_t)ib->size;
            probe.indirect_offset = ad->indirect_offset;
            probe.grid[0] = probe.grid[1] = probe.grid[2] = 0;
        } else {
            probe.indirect_va = 0;
            probe.indirect_buffer_size = 0;
            probe.indirect_offset = 0;
        }
        if (ad->set0_ptr_sgprs) {
            if (ad->set0_ptr_sgprs != 1u && ad->set0_ptr_sgprs != 2u) return NVMTL_PM4_ERR_STATE;
            if (ad->n_scalars > NVMTL_PM4_MAX_USER_DATA - ad->set0_ptr_sgprs) return NVMTL_PM4_ERR_STATE;
            if (ad->set0_mixed) {
                if (ad->n_set0_entries == 0u || ad->n_set0_entries > NVMTL_SET0_MIXED_MAX_ENTRIES)
                    return NVMTL_PM4_ERR_STATE;
                nvmtl_set0_layout_binding lb[NVMTL_SET0_MIXED_MAX_ENTRIES];
                for (uint32_t k = 0; k < ad->n_set0_entries; k++) {
                    const nvmtl_native_async_set0_entry *e = &ad->set0_entries[k];
                    lb[k].binding = e->binding;
                    lb[k].kind = e->kind;
                    if (e->kind == NVMTL_SET0_DESC_STORAGE_BUFFER) {
                        if (e->buffer_index != NVMTL_NATIVE_ASYNC_UNBOUND && e->buffer_index >= desc->n_buffers)
                            return NVMTL_PM4_ERR_STATE;
                    } else if (e->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE || e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE) {
                        if (e->buffer_index != NVMTL_NATIVE_ASYNC_UNBOUND) {
                            if (e->buffer_index >= desc->n_buffers) return NVMTL_PM4_ERR_STATE;
                            uint32_t probe_t[8];
                            if (e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE && e->p3_uav_strict) {
                                nvmtl_gfx11_uav_tex_desc ud;
                                async_fill_uav_desc(e, 0x1000ull, (uint64_t)desc->buffers[e->buffer_index].size, &ud);
                                if (nvmtl_pm4_write_gfx11_uav_tex_srd(&ud, probe_t, NULL) != NVMTL_PM4_OK)
                                    return NVMTL_PM4_ERR_STATE;
                            } else {
                                nvmtl_gfx11_tex2d_linear_desc td;
                                td.gpu_va = 0x1000ull; /* placeholder 256B-aligned VA for pre-validation */
                                td.size_bytes = (uint64_t)desc->buffers[e->buffer_index].size;
                                td.format = e->tex_format;
                                td.width = e->tex_width;
                                td.height = e->tex_height;
                                td.row_pitch_bytes = e->tex_row_pitch;
                                if (nvmtl_pm4_write_gfx11_tex2d_linear(&td, probe_t) != NVMTL_PM4_OK)
                                    return NVMTL_PM4_ERR_STATE;
                            }
                        }
                    } else if (e->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY) {
                        if (e->buffer_index != NVMTL_NATIVE_ASYNC_UNBOUND) {
                            if (e->buffer_index >= desc->n_buffers) return NVMTL_PM4_ERR_STATE;
                            uint32_t probe_t[8];
                            nvmtl_gfx11_tex2d_array_linear_desc td;
                            memset(&td, 0, sizeof td);
                            td.gpu_va = 0x1000ull;
                            td.size_bytes = (uint64_t)desc->buffers[e->buffer_index].size;
                            td.format = e->tex_format;
                            td.width = e->tex_width;
                            td.height = e->tex_height;
                            td.array_len = e->tex_array_len;
                            td.row_pitch_bytes = e->tex_row_pitch;
                            if (nvmtl_pm4_write_gfx11_tex2d_array_linear(&td, probe_t) != NVMTL_PM4_OK)
                                return NVMTL_PM4_ERR_STATE;
                        }
                    } else if (e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY) {
                        if (e->buffer_index != NVMTL_NATIVE_ASYNC_UNBOUND) {
                            if (e->buffer_index >= desc->n_buffers) return NVMTL_PM4_ERR_STATE;
                            uint32_t probe_t[8];
                            nvmtl_gfx11_uav_tex_desc ud;
                            async_fill_uav_desc(e, 0x1000ull, (uint64_t)desc->buffers[e->buffer_index].size, &ud);
                            if (nvmtl_pm4_write_gfx11_uav_tex_srd(&ud, probe_t, NULL) != NVMTL_PM4_OK)
                                return NVMTL_PM4_ERR_STATE;
                        }
                    } else if (e->kind == NVMTL_SET0_DESC_SAMPLER) {
                        uint32_t probe_s[4];
                        if (nvmtl_pm4_write_gfx11_sampler(&e->sampler, probe_s) != NVMTL_PM4_OK)
                            return NVMTL_PM4_ERR_STATE;
                    } else {
                        return NVMTL_PM4_ERR_STATE;
                    }
                }
                nvmtl_set0_mixed_layout lay;
                if (nvmtl_gfx11_set0_compute_layout(lb, ad->n_set0_entries, &lay) != NVMTL_PM4_OK ||
                    lay.table_bytes > NVMTL_NATIVE_ASYNC_TABLE_STRIDE)
                    return NVMTL_PM4_ERR_STATE;
            } else {
                if (ad->n_set0_bindings == 0 || ad->n_set0_bindings > NVMTL_PM4_SET0_MAX_BINDINGS)
                    return NVMTL_PM4_ERR_STATE;
                for (uint32_t k = 0; k < ad->n_set0_bindings; k++) {
                    const uint32_t idx = ad->set0_buffer_index[k];
                    if (idx != NVMTL_NATIVE_ASYNC_UNBOUND && idx >= desc->n_buffers) return NVMTL_PM4_ERR_STATE;
                }
            }
            probe.n_user_data = ad->set0_ptr_sgprs + ad->n_scalars;
            const nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(&probe);
            if (st != NVMTL_PM4_OK) return st;
        } else {
            if (ad->n_bda_buffers == 0 || ad->n_bda_buffers > NVMTL_PM4_MAX_USER_DATA / 2u)
                return NVMTL_PM4_ERR_STATE;
            for (uint32_t j = 0; j < ad->n_bda_buffers; j++)
                if (ad->bda_buffer_index[j] >= desc->n_buffers) return NVMTL_PM4_ERR_STATE;
            const uint32_t need = ad->n_bda_buffers * 2u + (ad->bda_has_scalar ? 1u : 0u);
            if (need > NVMTL_PM4_MAX_USER_DATA) return NVMTL_PM4_ERR_STATE;
            probe.n_user_data = need;
            const nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(&probe);
            if (st != NVMTL_PM4_OK) return st;
        }
    }
    return NVMTL_PM4_OK;
}

/* ---- retirement ------------------------------------------------------------------------------------------------ */

/* Retire the oldest submitted slot if it has completed. `wait_timeout_ns` is the slice handed to wait_seq (0 =
 * non-blocking query). Returns 1 when a slot completed, 0 when there is nothing to retire or the fence has not
 * retired yet. Serialized by rt->retire_lock so the background thread and poll/wait never race on the head. */
static int async_retire_one(nvmtl_native_async *rt, uint64_t wait_timeout_ns)
{
    if (!rt) return 0;
    pthread_mutex_lock(&rt->retire_lock);
    pthread_mutex_lock(&rt->lock);
    if (rt->n_submitted == 0) {
        pthread_mutex_unlock(&rt->lock);
        pthread_mutex_unlock(&rt->retire_lock);
        return 0;
    }
    async_slot *s = &rt->slots[rt->head];
    int failed = s->submit_failed;
    nvmtl_pm4_status st = s->status;
    const uint64_t seq = s->seqno;
    const uint64_t submit_ns = s->submit_ns;
    pthread_mutex_unlock(&rt->lock);

    if (!failed && st == NVMTL_PM4_OK && seq) {
        int retired = 0;
        if (!rt->t.wait_seq(rt->t.ctx, seq, wait_timeout_ns, &retired)) {
            st = NVMTL_PM4_ERR_TRANSPORT;
            failed = 1;
        } else if (!retired) {
            if (rt->timeout_ns && submit_ns && mono_ns() - submit_ns > rt->timeout_ns) {
                st = NVMTL_PM4_ERR_TRANSPORT;
                failed = 1;
            } else {
                pthread_mutex_unlock(&rt->retire_lock);
                return 0;
            }
        }
    } else if (!failed) {
        st = NVMTL_PM4_ERR_TRANSPORT;
        failed = 1;
    }

    pthread_mutex_lock(&rt->lock);
    s = &rt->slots[rt->head];
    s->status = failed ? (st != NVMTL_PM4_OK ? st : NVMTL_PM4_ERR_TRANSPORT) : NVMTL_PM4_OK;
    if (s->status == NVMTL_PM4_OK) {
        for (uint32_t k = 0; k < s->n_staged_out; k++) {
            const uint32_t i = s->staged_out[k];
            if (i >= s->n_bindings) continue;
            const async_binding *b = &s->bindings[i];
            if (b->is_native_backed || !b->output || !b->host || !b->cpu) continue;
            const size_t n = b->host_size < b->bo_size ? b->host_size : (size_t)b->bo_size;
            memcpy((void *)b->host, b->cpu, n);
            rt->stats.bytes_staged_out += n;
            rt->stats.staged_copies++;
        }
    }
    nvmtl_native_event *sig_ev = s->signal_event;
    const uint64_t sig_val = s->signal_value;
    nvmtl_native_async_complete_fn cb = s->on_complete;
    void *user = s->user;
    const uint64_t seqno = s->seqno;
    const nvmtl_pm4_status status = s->status;
    const int ok_status = (status == NVMTL_PM4_OK);
    pthread_mutex_unlock(&rt->lock);

    /* Signal the completion event and invoke the callback BEFORE recycling the slot or its BOs. */
    if (ok_status && sig_ev) nvmtl_native_event_signal(sig_ev, sig_val);
    if (cb) {
        tls_in_async_callback++;
        cb(user, seqno, status);
        tls_in_async_callback--;
    }

    pthread_mutex_lock(&rt->lock);
    s = &rt->slots[rt->head];
    async_slot_release_bindings(rt, s);
    s->in_use = 0;
    async_slot_reset_transient(s);
    rt->head = (rt->head + 1u) % NVMTL_NATIVE_ASYNC_DEPTH;
    if (rt->count) rt->count--;
    if (rt->n_submitted) rt->n_submitted--;
    if (status == NVMTL_PM4_OK) rt->stats.completed++;
    else rt->stats.failed++;
    pthread_cond_broadcast(&rt->cond_progress);
    pthread_cond_signal(&rt->cond_work);
    pthread_mutex_unlock(&rt->lock);
    pthread_mutex_unlock(&rt->retire_lock);
    return 1;
}

/* Stage inputs into the acquired BOs. Called immediately before submit_ib so a deferred command buffer waiting on
 * an event re-samples host memory after the event is satisfied (and after the signaling CB's outputs drained). */
static void async_slot_stage_inputs(nvmtl_native_async *rt, async_slot *s)
{
    /* Zero-copy fast path: no staged bindings means no loop and no copy at all. */
    for (uint32_t k = 0; k < s->n_staged_in; k++) {
        const uint32_t i = s->staged_in[k];
        if (i >= s->n_bindings) continue;
        const async_binding *b = &s->bindings[i];
        if (b->is_native_backed || !b->input || !b->host || !b->cpu) continue;
        const size_t n = b->host_size < b->bo_size ? b->host_size : (size_t)b->bo_size;
        memcpy(b->cpu, b->host, n);
        rt->stats.bytes_staged_in += n;
        rt->stats.staged_copies++;
    }
}

/* Submit deferred slots in FIFO order while their wait condition is satisfied. Caller holds rt->lock. */
static int async_submit_pending_locked(nvmtl_native_async *rt)
{
    int progress = 0;
    while (rt->n_submitted < rt->count) {
        async_slot *s = &rt->slots[(rt->head + rt->n_submitted) % NVMTL_NATIVE_ASYNC_DEPTH];
        if (s->wait_event && nvmtl_native_event_value(s->wait_event) < s->wait_value) break;
        async_slot_stage_inputs(rt, s);
        uint64_t seq = 0;
        const int ok = rt->t.submit_ib(rt->t.ctx, rt->ctx_id, s->ib_gpu_va, (uint32_t)s->ib_dwords,
                                       s->ip, &seq);
        s->submitted = 1;
        s->submit_ns = mono_ns();
        if (ok && seq) {
            s->seqno = seq;
        } else {
            s->submit_failed = 1;
            s->status = NVMTL_PM4_ERR_TRANSPORT;
        }
        rt->n_submitted++;
        progress = 1;
    }
    return progress;
}

/* ---- background retirement thread ------------------------------------------------------------------------------ */

static void *async_thread_main(void *arg)
{
    nvmtl_native_async *rt = (nvmtl_native_async *)arg;
    pthread_mutex_lock(&rt->lock);
    for (;;) {
        if (rt->closing) break;
        int progress = async_submit_pending_locked(rt);
        const int has_sub = rt->n_submitted > 0;
        pthread_mutex_unlock(&rt->lock);
        if (has_sub) {
            const int r = async_retire_one(rt, 2000000ull);
            if (r > 0) progress = 1;
        }
        pthread_mutex_lock(&rt->lock);
        if (rt->closing) break;
        if (!progress) {
            if (rt->count == 0) {
                pthread_cond_wait(&rt->cond_work, &rt->lock);
            } else {
                struct timespec ts;
                realtime_deadline_ms(&ts, 1);
                (void)pthread_cond_timedwait(&rt->cond_work, &rt->lock, &ts);
            }
        }
    }
    pthread_mutex_unlock(&rt->lock);
    return NULL;
}

/* ---- lifecycle ------------------------------------------------------------------------------------------------- */

static void async_free_owned_resources(nvmtl_native_async *rt)
{
    for (uint32_t i = 0; i < rt->n_shaders; i++) {
        async_shader *sh = &rt->shaders[i];
        if (sh->handle) {
            if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, sh->handle);
            rt->stats.bo_frees++;
        }
        if (sh->arena_id) async_arena_remove(rt, sh->arena_id);
        free(sh->isa_copy);
        memset(sh, 0, sizeof *sh);
    }
    rt->n_shaders = 0;
    for (uint32_t i = 0; i < NVMTL_NATIVE_ASYNC_DEPTH; i++) {
        async_slot *s = &rt->slots[i];
        if (s->ib_handle) {
            if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, s->ib_handle);
            rt->stats.bo_frees++;
        }
        if (s->ib_arena_id) async_arena_remove(rt, s->ib_arena_id);
        if (s->table_handle) {
            if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, s->table_handle);
            rt->stats.bo_frees++;
        }
        if (s->table_arena_id) async_arena_remove(rt, s->table_arena_id);
        async_slot_drop_air_arg(rt, s);
        async_slot_drop_scratch(rt, s);
        s->ib_handle = 0; s->table_handle = 0;
        s->ib_arena_id = 0; s->table_arena_id = 0;
    }
    async_pool_drain(rt);
}

int nvmtl_native_async_open(nvmtl_native_async **out, nvmtl_pm4_transport t, nvmtl_native_async_maps maps,
                            uint64_t va_low, uint64_t va_high, uint64_t high_low, uint64_t high_high,
                            uint64_t timeout_ns)
{
    if (!out) return -1;
    *out = NULL;
    if (!t.bo_alloc || !t.bo_free || !t.ctx_create || !t.submit_ib || !t.wait_seq) return -1;
    if (!maps.bo_cpu_map) return -1;

    nvmtl_native_async *rt = (nvmtl_native_async *)calloc(1, sizeof *rt);
    if (!rt) return -1;
    rt->poison_min = UINT64_MAX;
    rt->poison_max = 0;
    if (pthread_mutex_init(&rt->lock, NULL) != 0) { free(rt); return -1; }
    if (pthread_mutex_init(&rt->retire_lock, NULL) != 0) {
        pthread_mutex_destroy(&rt->lock); free(rt); return -1;
    }
    if (pthread_cond_init(&rt->cond_work, NULL) != 0) {
        pthread_mutex_destroy(&rt->retire_lock); pthread_mutex_destroy(&rt->lock); free(rt); return -1;
    }
    if (pthread_cond_init(&rt->cond_progress, NULL) != 0) {
        pthread_cond_destroy(&rt->cond_work); pthread_mutex_destroy(&rt->retire_lock);
        pthread_mutex_destroy(&rt->lock); free(rt); return -1;
    }
    rt->t = t;
    rt->maps = maps;
    rt->timeout_ns = timeout_ns ? timeout_ns : 2000000000ull;
    rt->low_first = va_low;
    rt->low_last = va_high;
    rt->have_low = va_low && va_high && va_high >= va_low;
    rt->high_first = high_low;
    rt->high_last = high_high;
    rt->have_high = high_low && high_high && high_high >= high_low;

    uint32_t ctx = 0;
    if (!t.ctx_create(t.ctx, &ctx) || !ctx) goto fail;
    rt->ctx_id = ctx;

    /* Allocate each ring slot's own 64 KiB IB BO up front. */
    for (uint32_t i = 0; i < NVMTL_NATIVE_ASYNC_DEPTH; i++) {
        async_slot *s = &rt->slots[i];
        uint32_t h = 0;
        uint64_t va = 0, got = 0;
        if (!async_bo_alloc(rt, (uint64_t)NVMTL_NATIVE_ASYNC_IB_DWORDS * 4u, 4096u, 0, &h, &va, &got))
            goto fail;
        void *cpu = maps.bo_cpu_map(maps.ctx, h);
        if (!cpu) {
            (void)t.bo_free(t.ctx, h);
            goto fail;
        }
        uint64_t aid = 0;
        if (!async_arena_add(rt, h, va, got, cpu, 1, &aid, NULL)) {
            (void)t.bo_free(t.ctx, h);
            goto fail;
        }
        s->ib_handle = h;
        s->ib_gpu_va = va;
        s->ib_cpu = (uint32_t *)cpu;
        s->ib_capacity_dwords = (size_t)(got / 4u);
        if (s->ib_capacity_dwords > NVMTL_NATIVE_ASYNC_IB_DWORDS)
            s->ib_capacity_dwords = NVMTL_NATIVE_ASYNC_IB_DWORDS;
        s->ib_arena_id = aid;
        if (s->ib_capacity_dwords < 2) goto fail;
    }

    rt->opened = 1;
    if (pthread_create(&rt->thread, NULL, async_thread_main, rt) != 0) {
        rt->opened = 0;
        goto fail;
    }
    rt->thread_started = 1;
    *out = rt;
    return 0;

fail:
    async_free_owned_resources(rt);
    free(rt->arena);
    free(rt->poison);
    pthread_cond_destroy(&rt->cond_progress);
    pthread_cond_destroy(&rt->cond_work);
    pthread_mutex_destroy(&rt->retire_lock);
    pthread_mutex_destroy(&rt->lock);
    free(rt);
    return -1;
}

void nvmtl_native_async_close(nvmtl_native_async *rt)
{
    if (!rt) return;
    pthread_mutex_lock(&rt->lock);
    if (!rt->opened) {
        pthread_mutex_unlock(&rt->lock);
        free(rt);
        return;
    }
    rt->closing = 1;
    pthread_cond_broadcast(&rt->cond_work);
    pthread_cond_broadcast(&rt->cond_progress);
    const int started = rt->thread_started;
    pthread_mutex_unlock(&rt->lock);
    if (started) pthread_join(rt->thread, NULL);

    /* Drain/cancel whatever is still active so every BO is released and every callback is accounted for. */
    for (;;) {
        pthread_mutex_lock(&rt->lock);
        const uint32_t count = rt->count;
        const int has_sub = rt->n_submitted > 0;
        if (count == 0) { pthread_mutex_unlock(&rt->lock); break; }
        if (!has_sub) {
            async_slot *s = &rt->slots[rt->head];
            s->submitted = 1;
            s->submit_failed = 1;
            s->status = NVMTL_PM4_ERR_STATE;
            rt->n_submitted++;
            pthread_mutex_unlock(&rt->lock);
            (void)async_retire_one(rt, 0);
        } else {
            pthread_mutex_unlock(&rt->lock);
            const int r = async_retire_one(rt, rt->timeout_ns ? rt->timeout_ns : 2000000000ull);
            if (r <= 0) {
                pthread_mutex_lock(&rt->lock);
                if (rt->n_submitted > 0) {
                    async_slot *s = &rt->slots[rt->head];
                    s->submit_failed = 1;
                    s->status = NVMTL_PM4_ERR_TRANSPORT;
                }
                pthread_mutex_unlock(&rt->lock);
                (void)async_retire_one(rt, 0);
            }
        }
    }

    pthread_mutex_lock(&rt->lock);
    rt->opened = 0;
    async_free_owned_resources(rt);
    pthread_mutex_unlock(&rt->lock);
    free(rt->arena);
    free(rt->poison);
    pthread_cond_destroy(&rt->cond_progress);
    pthread_cond_destroy(&rt->cond_work);
    pthread_mutex_destroy(&rt->retire_lock);
    pthread_mutex_destroy(&rt->lock);
    free(rt);
}

/* Wave 16 W16-NM2: true iff any queued or submitted slot's IB references the shader program address
 * (hardware PGM_LO = va >> 8). Conservative: any matching 32-bit IB word pins the shader. Lock held. */
static int async_shader_in_flight(const nvmtl_native_async *rt, uint64_t shader_va)
{
    if (!rt || shader_va == 0ull) return 1;
    const uint32_t lo = (uint32_t)(shader_va >> 8);
    for (uint32_t i = 0; i < NVMTL_NATIVE_ASYNC_DEPTH; i++) {
        const async_slot *s = &rt->slots[i];
        if (!s->in_use || !s->ib_cpu || s->ib_dwords == 0u) continue;
        for (size_t d = 0; d < s->ib_dwords; d++) {
            if (s->ib_cpu[d] == lo) return 1;
        }
    }
    return 0;
}

/* Wave 16 W16-NM2: evict one idle LRU shader to make room. Only shaders registered before the current submit
 * epoch (so a registration burst in a never-submitted pool still fails closed at capacity) and not referenced by
 * any in-flight IB are eligible. Returns 1 on eviction, 0 if no safe candidate exists. Lock held. */
static int async_shader_try_evict(nvmtl_native_async *rt)
{
    if (!rt || rt->n_shaders == 0u) return 0;
    int best = -1;
    for (uint32_t i = 0; i < rt->n_shaders; i++) {
        const async_shader *sh = &rt->shaders[i];
        if (!sh->handle || sh->epoch >= rt->submit_epoch) continue;
        if (async_shader_in_flight(rt, sh->gpu_va)) continue;
        if (best < 0 || sh->last_use < rt->shaders[best].last_use) best = (int)i;
    }
    if (best < 0) return 0;
    async_shader *sh = &rt->shaders[best];
    if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, sh->handle);
    rt->stats.bo_frees++;
    if (sh->arena_id) async_arena_remove(rt, sh->arena_id);
    free(sh->isa_copy);
    memset(sh, 0, sizeof *sh);
    /* Swap-remove keeps the pool dense; ordering is tracked by last_use, not array position. */
    if ((uint32_t)best + 1u < rt->n_shaders)
        rt->shaders[best] = rt->shaders[rt->n_shaders - 1u];
    memset(&rt->shaders[rt->n_shaders - 1u], 0, sizeof rt->shaders[0]);
    rt->n_shaders--;
    rt->stats.shaders_evicted++;
    return 1;
}

/* ---- shader registration --------------------------------------------------------------------------------------- */

/* 64-bit FNV-1a over the ISA dwords; a fast first filter before the exact length + memcmp check. */
static uint64_t async_shader_hash(const uint32_t *isa, uint32_t isa_dwords)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < isa_dwords; i++) {
        const uint32_t w = isa[i];
        for (unsigned b = 0; b < 4u; b++) {
            h ^= (uint64_t)((w >> (b * 8u)) & 0xFFu);
            h *= 1099511628211ull;
        }
    }
    return h;
}

/* Fail-closed ISA terminator check. The executable code must end in s_endpgm (0xBFB00000), but GFX11 ACO shaders
 * (and the checked-in G0/G2 reference shaders in nvmtl_pm4_gfx11_render.c: k_ref_fullscreen_ngg_vs_isa[34],
 * k_ref_solid_ps_isa[12]) carry trailing s_code_end / s_nop 0 (0xBF9F0000) hardware instruction-prefetch padding
 * after s_endpgm. The padding is NOT truncated: it must stay in the uploaded VMID-B BO so the shader prefetcher
 * never reads past the allocation. Walk backwards over zero or more trailing 0xBF9F0000 dwords and require the
 * last real instruction to be s_endpgm; all-s_code_end (no s_endpgm) and any non-padding trailing dword fail. */
static int async_isa_terminated(const uint32_t *isa, uint32_t isa_dwords)
{
    uint32_t term = isa_dwords;
    while (term > 0u && isa[term - 1u] == NVMTL_GFX11_S_NOP) term--;
    return term > 0u && isa[term - 1u] == NVMTL_GFX11_S_ENDPGM;
}

int nvmtl_native_async_register_shader(nvmtl_native_async *rt, const uint32_t *isa, uint32_t isa_dwords,
                                       uint64_t *out_isa_gpu_va)
{
    if (out_isa_gpu_va) *out_isa_gpu_va = 0;
    if (!rt || !isa || !isa_dwords || !out_isa_gpu_va) return -1;
    if (!async_isa_terminated(isa, isa_dwords)) return -1;

    /* The whole padded ISA (including any trailing s_code_end prefetch pad) is hashed, copied and uploaded. */
    const uint64_t bytes = (uint64_t)isa_dwords * 4u;
    const uint64_t hash = async_shader_hash(isa, isa_dwords);

    pthread_mutex_lock(&rt->lock);
    if (!rt->opened || rt->closing) {
        pthread_mutex_unlock(&rt->lock);
        return -1;
    }
    /* Content-addressed reuse: identical ISA (length + exact bytes) returns the existing aligned GPU VA with no
     * new BO allocation and no new pool slot. Checked before the capacity limit so a full pool can still serve
     * shaders it already holds. */
    for (uint32_t i = 0; i < rt->n_shaders; i++) {
        async_shader *sh = &rt->shaders[i];
        if (sh->isa_dwords == isa_dwords && sh->isa_hash == hash && sh->isa_copy &&
            memcmp(sh->isa_copy, isa, (size_t)bytes) == 0) {
            rt->stats.shader_reuse_hits++;
            sh->last_use = ++rt->shader_use_seq;
            *out_isa_gpu_va = sh->gpu_va;
            pthread_mutex_unlock(&rt->lock);
            return 0;
        }
    }
    if (rt->n_shaders >= NVMTL_NATIVE_ASYNC_MAX_SHADERS) {
        /* Wave 16 W16-NM2: bounded LRU eviction of an idle (retired, non-in-flight) shader; fail closed if
         * every entry is still referenced or the pool has never served a submit. */
        if (!async_shader_try_evict(rt)) {
            pthread_mutex_unlock(&rt->lock);
            return -1;
        }
    }
    uint32_t *copy = (uint32_t *)malloc((size_t)bytes);
    if (!copy) {
        pthread_mutex_unlock(&rt->lock);
        return -1;
    }
    memcpy(copy, isa, (size_t)bytes);
    uint32_t h = 0;
    uint64_t va = 0, got = 0;
    if (!async_bo_alloc(rt, bytes, 256u, 0, &h, &va, &got) || (va & (NVMTL_PM4_ISA_ALIGN - 1u))) {
        free(copy);
        if (h) {
            if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
            rt->stats.bo_frees++;
        }
        pthread_mutex_unlock(&rt->lock);
        return -1;
    }
    void *cpu = rt->maps.bo_cpu_map ? rt->maps.bo_cpu_map(rt->maps.ctx, h) : NULL;
    if (!cpu || got < bytes) {
        free(copy);
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        pthread_mutex_unlock(&rt->lock);
        return -1;
    }
    uint64_t aid = 0;
    if (!async_arena_add(rt, h, va, got, cpu, 1, &aid, NULL)) {
        free(copy);
        if (rt->t.bo_free) (void)rt->t.bo_free(rt->t.ctx, h);
        rt->stats.bo_frees++;
        pthread_mutex_unlock(&rt->lock);
        return -1;
    }
    memcpy(cpu, isa, (size_t)bytes);
    async_shader *sh = &rt->shaders[rt->n_shaders++];
    sh->handle = h;
    sh->gpu_va = va;
    sh->size = got;
    sh->arena_id = aid;
    sh->isa_copy = copy;
    sh->isa_dwords = isa_dwords;
    sh->isa_hash = hash;
    sh->last_use = ++rt->shader_use_seq;
    sh->epoch = rt->submit_epoch;
    rt->stats.shaders_registered++;
    *out_isa_gpu_va = va;
    pthread_mutex_unlock(&rt->lock);
    return 0;
}

/* ---- submit ---------------------------------------------------------------------------------------------------- */

nvmtl_pm4_status nvmtl_native_async_submit(nvmtl_native_async *rt, const nvmtl_native_async_submit_desc *desc,
                                           uint64_t *out_seqno)
{
    if (out_seqno) *out_seqno = 0;
    if (!rt || !desc) return NVMTL_PM4_ERR_ARG;
    nvmtl_native_p2_reject p2_reject = NVMTL_NATIVE_P2_REJECT_NONE;
    const nvmtl_pm4_status pre = async_prevalidate(desc, &p2_reject);
    if (pre != NVMTL_PM4_OK) {
        if (p2_reject > NVMTL_NATIVE_P2_REJECT_NONE && p2_reject < NVMTL_NATIVE_P2_REJECT_REASON_COUNT) {
            pthread_mutex_lock(&rt->lock);
            rt->stats.p2_rejects[p2_reject]++;
            pthread_mutex_unlock(&rt->lock);
        }
        return pre;
    }

    pthread_mutex_lock(&rt->lock);
    if (!rt->opened || rt->closing) {
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    while (rt->count >= NVMTL_NATIVE_ASYNC_DEPTH && !rt->closing) {
        if (tls_in_async_callback) {
            pthread_mutex_unlock(&rt->lock);
            return NVMTL_PM4_ERR_STATE;
        }
        rt->stats.backpressure_waits++;
        pthread_cond_wait(&rt->cond_progress, &rt->lock);
    }
    if (rt->closing || rt->count >= NVMTL_NATIVE_ASYNC_DEPTH) {
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }

    const uint32_t slot_index = (rt->head + rt->count) % NVMTL_NATIVE_ASYNC_DEPTH;
    async_slot *s = &rt->slots[slot_index];
    if (s->in_use) {
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    async_slot_reset_transient(s);

    int need_table = 0;
    int need_air_arg = 0;
    uint64_t need_air_scratch = 0;
    uint32_t air_dispatches = 0;
    for (uint32_t i = 0; i < desc->n_dispatches; i++) {
        const nvmtl_native_async_dispatch *ad = &desc->dispatches[i];
        if (ad->set0_ptr_sgprs || (ad->air && ad->air_layout.has_textures)) need_table = 1;
        if (ad->air) {
            air_dispatches++;
            if (ad->air_layout.arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) need_air_arg = 1;
            if (ad->air_layout.scratch_bytes_per_wave &&
                ad->air_layout.scratch_size > need_air_scratch)
                need_air_scratch = ad->air_layout.scratch_size;
        }
    }
    if (need_table && !async_slot_ensure_table(rt, s)) {
        async_slot_reset_transient(s);
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    if (need_air_arg && !async_slot_ensure_air_arg(rt, s, desc->n_dispatches)) {
        async_slot_reset_transient(s);
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    if (need_air_scratch && !async_slot_ensure_scratch(rt, s, need_air_scratch)) {
        async_slot_reset_transient(s);
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }

    /* Acquire/stage every buffer before touching the IB. On any failure nothing is submitted. */
    nvmtl_pm4_status fail_st = NVMTL_PM4_ERR_STATE;
    for (uint32_t i = 0; i < desc->n_buffers; i++) {
        const nvmtl_native_async_buffer *b = &desc->buffers[i];
        async_binding *sb = &s->bindings[i];
        memset(sb, 0, sizeof *sb);
        if (b->vmid_a) {
            if (!async_poison_add(rt, b->vmid_a, (uint64_t)b->size)) {
                fail_st = NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
        }
        if (b->is_native_backed) {
            uint64_t aid = 0;
            const uint32_t key = b->native_handle ? b->native_handle : 1u;
            if (!async_arena_add(rt, key, b->native_va, (uint64_t)b->size, (void *)b->host, 0, &aid, &sb->arena_slot)) {
                fail_st = NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
            sb->is_native_backed = 1;
            sb->host = b->host;
            sb->host_size = b->size;
            sb->handle = b->native_handle;
            sb->gpu_va = b->native_va;
            sb->bo_size = (uint64_t)b->size;
            sb->cpu = NULL;
            sb->pooled = 0;
            sb->arena_id = aid;
            rt->stats.zero_copy_binds++;
            rt->stats.zero_copy_bindings++;
        } else {
            uint32_t h = 0;
            uint64_t va = 0, got = 0;
            void *cpu = NULL;
            if (async_pool_acquire(rt, (uint64_t)b->size, &h, &va, &got, &cpu) != 0) {
                fail_st = NVMTL_PM4_ERR_TRANSPORT;
                goto rollback;
            }
            uint64_t aid = 0;
            if (!async_arena_add(rt, h, va, got, cpu, 1, &aid, &sb->arena_slot)) {
                async_pool_release(rt, h, va, got, cpu);
                fail_st = NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
            sb->is_native_backed = 0;
            sb->input = b->input;
            sb->output = b->output;
            sb->host = b->host;
            sb->host_size = b->size;
            sb->handle = h;
            sb->gpu_va = va;
            sb->bo_size = got;
            sb->cpu = cpu;
            sb->pooled = 1;
            sb->arena_id = aid;
            if (b->input && s->n_staged_in < NVMTL_NATIVE_ASYNC_MAX_BINDINGS)
                s->staged_in[s->n_staged_in++] = i;
            if (b->output && s->n_staged_out < NVMTL_NATIVE_ASYNC_MAX_BINDINGS)
                s->staged_out[s->n_staged_out++] = i;
        }
        s->n_bindings = i + 1u;
    }

    /* Address gate: ISA, table slots, every bound buffer against the VMID B arena and the VMID A poison set. */
    for (uint32_t i = 0; i < desc->n_dispatches; i++) {
        const nvmtl_native_async_dispatch *ad = &desc->dispatches[i];
        if (!async_arena_owner(rt, ad->d.isa_gpu_va) || async_poison_hits(rt, ad->d.isa_gpu_va)) {
            rt->stats.vmid_refusals++;
            fail_st = NVMTL_PM4_ERR_STATE;
            goto rollback;
        }
        if (ad->air) {
            const nvmtl_native_async_air_layout *l = &ad->air_layout;
            for (uint32_t k = 0; k < l->n_buffers; k++) {
                const uint32_t idx = l->buffer_index[k];
                if (idx >= s->n_bindings) { fail_st = NVMTL_PM4_ERR_STATE; goto rollback; }
                const async_binding *sb = &s->bindings[idx];
                if (!async_arena_owner(rt, sb->gpu_va) || async_poison_hits(rt, sb->gpu_va)) {
                    rt->stats.vmid_refusals++;
                    fail_st = NVMTL_PM4_ERR_STATE;
                    goto rollback;
                }
            }
            if (l->arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
                const uint64_t table_va = s->air_arg_gpu_va +
                    (uint64_t)i * (uint64_t)NULLARC_AIR_NIR_ARG_BUFFER_MAX;
                if (!s->air_arg_handle ||
                    table_va + (uint64_t)l->arg_buffer_bytes > s->air_arg_gpu_va + s->air_arg_size ||
                    !async_arena_owner(rt, table_va) || async_poison_hits(rt, table_va)) {
                    rt->stats.vmid_refusals++;
                    fail_st = NVMTL_PM4_ERR_STATE;
                    goto rollback;
                }
            }
            if (l->has_textures) {
                const uint64_t dtable_va = s->table_gpu_va +
                    (uint64_t)i * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
                if (!s->table_handle || (dtable_va & 31u) != 0u ||
                    (uint32_t)(dtable_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH ||
                    dtable_va + (uint64_t)l->desc_table_bytes > s->table_gpu_va + s->table_size ||
                    !async_arena_owner(rt, dtable_va) || async_poison_hits(rt, dtable_va)) {
                    rt->stats.vmid_refusals++;
                    fail_st = NVMTL_PM4_ERR_STATE;
                    goto rollback;
                }
                for (uint32_t k = 0; k < l->n_tex_slots; k++) {
                    const nvmtl_native_async_air_tex_slot *ts = &l->tex_slots[k];
                    if (ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D &&
                        ts->kind != NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) continue;
                    if (ts->buffer_index >= s->n_bindings) {
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    const async_binding *sb = &s->bindings[ts->buffer_index];
                    if (!async_arena_owner(rt, sb->gpu_va) || async_poison_hits(rt, sb->gpu_va)) {
                        rt->stats.vmid_refusals++;
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    const uint64_t need = async_air_tex_required_bytes(ts);
                    if ((sb->gpu_va & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) != 0u || !need ||
                        need > (uint64_t)sb->host_size) {
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                }
            }
            if (l->scratch_bytes_per_wave) {
                if (!s->scratch_handle || s->scratch_size < l->scratch_size ||
                    !async_arena_owner(rt, s->scratch_gpu_va) || async_poison_hits(rt, s->scratch_gpu_va)) {
                    rt->stats.vmid_refusals++;
                    fail_st = NVMTL_PM4_ERR_STATE;
                    goto rollback;
                }
            }
        } else if (ad->set0_ptr_sgprs) {
            const uint64_t table_va = s->table_gpu_va +
                (uint64_t)i * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
            if (!async_arena_owner(rt, table_va) || async_poison_hits(rt, table_va) ||
                (ad->set0_ptr_sgprs == 1u && (uint32_t)(table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH)) {
                rt->stats.vmid_refusals++;
                fail_st = NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
            if (ad->set0_mixed) {
                for (uint32_t k = 0; k < ad->n_set0_entries; k++) {
                    const nvmtl_native_async_set0_entry *e = &ad->set0_entries[k];
                    if (e->kind == NVMTL_SET0_DESC_SAMPLER) continue;
                    const uint32_t idx = e->buffer_index;
                    if (idx == NVMTL_NATIVE_ASYNC_UNBOUND) continue;
                    if (idx >= s->n_bindings) { fail_st = NVMTL_PM4_ERR_STATE; goto rollback; }
                    const async_binding *sb = &s->bindings[idx];
                    if (!async_arena_owner(rt, sb->gpu_va) || async_poison_hits(rt, sb->gpu_va)) {
                        rt->stats.vmid_refusals++;
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    if ((e->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE || e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE ||
                         e->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY ||
                         e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY) &&
                        (sb->gpu_va & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) != 0u) {
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                }
            } else {
                for (uint32_t k = 0; k < ad->n_set0_bindings; k++) {
                    const uint32_t idx = ad->set0_buffer_index[k];
                    if (idx == NVMTL_NATIVE_ASYNC_UNBOUND) continue;
                    if (idx >= s->n_bindings) { fail_st = NVMTL_PM4_ERR_STATE; goto rollback; }
                    const async_binding *sb = &s->bindings[idx];
                    if (!async_arena_owner(rt, sb->gpu_va) || async_poison_hits(rt, sb->gpu_va)) {
                        rt->stats.vmid_refusals++;
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                }
            }
        } else {
            for (uint32_t j = 0; j < ad->n_bda_buffers; j++) {
                const uint32_t idx = ad->bda_buffer_index[j];
                if (idx >= s->n_bindings) { fail_st = NVMTL_PM4_ERR_STATE; goto rollback; }
                const async_binding *sb = &s->bindings[idx];
                if (!async_arena_owner(rt, sb->gpu_va) || async_poison_hits(rt, sb->gpu_va)) {
                    rt->stats.vmid_refusals++;
                    fail_st = NVMTL_PM4_ERR_STATE;
                    goto rollback;
                }
            }
        }
        /* P1: the indirect args buffer must be VMID B owned and never a VMID A (poisoned) address. Its whole
         * args region must fit the buffer and the owning arena entry. */
        if (ad->indirect) {
            if (ad->indirect_buffer_index >= s->n_bindings) { fail_st = NVMTL_PM4_ERR_STATE; goto rollback; }
            const async_binding *sb = &s->bindings[ad->indirect_buffer_index];
            if (!sb->is_native_backed || !sb->gpu_va || !async_arena_owner(rt, sb->gpu_va) ||
                async_poison_hits(rt, sb->gpu_va)) {
                rt->stats.vmid_refusals++;
                fail_st = NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
            if ((uint64_t)ad->indirect_offset > sb->host_size ||
                sb->host_size - (uint64_t)ad->indirect_offset < (uint64_t)NVMTL_PM4_INDIRECT_ARGS_BYTES) {
                fail_st = NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
            const async_arena_entry *ae = NULL;
            for (uint32_t k = 0; k < rt->arena_n; k++) {
                const async_arena_entry *e = &rt->arena[k];
                if (!e->live || !(sb->gpu_va >= e->gpu_va && sb->gpu_va < e->gpu_va + e->size)) continue;
                ae = e;
                break;
            }
            if (!ae) { rt->stats.vmid_refusals++; fail_st = NVMTL_PM4_ERR_STATE; goto rollback; }
            const uint64_t rem = ae->size - (sb->gpu_va - ae->gpu_va);
            if ((uint64_t)ad->indirect_offset > rem ||
                rem - (uint64_t)ad->indirect_offset < (uint64_t)NVMTL_PM4_INDIRECT_ARGS_BYTES) {
                rt->stats.vmid_refusals++;
                fail_st = NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
        }
    }

    /* Encode the whole command buffer into one IB. Set-0 tables are built and written once, in the same pass:
     * the old two-pass version built every table twice. */
    uint32_t p2_barriers_inserted = 0u;
    uint32_t p2_lds_count = 0u;
    uint32_t p2_atomic_count = 0u;
    uint32_t batch_indirect_count = 0u;
    uint32_t p3_uav_dispatches = 0u;
    uint32_t p3_uav_flushes = 0u;
    {
        nvmtl_pm4_batch batch;
        nvmtl_pm4_status st = nvmtl_pm4_batch_begin(&batch, s->ib_cpu, s->ib_capacity_dwords);
        if (st != NVMTL_PM4_OK) { fail_st = NVMTL_PM4_ERR_STATE; goto rollback; }
        int prior_atomic_shared = 0;
        int prior_uav_store = 0;
        int need_trailing_uav_flush = 0;
        for (uint32_t i = 0; i < desc->n_dispatches; i++) {
            const nvmtl_native_async_dispatch *ad = &desc->dispatches[i];
            /* P1: resolve the indirect args descriptor from the acquired binding. The binding is zero-copy, so
             * its VMID B VA is already the arena address the CP must read. AIR layouts reject indirect in
             * prevalidate, so their separate `p = ad->d` path below is never combined with these fields. */
            nvmtl_pm4_stage1c_dispatch base = ad->d;
            if (ad->p2_lds_enable || ad->p2_lds_state.bound_mask != 0u) {
                nvmtl_native_p2_lds_state lds_copy = ad->p2_lds_state;
                if (nvmtl_native_p2_lds_pack(&lds_copy, ad->p2_static_lds_bytes) != NVMTL_NATIVE_P2_REJECT_NONE ||
                    nvmtl_native_p2_rsrc2_set_lds(base.rsrc2, lds_copy.total_lds_bytes, &base.rsrc2) != 0) {
                    nvmtl_pm4_batch_abort(&batch);
                    rt->stats.p2_rejects[NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW]++;
                    fail_st = NVMTL_PM4_ERR_LDS;
                    goto rollback;
                }
                p2_lds_count++;
            }
            const int cur_uav_store = async_dispatch_has_p3_uav(ad);
            int eff_barrier = ad->need_barrier;
            if (i > 0u && prior_atomic_shared && ad->p2_atomic_shared) {
                eff_barrier = 1;
            }
            if (i > 0u && prior_uav_store) {
                eff_barrier = 1;
                p3_uav_flushes++;
            }
            if (ad->p2_atomic_op != NVMTL_NATIVE_ATOMIC_NONE) {
                p2_atomic_count++;
                if (ad->p2_atomic_shared) prior_atomic_shared = 1;
            }
            if (cur_uav_store) {
                p3_uav_dispatches++;
                prior_uav_store = 1;
            } else {
                prior_uav_store = 0;
            }
            if (ad->p3_uav_trailing_flush && cur_uav_store && i + 1u == desc->n_dispatches) {
                need_trailing_uav_flush = 1;
            }
            if (i > 0u && eff_barrier) p2_barriers_inserted++;
            base.indirect = ad->indirect ? 1 : 0;
            if (ad->indirect) {
                const async_binding *ib = &s->bindings[ad->indirect_buffer_index];
                base.indirect_va = ib->gpu_va;
                base.indirect_buffer_size = (uint64_t)ib->host_size;
                base.indirect_offset = ad->indirect_offset;
                base.grid[0] = base.grid[1] = base.grid[2] = 0;
                batch_indirect_count++;
            } else {
                base.indirect_va = 0;
                base.indirect_buffer_size = 0;
                base.indirect_offset = 0;
            }
            if (ad->air) {
                const nvmtl_native_async_air_layout *l = &ad->air_layout;
                nvmtl_pm4_stage1c_dispatch p = base;
                memset(p.user_data, 0, sizeof p.user_data);
                if (l->arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT) {
                    for (uint32_t k = 0; k < l->n_arg_slots; k++) {
                        const nullarc_air_nir_arg_slot *sl = &l->slots[k];
                        if (sl->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                            const uint32_t idx = l->buffer_index[sl->index];
                            if (idx >= s->n_bindings) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            const uint64_t va = s->bindings[idx].gpu_va;
                            p.user_data[sl->offset] = (uint32_t)(va & 0xFFFFFFFFu);
                            p.user_data[sl->offset + 1u] = (uint32_t)(va >> 32);
                        } else if (sl->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                            if (!l->has_textures || !s->table_handle) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            const uint64_t dtable_va = s->table_gpu_va +
                                (uint64_t)i * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
                            p.user_data[sl->offset] = (uint32_t)(dtable_va & 0xFFFFFFFFu);
                            p.user_data[sl->offset + 1u] = (uint32_t)(dtable_va >> 32);
                        } else if (sl->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
                            p.user_data[sl->offset] = l->scalar[sl->index];
                        } else {
                            nvmtl_pm4_batch_abort(&batch);
                            fail_st = NVMTL_PM4_ERR_STATE;
                            goto rollback;
                        }
                    }
                    p.n_user_data = l->user_sgpr_count;
                } else {
                    const uint64_t table_va = s->air_arg_gpu_va +
                        (uint64_t)i * (uint64_t)NULLARC_AIR_NIR_ARG_BUFFER_MAX;
                    uint8_t *tbl = s->air_arg_cpu
                        ? s->air_arg_cpu + (size_t)i * NULLARC_AIR_NIR_ARG_BUFFER_MAX : NULL;
                    if (!tbl ||
                        (uint64_t)(size_t)i * NULLARC_AIR_NIR_ARG_BUFFER_MAX + l->arg_buffer_bytes >
                            s->air_arg_size) {
                        nvmtl_pm4_batch_abort(&batch);
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    memset(tbl, 0, l->arg_buffer_bytes);
                    for (uint32_t k = 0; k < l->n_arg_slots; k++) {
                        const nullarc_air_nir_arg_slot *sl = &l->slots[k];
                        if (sl->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                            const uint32_t idx = l->buffer_index[sl->index];
                            if (idx >= s->n_bindings) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            const uint64_t va = s->bindings[idx].gpu_va;
                            memcpy(tbl + sl->offset, &va, sizeof va);
                        } else if (sl->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                            continue;
                        } else if (sl->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
                            const uint32_t w = l->scalar[sl->index];
                            memcpy(tbl + sl->offset, &w, sizeof w);
                        } else {
                            nvmtl_pm4_batch_abort(&batch);
                            fail_st = NVMTL_PM4_ERR_STATE;
                            goto rollback;
                        }
                    }
                    p.user_data[0] = (uint32_t)(table_va & 0xFFFFFFFFu);
                    p.user_data[1] = (uint32_t)(table_va >> 32);
                    p.n_user_data = 2u;
                    if (l->has_textures) {
                        if (!s->table_handle) {
                            nvmtl_pm4_batch_abort(&batch);
                            fail_st = NVMTL_PM4_ERR_STATE;
                            goto rollback;
                        }
                        const uint64_t dtable_va = s->table_gpu_va +
                            (uint64_t)i * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
                        p.user_data[2] = (uint32_t)(dtable_va & 0xFFFFFFFFu);
                        p.user_data[3] = (uint32_t)(dtable_va >> 32);
                        p.n_user_data = 4u;
                    }
                }
                if (l->has_textures) {
                    uint8_t *dst = s->table_cpu
                        ? (uint8_t *)s->table_cpu + (size_t)i * NVMTL_NATIVE_ASYNC_TABLE_STRIDE : NULL;
                    if (!dst || !s->table_handle) {
                        nvmtl_pm4_batch_abort(&batch);
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    uint8_t tmp[NVMTL_NATIVE_ASYNC_TABLE_STRIDE];
                    memset(tmp, 0, l->desc_table_bytes);
                    for (uint32_t k = 0; k < l->n_tex_slots; k++) {
                        const nvmtl_native_async_air_tex_slot *ts = &l->tex_slots[k];
                        if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D) {
                            if (ts->buffer_index >= s->n_bindings) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            const async_binding *sb = &s->bindings[ts->buffer_index];
                            nvmtl_gfx11_tex2d_linear_desc td;
                            memset(&td, 0, sizeof td);
                            td.gpu_va = sb->gpu_va;
                            td.size_bytes = (uint64_t)sb->host_size;
                            td.format = ts->tex_format;
                            td.width = ts->tex_width;
                            td.height = ts->tex_height;
                            td.row_pitch_bytes = ts->tex_row_pitch;
                            uint32_t tdw[NVMTL_GFX11_TEX_DESC_DWORDS];
                            if (nvmtl_pm4_write_gfx11_tex2d_linear(&td, tdw) != NVMTL_PM4_OK) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            memcpy(tmp + ts->table_byte_off, tdw, sizeof tdw);
                        } else if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) {
                            if (ts->buffer_index >= s->n_bindings) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            const async_binding *sb = &s->bindings[ts->buffer_index];
                            nvmtl_gfx11_tex2d_array_linear_desc td;
                            memset(&td, 0, sizeof td);
                            td.gpu_va = sb->gpu_va;
                            td.size_bytes = (uint64_t)sb->host_size;
                            td.format = ts->tex_format;
                            td.width = ts->tex_width;
                            td.height = ts->tex_height;
                            td.array_len = ts->tex_array_len;
                            td.row_pitch_bytes = ts->tex_row_pitch;
                            uint32_t tdw[NVMTL_GFX11_TEX_DESC_DWORDS];
                            if (nvmtl_pm4_write_gfx11_tex2d_array_linear(&td, tdw) != NVMTL_PM4_OK) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            memcpy(tmp + ts->table_byte_off, tdw, sizeof tdw);
                        } else if (ts->kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER) {
                            uint32_t sdw[NVMTL_GFX11_SAMP_DESC_DWORDS];
                            if (nvmtl_pm4_write_gfx11_sampler(&ts->sampler, sdw) != NVMTL_PM4_OK) {
                                nvmtl_pm4_batch_abort(&batch);
                                fail_st = NVMTL_PM4_ERR_STATE;
                                goto rollback;
                            }
                            memcpy(tmp + ts->table_byte_off, sdw, sizeof sdw);
                        } else {
                            nvmtl_pm4_batch_abort(&batch);
                            fail_st = NVMTL_PM4_ERR_STATE;
                            goto rollback;
                        }
                    }
                    memcpy(dst, tmp, l->desc_table_bytes);
                    rt->stats.set0_tables_written++;
                }
                if (l->scratch_bytes_per_wave) {
                    p.scratch_bytes_per_wave = l->scratch_bytes_per_wave;
                    p.scratch_va = s->scratch_gpu_va;
                    p.scratch_size = l->scratch_size;
                }
                nvmtl_pm4_bda_dispatch bd;
                memset(&bd, 0, sizeof bd);
                bd.d = p;
                bd.need_barrier = eff_barrier;
                bd.same_pipeline = ad->same_pipeline;
                st = nvmtl_pm4_batch_append_dispatch_bda(&batch, &bd, eff_barrier);
            } else if (ad->set0_ptr_sgprs) {
                uint8_t *dst = (uint8_t *)s->table_cpu + (size_t)i * NVMTL_NATIVE_ASYNC_TABLE_STRIDE;
                if (ad->set0_mixed) {
                    nvmtl_pm4_set0_mixed_table mtbl;
                    if (!async_build_set0_mixed_table(rt, s, ad, i, &mtbl)) {
                        nvmtl_pm4_batch_abort(&batch);
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    if (nvmtl_pm4_write_set0_mixed_table(&mtbl, dst, NVMTL_NATIVE_ASYNC_TABLE_STRIDE, NULL) !=
                        NVMTL_PM4_OK) {
                        nvmtl_pm4_batch_abort(&batch);
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    rt->stats.set0_tables_written++;
                    nvmtl_pm4_stage1c_dispatch p = base;
                    memset(p.user_data, 0, sizeof p.user_data);
                    const uint32_t nu = nvmtl_pm4_build_set0_user_data_words(
                        mtbl.table_va, mtbl.ptr_sgprs, 0u, mtbl.scalars, mtbl.n_scalars, p.user_data);
                    if (!nu) {
                        nvmtl_pm4_batch_abort(&batch);
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    p.n_user_data = nu;
                    nvmtl_pm4_bda_dispatch bd;
                    memset(&bd, 0, sizeof bd);
                    bd.d = p;
                    bd.need_barrier = eff_barrier;
                    bd.same_pipeline = ad->same_pipeline;
                    st = nvmtl_pm4_batch_append_dispatch_bda(&batch, &bd, eff_barrier);
                } else {
                    nvmtl_pm4_set0_table tbl;
                    if (!async_build_set0_table(rt, s, ad, i, &tbl)) {
                        nvmtl_pm4_batch_abort(&batch);
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    if (nvmtl_pm4_write_set0_table(&tbl, dst, NVMTL_NATIVE_ASYNC_TABLE_STRIDE) != NVMTL_PM4_OK) {
                        nvmtl_pm4_batch_abort(&batch);
                        fail_st = NVMTL_PM4_ERR_STATE;
                        goto rollback;
                    }
                    rt->stats.set0_tables_written++;
                    nvmtl_pm4_set0_dispatch sd;
                    memset(&sd, 0, sizeof sd);
                    sd.d = base;
                    sd.table = tbl;
                    st = nvmtl_pm4_batch_append_dispatch_set0(&batch, &sd, eff_barrier, ad->same_pipeline);
                }
            } else {
                nvmtl_pm4_stage1c_dispatch p = base;
                memset(p.user_data, 0, sizeof p.user_data);
                for (uint32_t j = 0; j < ad->n_bda_buffers; j++) {
                    const async_binding *sb = &s->bindings[ad->bda_buffer_index[j]];
                    p.user_data[j * 2u] = (uint32_t)(sb->gpu_va & 0xFFFFFFFFu);
                    p.user_data[j * 2u + 1u] = (uint32_t)(sb->gpu_va >> 32);
                }
                if (ad->bda_has_scalar) p.user_data[ad->n_bda_buffers * 2u] = ad->bda_scalar;
                p.n_user_data = ad->n_bda_buffers * 2u + (ad->bda_has_scalar ? 1u : 0u);
                nvmtl_pm4_bda_dispatch bd;
                memset(&bd, 0, sizeof bd);
                bd.d = p;
                bd.need_barrier = eff_barrier;
                bd.same_pipeline = ad->same_pipeline;
                st = nvmtl_pm4_batch_append_dispatch_bda(&batch, &bd, eff_barrier);
            }
            if (st != NVMTL_PM4_OK) {
                nvmtl_pm4_batch_abort(&batch);
                fail_st = st == NVMTL_PM4_ERR_OVERFLOW ? st : NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
        }
        if (need_trailing_uav_flush) {
            st = async_emit_uav_coherency(&batch.cmd);
            if (st != NVMTL_PM4_OK) {
                nvmtl_pm4_batch_abort(&batch);
                fail_st = st == NVMTL_PM4_ERR_OVERFLOW ? st : NVMTL_PM4_ERR_STATE;
                goto rollback;
            }
            p3_uav_flushes++;
        }
        size_t ib_dwords = 0;
        st = nvmtl_pm4_batch_end(&batch, &ib_dwords);
        if (st != NVMTL_PM4_OK) { fail_st = st; goto rollback; }
        size_t bad_at = 0;
        if (async_ib_scan_poison(rt, s->ib_cpu, ib_dwords, &bad_at)) {
            rt->stats.vmid_refusals++;
            fail_st = NVMTL_PM4_ERR_STATE;
            goto rollback;
        }
        s->ib_dwords = ib_dwords;
    }

    /* Enqueue. Submit immediately only when every earlier active slot is already submitted and the optional wait
     * event is satisfied; otherwise leave it deferred for the retirement thread, preserving FIFO order. */
    s->wait_event = desc->wait_event;
    s->wait_value = desc->wait_value;
    s->signal_event = desc->signal_event;
    s->signal_value = desc->signal_value;
    s->on_complete = desc->on_complete;
    s->user = desc->user;
    s->status = NVMTL_PM4_OK;
    s->submit_failed = 0;
    s->submitted = 0;
    s->seqno = 0;
    s->enqueue_ns = mono_ns();
    s->in_use = 1;
    rt->stats.submits++;
    rt->stats.dispatches += desc->n_dispatches;
    rt->stats.air_dispatches += air_dispatches;
    rt->stats.dispatches_p2_lds += p2_lds_count;
    rt->stats.dispatches_p2_atomics += p2_atomic_count;
    rt->stats.p2_barriers_emitted += p2_barriers_inserted;
    rt->stats.dispatches_p3_uav += p3_uav_dispatches;
    rt->stats.p3_uav_coherency_flushes += p3_uav_flushes;
    if (batch_indirect_count >= 2u) {
        rt->stats.dispatches_p2_indirect_batched += batch_indirect_count;
    }
    for (uint32_t i = 0; i < desc->n_dispatches; i++) {
        if (desc->dispatches[i].indirect) rt->stats.dispatches_indirect++;
        if (async_dispatch_has_textures(&desc->dispatches[i])) rt->stats.dispatches_textures++;
    }
    rt->stats.ib_dwords_total += s->ib_dwords;

    const int can_submit = (rt->n_submitted == rt->count) &&
        (!s->wait_event || nvmtl_native_event_value(s->wait_event) >= s->wait_value);
    if (can_submit) {
        async_slot_stage_inputs(rt, s);
        uint64_t seq = 0;
        const int ok = rt->t.submit_ib(rt->t.ctx, rt->ctx_id, s->ib_gpu_va, (uint32_t)s->ib_dwords,
                                       s->ip, &seq);
        s->submitted = 1;
        s->submit_ns = mono_ns();
        if (ok && seq) {
            s->seqno = seq;
            if (out_seqno) *out_seqno = seq;
        } else {
            s->submit_failed = 1;
            s->status = NVMTL_PM4_ERR_TRANSPORT;
            if (out_seqno) *out_seqno = 0;
        }
        rt->n_submitted++;
    } else {
        rt->stats.deferred++;
        if (out_seqno) *out_seqno = 0;
    }
    rt->submit_epoch++;
    rt->count++;
    pthread_cond_signal(&rt->cond_work);
    pthread_mutex_unlock(&rt->lock);
    return NVMTL_PM4_OK;

rollback:
    async_slot_release_bindings(rt, s);
    async_slot_reset_transient(s);
    pthread_mutex_unlock(&rt->lock);
    return fail_st;
}

nvmtl_pm4_status nvmtl_native_async_submit_raw_ib_ip(nvmtl_native_async *rt,
                                                     const uint32_t *ib, size_t ib_dwords,
                                                     const uint64_t *poison_va, const uint64_t *poison_size,
                                                     uint32_t n_poison,
                                                     nvmtl_native_event *wait_event, uint64_t wait_value,
                                                     nvmtl_native_event *signal_event, uint64_t signal_value,
                                                     nvmtl_native_async_complete_fn on_complete, void *user,
                                                     nvmtl_pm4_ip_type ip,
                                                     uint64_t *out_seqno)
{
    if (out_seqno) *out_seqno = 0;
    if (!rt || !ib || ib_dwords < 2u || ib_dwords > NVMTL_NATIVE_ASYNC_IB_DWORDS) return NVMTL_PM4_ERR_ARG;
    if (ip != NVMTL_PM4_IP_GFX && ip != NVMTL_PM4_IP_COMPUTE && ip != NVMTL_PM4_IP_SDMA)
        return NVMTL_PM4_ERR_ARG;
    if (n_poison > 0u && (!poison_va || !poison_size)) return NVMTL_PM4_ERR_ARG;
    if (ib[ib_dwords - 2u] != NVMTL_PM4_VERIFIED_CLEAR_NOP ||
        ib[ib_dwords - 1u] != NVMTL_PM4_VERIFIED_CLEAR_NOP)
        return NVMTL_PM4_ERR_STATE;

    pthread_mutex_lock(&rt->lock);
    if (!rt->opened || rt->closing) {
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    for (uint32_t i = 0; i < n_poison; i++) {
        if (poison_va[i] && poison_size[i]) {
            if (!async_poison_add(rt, poison_va[i], poison_size[i])) {
                pthread_mutex_unlock(&rt->lock);
                return NVMTL_PM4_ERR_STATE;
            }
        }
    }
    size_t bad_at = 0;
    if (async_ib_scan_poison(rt, ib, ib_dwords, &bad_at)) {
        rt->stats.vmid_refusals++;
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    while (rt->count >= NVMTL_NATIVE_ASYNC_DEPTH && !rt->closing) {
        if (tls_in_async_callback) {
            pthread_mutex_unlock(&rt->lock);
            return NVMTL_PM4_ERR_STATE;
        }
        rt->stats.backpressure_waits++;
        pthread_cond_wait(&rt->cond_progress, &rt->lock);
    }
    if (rt->closing || rt->count >= NVMTL_NATIVE_ASYNC_DEPTH) {
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }

    const uint32_t slot_index = (rt->head + rt->count) % NVMTL_NATIVE_ASYNC_DEPTH;
    async_slot *s = &rt->slots[slot_index];
    if (s->in_use || !s->ib_cpu || ib_dwords > s->ib_capacity_dwords) {
        pthread_mutex_unlock(&rt->lock);
        return ib_dwords > s->ib_capacity_dwords ? NVMTL_PM4_ERR_OVERFLOW : NVMTL_PM4_ERR_STATE;
    }
    async_slot_reset_transient(s);
    s->ip = ip;
    memcpy(s->ib_cpu, ib, ib_dwords * sizeof(uint32_t));
    s->ib_dwords = ib_dwords;
    s->wait_event = wait_event;
    s->wait_value = wait_value;
    s->signal_event = signal_event;
    s->signal_value = signal_value;
    s->on_complete = on_complete;
    s->user = user;
    s->status = NVMTL_PM4_OK;
    s->submit_failed = 0;
    s->submitted = 0;
    s->seqno = 0;
    s->enqueue_ns = mono_ns();
    s->in_use = 1;
    rt->stats.submits++;
    rt->stats.ib_dwords_total += ib_dwords;

    const int can_submit = (rt->n_submitted == rt->count) &&
        (!s->wait_event || nvmtl_native_event_value(s->wait_event) >= s->wait_value);
    if (can_submit) {
        uint64_t seq = 0;
        const int ok = rt->t.submit_ib(rt->t.ctx, rt->ctx_id, s->ib_gpu_va, (uint32_t)s->ib_dwords,
                                       s->ip, &seq);
        s->submitted = 1;
        s->submit_ns = mono_ns();
        if (ok && seq) {
            s->seqno = seq;
            if (out_seqno) *out_seqno = seq;
        } else {
            s->submit_failed = 1;
            s->status = NVMTL_PM4_ERR_TRANSPORT;
            if (out_seqno) *out_seqno = 0;
        }
        rt->n_submitted++;
    } else {
        rt->stats.deferred++;
        if (out_seqno) *out_seqno = 0;
    }
    rt->submit_epoch++;
    rt->count++;
    pthread_cond_signal(&rt->cond_work);
    pthread_mutex_unlock(&rt->lock);
    return NVMTL_PM4_OK;
}

nvmtl_pm4_status nvmtl_native_async_submit_raw_ib(nvmtl_native_async *rt,
                                                  const uint32_t *ib, size_t ib_dwords,
                                                  const uint64_t *poison_va, const uint64_t *poison_size,
                                                  uint32_t n_poison,
                                                  nvmtl_native_event *wait_event, uint64_t wait_value,
                                                  nvmtl_native_event *signal_event, uint64_t signal_value,
                                                  nvmtl_native_async_complete_fn on_complete, void *user,
                                                  uint64_t *out_seqno)
{
    return nvmtl_native_async_submit_raw_ib_ip(rt, ib, ib_dwords, poison_va, poison_size, n_poison,
                                               wait_event, wait_value, signal_event, signal_value,
                                               on_complete, user, NVMTL_PM4_IP_COMPUTE, out_seqno);
}

nvmtl_pm4_status nvmtl_native_async_submit_raw_ib_chain(nvmtl_native_async *rt,
                                                        const uint32_t *ib_first, size_t dwords_first,
                                                        const uint64_t *poison_va_first,
                                                        const uint64_t *poison_size_first,
                                                        uint32_t n_poison_first,
                                                        nvmtl_pm4_ip_type ip_first,
                                                        nvmtl_native_event *wait_event_first,
                                                        uint64_t wait_value_first,
                                                        nvmtl_native_event *signal_event_first,
                                                        uint64_t signal_value_first,
                                                        nvmtl_native_async_complete_fn on_complete_first,
                                                        void *user_first,
                                                        const uint32_t *ib_second, size_t dwords_second,
                                                        const uint64_t *poison_va_second,
                                                        const uint64_t *poison_size_second,
                                                        uint32_t n_poison_second,
                                                        nvmtl_pm4_ip_type ip_second,
                                                        nvmtl_native_event *chain_event,
                                                        uint64_t chain_value,
                                                        nvmtl_native_event *signal_event_second,
                                                        uint64_t signal_value_second,
                                                        nvmtl_native_async_complete_fn on_complete_second,
                                                        void *user_second,
                                                        uint64_t *out_seqno_first,
                                                        uint64_t *out_seqno_second)
{
    if (out_seqno_first) *out_seqno_first = 0;
    if (out_seqno_second) *out_seqno_second = 0;
    if (!rt || !ib_first || !ib_second || !chain_event) return NVMTL_PM4_ERR_ARG;
    if (dwords_first < 2u || dwords_first > NVMTL_NATIVE_ASYNC_IB_DWORDS ||
        dwords_second < 2u || dwords_second > NVMTL_NATIVE_ASYNC_IB_DWORDS)
        return NVMTL_PM4_ERR_ARG;
    if ((ip_first != NVMTL_PM4_IP_GFX && ip_first != NVMTL_PM4_IP_COMPUTE && ip_first != NVMTL_PM4_IP_SDMA) ||
        (ip_second != NVMTL_PM4_IP_GFX && ip_second != NVMTL_PM4_IP_COMPUTE && ip_second != NVMTL_PM4_IP_SDMA))
        return NVMTL_PM4_ERR_ARG;
    if ((n_poison_first > 0u && (!poison_va_first || !poison_size_first)) ||
        (n_poison_second > 0u && (!poison_va_second || !poison_size_second)))
        return NVMTL_PM4_ERR_ARG;
    if (ib_first[dwords_first - 2u] != NVMTL_PM4_VERIFIED_CLEAR_NOP ||
        ib_first[dwords_first - 1u] != NVMTL_PM4_VERIFIED_CLEAR_NOP ||
        ib_second[dwords_second - 2u] != NVMTL_PM4_VERIFIED_CLEAR_NOP ||
        ib_second[dwords_second - 1u] != NVMTL_PM4_VERIFIED_CLEAR_NOP)
        return NVMTL_PM4_ERR_STATE;
    /* The ordering event must start below the wait value so the second slot cannot be submitted before the
     * first slot retires and signals it from the retirement callback. */
    if (nvmtl_native_event_value(chain_event) >= chain_value) return NVMTL_PM4_ERR_STATE;

    pthread_mutex_lock(&rt->lock);
    if (!rt->opened || rt->closing) {
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    /* Validate both poison tables and scan both IBs BEFORE reserving or submitting anything. */
    for (uint32_t i = 0; i < n_poison_first; i++) {
        if (poison_va_first[i] && poison_size_first[i]) {
            if (!async_poison_add(rt, poison_va_first[i], poison_size_first[i])) {
                pthread_mutex_unlock(&rt->lock);
                return NVMTL_PM4_ERR_STATE;
            }
        }
    }
    for (uint32_t i = 0; i < n_poison_second; i++) {
        if (poison_va_second[i] && poison_size_second[i]) {
            if (!async_poison_add(rt, poison_va_second[i], poison_size_second[i])) {
                pthread_mutex_unlock(&rt->lock);
                return NVMTL_PM4_ERR_STATE;
            }
        }
    }
    size_t bad_at = 0;
    if (async_ib_scan_poison(rt, ib_first, dwords_first, &bad_at) ||
        async_ib_scan_poison(rt, ib_second, dwords_second, &bad_at)) {
        rt->stats.vmid_refusals++;
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    /* Reserve TWO ring slots atomically (backpressure waits for space). */
    while (rt->count + 2u > NVMTL_NATIVE_ASYNC_DEPTH && !rt->closing) {
        if (tls_in_async_callback) {
            pthread_mutex_unlock(&rt->lock);
            return NVMTL_PM4_ERR_STATE;
        }
        rt->stats.backpressure_waits++;
        pthread_cond_wait(&rt->cond_progress, &rt->lock);
    }
    if (rt->closing || rt->count + 2u > NVMTL_NATIVE_ASYNC_DEPTH) {
        pthread_mutex_unlock(&rt->lock);
        return NVMTL_PM4_ERR_STATE;
    }
    const uint32_t idx1 = (rt->head + rt->count) % NVMTL_NATIVE_ASYNC_DEPTH;
    const uint32_t idx2 = (rt->head + rt->count + 1u) % NVMTL_NATIVE_ASYNC_DEPTH;
    async_slot *s1 = &rt->slots[idx1];
    async_slot *s2 = &rt->slots[idx2];
    if (s1->in_use || s2->in_use ||
        dwords_first > s1->ib_capacity_dwords || dwords_second > s2->ib_capacity_dwords) {
        const nvmtl_pm4_status est =
            (dwords_first > s1->ib_capacity_dwords || dwords_second > s2->ib_capacity_dwords)
                ? NVMTL_PM4_ERR_OVERFLOW : NVMTL_PM4_ERR_STATE;
        pthread_mutex_unlock(&rt->lock);
        return est;
    }
    async_slot_reset_transient(s1);
    s1->ip = ip_first;
    memcpy(s1->ib_cpu, ib_first, dwords_first * sizeof(uint32_t));
    s1->ib_dwords = dwords_first;
    s1->wait_event = wait_event_first;
    s1->wait_value = wait_value_first;
    s1->signal_event = signal_event_first;
    s1->signal_value = signal_value_first;
    s1->on_complete = on_complete_first;
    s1->user = user_first;
    s1->status = NVMTL_PM4_OK;
    s1->submit_failed = 0;
    s1->submitted = 0;
    s1->seqno = 0;
    s1->enqueue_ns = mono_ns();
    s1->in_use = 1;

    async_slot_reset_transient(s2);
    s2->ip = ip_second;
    memcpy(s2->ib_cpu, ib_second, dwords_second * sizeof(uint32_t));
    s2->ib_dwords = dwords_second;
    s2->wait_event = chain_event;
    s2->wait_value = chain_value;
    s2->signal_event = signal_event_second;
    s2->signal_value = signal_value_second;
    s2->on_complete = on_complete_second;
    s2->user = user_second;
    s2->status = NVMTL_PM4_OK;
    s2->submit_failed = 0;
    s2->submitted = 0;
    s2->seqno = 0;
    s2->enqueue_ns = s1->enqueue_ns;
    s2->in_use = 1;

    rt->stats.submits += 2u;
    rt->stats.ib_dwords_total += dwords_first + dwords_second;

    const int can_submit_first = (rt->n_submitted == rt->count) &&
        (!s1->wait_event || nvmtl_native_event_value(s1->wait_event) >= s1->wait_value);
    if (can_submit_first) {
        uint64_t seq = 0;
        const int ok = rt->t.submit_ib(rt->t.ctx, rt->ctx_id, s1->ib_gpu_va, (uint32_t)s1->ib_dwords,
                                       s1->ip, &seq);
        s1->submitted = 1;
        s1->submit_ns = mono_ns();
        if (ok && seq) {
            s1->seqno = seq;
            if (out_seqno_first) *out_seqno_first = seq;
        } else {
            /* The first IB never reached hardware: fail the dependent second slot without submitting it. */
            s1->submit_failed = 1;
            s1->status = NVMTL_PM4_ERR_TRANSPORT;
            s2->submitted = 1;
            s2->submit_failed = 1;
            s2->status = NVMTL_PM4_ERR_TRANSPORT;
            s2->submit_ns = s1->submit_ns;
        }
        rt->n_submitted++;
        if (s2->submitted) rt->n_submitted++;
    } else {
        rt->stats.deferred += 2u;
    }
    rt->submit_epoch++;
    rt->count += 2u;
    pthread_cond_signal(&rt->cond_work);
    pthread_mutex_unlock(&rt->lock);
    return NVMTL_PM4_OK;
}

/* ---- poll / wait / stats --------------------------------------------------------------------------------------- */

int nvmtl_native_async_poll(nvmtl_native_async *rt, uint32_t *out_completed)
{
    if (out_completed) *out_completed = 0;
    if (!rt) return -1;
    int total = 0;
    for (;;) {
        pthread_mutex_lock(&rt->lock);
        (void)async_submit_pending_locked(rt);
        const int has_sub = rt->n_submitted > 0;
        pthread_mutex_unlock(&rt->lock);
        if (!has_sub) break;
        if (async_retire_one(rt, 0) <= 0) break;
        total++;
    }
    if (out_completed) *out_completed = (uint32_t)total;
    return total;
}

int nvmtl_native_async_wait(nvmtl_native_async *rt, uint64_t timeout_ns)
{
    if (!rt) return NVMTL_NATIVE_ASYNC_ERR_ARG;
    const uint64_t start = mono_ns();
    const int forever = (timeout_ns == NVMTL_NATIVE_ASYNC_WAIT_FOREVER);
    for (;;) {
        pthread_mutex_lock(&rt->lock);
        if (rt->count == 0) { pthread_mutex_unlock(&rt->lock); return 0; }
        const int has_deferred = rt->count > rt->n_submitted;
        if (has_deferred) (void)async_submit_pending_locked(rt);
        const int has_sub = rt->n_submitted > 0;
        pthread_mutex_unlock(&rt->lock);

        if (has_sub) {
            uint64_t slice = 2000000ull;
            if (!forever) {
                const uint64_t elapsed = mono_ns() - start;
                if (elapsed >= timeout_ns) return NVMTL_NATIVE_ASYNC_ERR_TIMEOUT;
                const uint64_t rem = timeout_ns - elapsed;
                if (rem < slice) slice = rem;
                if (timeout_ns == 0) slice = 0;
            }
            if (async_retire_one(rt, slice) > 0) continue;
            if (!forever && mono_ns() - start >= timeout_ns) return NVMTL_NATIVE_ASYNC_ERR_TIMEOUT;
        } else {
            if (!forever && timeout_ns == 0) return NVMTL_NATIVE_ASYNC_ERR_TIMEOUT;
            struct timespec ts;
            realtime_deadline_ms(&ts, 1);
            pthread_mutex_lock(&rt->lock);
            if (rt->count > 0) (void)pthread_cond_timedwait(&rt->cond_progress, &rt->lock, &ts);
            pthread_mutex_unlock(&rt->lock);
            if (!forever && mono_ns() - start >= timeout_ns) return NVMTL_NATIVE_ASYNC_ERR_TIMEOUT;
        }
    }
}

int nvmtl_native_async_drain_all(nvmtl_native_async *rt, uint64_t timeout_ns)
{
    return nvmtl_native_async_wait(rt, timeout_ns);
}

void nvmtl_native_async_stats_get(nvmtl_native_async *rt, nvmtl_native_async_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!rt) return;
    pthread_mutex_lock(&rt->lock);
    *out = rt->stats;
    pthread_mutex_unlock(&rt->lock);
}

uint32_t nvmtl_native_async_inflight(nvmtl_native_async *rt)
{
    if (!rt) return 0;
    pthread_mutex_lock(&rt->lock);
    const uint32_t n = rt->count;
    pthread_mutex_unlock(&rt->lock);
    return n;
}
