/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_runtime.c - Stage 2B: the transport-agnostic native commit.
 *
 * Offline only in this phase: nothing here opens a device. The transport is whatever vtable the caller supplied
 * (the mock in every test, the live PhxNativeABI in the driver once Phase 2 wires it), so the exact dwords and the
 * exact fence behaviour are asserted by tests/test_native_compute_backend.c with zero device access.
 *
 * See nvmtl_native_runtime.h for the commit order and nvmtl_native_vmid.h for the isolation contract.
 */
#include "nvmtl_native_runtime.h"

/* ---- lifecycle --------------------------------------------------------------------------------------------------- */

static void rt_stats_reset(nvmtl_native_rt_stats *s)
{
    if (s) memset(s, 0, sizeof *s);
}

/* ---- Stage 2C: the BO reuse pool ---------------------------------------------------------------------------------
 *
 * See nvmtl_native_runtime.h for the contract. The whole implementation is the bucket arithmetic plus two loops,
 * which is the point: a cache that needs its own allocator is a second source of leaks. */

uint32_t nvmtl_native_pool_bucket(uint64_t size)
{
    if (!size) return NVMTL_NATIVE_POOL_BUCKETS;
    uint32_t shift = NVMTL_NATIVE_POOL_MIN_SHIFT;
    uint64_t cap = 1ull << shift;
    while (cap < size) {
        if (shift >= NVMTL_NATIVE_POOL_MAX_SHIFT) return NVMTL_NATIVE_POOL_BUCKETS;
        shift++;
        cap <<= 1;
    }
    return shift - NVMTL_NATIVE_POOL_MIN_SHIFT;
}

uint64_t nvmtl_native_pool_bucket_bytes(uint32_t bucket)
{
    if (bucket >= NVMTL_NATIVE_POOL_BUCKETS) return 0;
    return 1ull << (NVMTL_NATIVE_POOL_MIN_SHIFT + bucket);
}

int nvmtl_native_pool_acquire(nvmtl_native_bo_pool *p, nvmtl_pm4_transport *t, uint64_t size,
                              uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    if (!p || !t || !t->bo_alloc || !handle || !gpu_va || !out_size) return -1;
    if (!size) return -1;

    const uint32_t bucket = nvmtl_native_pool_bucket(size);
    if (bucket < NVMTL_NATIVE_POOL_BUCKETS && p->n[bucket]) {
        const nvmtl_native_pool_bo *c = &p->bo[bucket][p->n[bucket] - 1u];
        *handle = c->handle;
        *gpu_va = c->gpu_va;
        *out_size = c->size;
        p->n[bucket]--;
        p->hits++;
        return 0;
    }

    /* Nothing cached: ask the transport for the bucket's capacity (not the exact request), so the BO this returns
     * lands in the same bucket a later release will cache it in. */
    const uint64_t want = (bucket < NVMTL_NATIVE_POOL_BUCKETS) ? nvmtl_native_pool_bucket_bytes(bucket) : size;
    uint32_t h = 0;
    uint64_t va = 0, got = 0;
    if (!t->bo_alloc(t->ctx, want, 256u, 0, &h, &va, &got) || !h || !va || !got) return -2;
    p->allocs++;
    p->misses++;
    *handle = h;
    *gpu_va = va;
    *out_size = got;
    return 0;
}

int nvmtl_native_pool_release(nvmtl_native_bo_pool *p, nvmtl_pm4_transport *t, uint32_t handle,
                              uint64_t gpu_va, uint64_t size)
{
    if (!p || !t || !t->bo_free || !handle) return -1;

    const uint32_t bucket = nvmtl_native_pool_bucket(size);
    if (bucket < NVMTL_NATIVE_POOL_BUCKETS && p->n[bucket] < NVMTL_NATIVE_POOL_MAX_BOS) {
        nvmtl_native_pool_bo *c = &p->bo[bucket][p->n[bucket]++];
        c->handle = handle;
        c->gpu_va = gpu_va;
        c->size = size;
        return 0;
    }
    /* Too big to pool, or the bucket is full: free rather than grow without bound. */
    p->evictions++;
    (void)t->bo_free(t->ctx, handle);
    return 1;
}

void nvmtl_native_pool_drain(nvmtl_native_bo_pool *p, nvmtl_pm4_transport *t)
{
    if (!p || !t || !t->bo_free) return;
    for (uint32_t b = 0; b < NVMTL_NATIVE_POOL_BUCKETS; b++) {
        for (uint32_t i = 0; i < p->n[b]; i++) {
            if (p->bo[b][i].handle) {
                (void)t->bo_free(t->ctx, p->bo[b][i].handle);
                p->frees++;
            }
            p->bo[b][i].handle = 0;
            p->bo[b][i].gpu_va = 0;
            p->bo[b][i].size = 0;
        }
        p->n[b] = 0;
    }
}

int nvmtl_native_rt_open(nvmtl_native_rt *rt, nvmtl_pm4_transport t, uint64_t va_low, uint64_t va_high,
                         uint64_t timeout_ns)
{
    if (!rt) return -1;
    memset(rt, 0, sizeof *rt);
    rt_stats_reset(&rt->stats);
    if (!t.bo_alloc || !t.bo_free || !t.ctx_create || !t.submit_ib || !t.wait_seq) return -1;

    rt->t = t;
    rt->timeout_ns = timeout_ns ? timeout_ns : 2000000000ull;
    nvmtl_native_arena_init(&rt->arena, va_low, va_high);
    nvmtl_native_poison_reset(&rt->poison);

    uint32_t ctx = 0;
    if (!t.ctx_create(t.ctx, &ctx)) return -1;
    rt->ctx_id = ctx;

    /* The IB BO: 64 KiB, 4 KiB aligned, GTT. The transport returns its GPU VA, which is inside the arena range by
     * construction. The CPU side of that BO is handed in by the caller through nvmtl_native_rt_set_ib: a test
     * passes its own array, the live adapter passes the IOConnectMapMemory64 pointer. Keeping the two separate is
     * what lets the mock capture by VA while a test still reads the exact bytes. */
    uint32_t handle = 0;
    uint64_t va = 0, size = 0;
    if (!t.bo_alloc(t.ctx, (uint64_t)NVMTL_NATIVE_RT_IB_DWORDS * 4u, 4096u, 0, &handle, &va, &size) ||
        !handle || !va || !size) {
        return -1;
    }
    rt->ib_handle = handle;
    rt->ib_gpu_va = va;
    rt->ib_capacity_dwords = (size_t)(size / 4u);
    if (rt->ib_capacity_dwords > NVMTL_NATIVE_RT_IB_DWORDS) rt->ib_capacity_dwords = NVMTL_NATIVE_RT_IB_DWORDS;
    if (!nvmtl_native_arena_add(&rt->arena, handle, va, size, NULL)) {
        (void)t.bo_free(t.ctx, handle);
        return -1;
    }
    rt->opened = 1;
    return 0;
}

void nvmtl_native_rt_close(nvmtl_native_rt *rt)
{
    if (!rt) return;
    if (rt->opened) {
        /* Ownership rule: a BO is in exactly one of {the pool's cache, the arena's live list}. Draining the pool
         * frees the cached ones; the loop below then frees the live ones (the IB BO and the table BO). Nothing is
         * freed twice because nothing is ever in both. */
        nvmtl_native_pool_drain(&rt->pool, &rt->t);
        for (uint32_t i = 0; i < rt->arena.n; i++) {
            /* Only what the runtime allocated. A zero-copy buffer belongs to the caller. */
            if (rt->arena.bo[i].live && rt->arena.bo[i].owned && rt->t.bo_free)
                (void)rt->t.bo_free(rt->t.ctx, rt->arena.bo[i].handle);
            rt->arena.bo[i].live = 0;
        }
        rt->opened = 0;
    }
    rt->ib = NULL;
    rt->ib_handle = 0;
    rt->ib_gpu_va = 0;
    rt->ib_capacity_dwords = 0;
    rt->n_stages = 0;
    rt->table_handle = 0;
    rt->table_gpu_va = 0;
    rt->table_size = 0;
    rt->table_cpu = NULL;
}

/* The IB's CPU storage is owned by the caller (a test's static array, or the driver's mapping of the IB BO). The
 * runtime writes the encoded dwords here; the transport is told the GPU VA, which is what actually reaches the
 * CP. Handing them in separately is what lets the mock capture by VA while a test still reads the bytes. */
void nvmtl_native_rt_set_ib(nvmtl_native_rt *rt, uint32_t *storage, size_t capacity_dwords)
{
    if (!rt) return;
    rt->ib = storage;
    if (capacity_dwords && capacity_dwords < rt->ib_capacity_dwords) rt->ib_capacity_dwords = capacity_dwords;
}

/* ---- staging ----------------------------------------------------------------------------------------------------- */

uint64_t nvmtl_native_rt_bda(const nvmtl_native_rt *rt, const void *host)
{
    if (!rt || !host) return 0;
    for (uint32_t i = 0; i < rt->n_stages; i++)
        if (rt->stage[i].host == host && rt->stage_bo[i].live) return rt->stage_bo[i].gpu_va;
    return 0;
}

static nvmtl_native_stage *rt_find_stage(nvmtl_native_rt *rt, const void *host)
{
    if (!rt || !host) return NULL;
    for (uint32_t i = 0; i < rt->n_stages; i++)
        if (rt->stage[i].host == host) return &rt->stage[i];
    return NULL;
}

int nvmtl_native_rt_stage(nvmtl_native_rt *rt, const nvmtl_native_stage *s)
{
    if (!rt || !s || !s->host || !s->size) return -1;
    if (!rt->opened) return -1;
    /* A native-backed buffer must name the VMID B address it already has; without one there is nothing to bind and
     * the reuse path below would otherwise accept it as "already staged". */
    if (s->is_native_backed && !s->native_va) return -1;

    /* Register the RADV address as poison FIRST, so it can never be admitted even if the arena range happens to
     * cover it. A host buffer with no RADV address (not yet placed) registers nothing. */
    if (s->vmid_a) {
        int overflow = 0;
        if (!nvmtl_native_poison_add(&rt->poison, s->vmid_a, (uint64_t)s->size, &overflow)) {
            if (overflow) return -1;   /* a full poison list must fall back, never run blind */
        }
    }

    /* Reuse an existing staging BO for the same host pointer and size. */
    nvmtl_native_stage *have = rt_find_stage(rt, s->host);
    if (have) {
        if (have->size != s->size) return -1;   /* a re-staged buffer of a different size is refused, not grown */
        have->input = s->input;
        have->output = s->output;
        if (s->vmid_a && !have->vmid_a) have->vmid_a = s->vmid_a;
        return 0;
    }

    if (rt->n_stages >= NVMTL_NATIVE_RT_MAX_STAGE) return -1;

    /* Stage 2C zero-copy: a buffer the Metal layer already allocated through the native transport is VMID B
     * memory. There is nothing to copy, so it gets an arena entry (which is what makes the address gate admit it)
     * and no staging BO. The arena entry is marked so the teardown knows not to free a BO it does not own. */
    if (s->is_native_backed) {
        if (!s->native_va) return -1;
        const uint32_t key = s->native_handle ? s->native_handle : 1u;
        if (!nvmtl_native_arena_add_owned(&rt->arena, key, s->native_va, (uint64_t)s->size, NULL, 0))
            return -2;
        rt->stage[rt->n_stages] = *s;
        memset(&rt->stage_bo[rt->n_stages], 0, sizeof rt->stage_bo[rt->n_stages]);
        rt->stage_bo[rt->n_stages].handle = s->native_handle;
        rt->stage_bo[rt->n_stages].gpu_va = s->native_va;
        rt->stage_bo[rt->n_stages].size = (uint64_t)s->size;
        rt->stage_bo[rt->n_stages].live = 1;
        rt->stage_bo[rt->n_stages].owned = 0;
        rt->n_stages++;
        rt->stats.zerocopy_binds++;
        return 0;
    }

    uint32_t handle = 0;
    uint64_t va = 0, size = 0;
    /* GTT + CPU accessible: the staging copy runs on the host, so the BO must be host-mapped. 256-byte aligned to
     * match the ISA rule and to keep the BDA pairs naturally aligned. */
    if (!rt->t.bo_alloc(rt->t.ctx, (uint64_t)s->size, 256u, 0, &handle, &va, &size) || !handle || !va || !size)
        return -2;
    if (!nvmtl_native_arena_add(&rt->arena, handle, va, size, NULL)) {
        (void)rt->t.bo_free(rt->t.ctx, handle);
        return -2;
    }

    nvmtl_native_bo *bo = nvmtl_native_arena_find(&rt->arena, handle);
    rt->stage[rt->n_stages] = *s;
    rt->stage_bo[rt->n_stages] = bo ? *bo : (nvmtl_native_bo){0};
    rt->stage_bo[rt->n_stages].handle = handle;
    rt->stage_bo[rt->n_stages].gpu_va = va;
    rt->stage_bo[rt->n_stages].size = size;
    rt->stage_bo[rt->n_stages].live = 1;
    rt->n_stages++;
    return 0;
}

/* The transport maps the BO's CPU pages; the mock does not model a map, so a test that wants to read the staged
 * bytes back sets the map through nvmtl_native_rt_set_stage_map. The runtime copies through it. */
void nvmtl_native_rt_set_stage_map(nvmtl_native_rt *rt, const void *host, void *map)
{
    if (!rt || !host) return;
    for (uint32_t i = 0; i < rt->n_stages; i++) {
        if (rt->stage[i].host != host) continue;
        rt->stage_bo[i].host = map;
        /* Mirror into the arena entry so nvmtl_native_arena_owner sees the same mapping. */
        nvmtl_native_bo *b = nvmtl_native_arena_find(&rt->arena, rt->stage_bo[i].handle);
        if (b) b->host = map;
        return;
    }
}

static void rt_stage_in(nvmtl_native_rt *rt)
{
    for (uint32_t i = 0; i < rt->n_stages; i++) {
        const nvmtl_native_stage *s = &rt->stage[i];
        /* Zero-copy: the buffer is already VMID B memory the GPU will read. A copy would move bytes from the
         * buffer to itself (or from a stale host view over it), so there is nothing to do. */
        if (s->is_native_backed) continue;
        if (!s->input || !s->host) continue;
        void *dst = rt->stage_bo[i].host;
        if (!dst) continue;   /* no map: the mock models the copy as a no-op, the live adapter always maps */
        size_t n = s->size < rt->stage_bo[i].size ? s->size : (size_t)rt->stage_bo[i].size;
        memcpy(dst, s->host, n);
        rt->stats.bytes_staged_in += n;
    }
}

static void rt_stage_out(nvmtl_native_rt *rt)
{
    for (uint32_t i = 0; i < rt->n_stages; i++) {
        const nvmtl_native_stage *s = &rt->stage[i];
        if (s->is_native_backed) continue;
        if (!s->output || !s->host) continue;
        const void *src = rt->stage_bo[i].host;
        if (!src) continue;
        size_t n = s->size < rt->stage_bo[i].size ? s->size : (size_t)rt->stage_bo[i].size;
        memcpy((void *)s->host, src, n);
        rt->stats.bytes_staged_out += n;
    }
}

/* ---- Stage 2C: the high window, the table map and zero-copy binding ------------------------------------------------ */

void nvmtl_native_rt_set_high_window(nvmtl_native_rt *rt, uint64_t high_low, uint64_t high_high)
{
    if (!rt) return;
    nvmtl_native_arena_set_high(&rt->arena, high_low, high_high);
}

void nvmtl_native_rt_set_table_map(nvmtl_native_rt *rt, uint32_t *map)
{
    if (rt) rt->table_cpu = map;
}

uint64_t nvmtl_native_rt_table_va(const nvmtl_native_rt *rt)
{
    return rt ? rt->table_gpu_va : 0;
}

int nvmtl_native_rt_bind_native(nvmtl_native_rt *rt, const void *host, size_t size, uint64_t native_va,
                                uint32_t native_handle, uint64_t vmid_a)
{
    nvmtl_native_stage s;
    memset(&s, 0, sizeof s);
    s.host = host;
    s.size = size;
    s.vmid_a = vmid_a;
    s.is_native_backed = 1;
    s.native_va = native_va;
    s.native_handle = native_handle;
    return nvmtl_native_rt_stage(rt, &s);
}

/* Acquire the descriptor-table BO if it does not exist yet.
 *
 * The BO is one page and comes from the pool, so the first Set-0 commit allocates it and every later one reuses
 * it. It is taken OUT of the pool's cache immediately (into the arena) so a pool drain can never free it while the
 * runtime still points at it; the arena's teardown frees it, exactly once.
 *
 * PLACEMENT. A 32-bit-pointer shader can only name 0xFFFF8000_xxxxxxxx, so the table must live in the high window
 * the kernel reported. This refuses when the window is unknown or the allocation landed outside it, which is the
 * only way a table can be both written and unreachable -- and the refusal routes the commit to radv instead of
 * faulting the ring. */
static nvmtl_pm4_status rt_ensure_table_bo(nvmtl_native_rt *rt)
{
    if (!rt) return NVMTL_PM4_ERR_ARG;
    if (rt->table_handle) {
        if ((uint32_t)(rt->table_gpu_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return NVMTL_PM4_ERR_STATE;
        return rt->table_cpu ? NVMTL_PM4_OK : NVMTL_PM4_ERR_STATE;
    }

    /* The 32-bit window must be known BEFORE the allocation, because the transport places the BO and a placement
     * outside the window cannot be undone by writing the table differently. */
    if (!rt->arena.have_high) return NVMTL_PM4_ERR_STATE;

    uint32_t h = 0;
    uint64_t va = 0, size = 0;
    const uint64_t want = (uint64_t)NVMTL_NATIVE_RT_TABLE_SLOTS * NVMTL_PM4_SET0_TABLE_ALIGN;
    if (nvmtl_native_pool_acquire(&rt->pool, &rt->t, want, &h, &va, &size) != 0)
        return NVMTL_PM4_ERR_TRANSPORT;
    if ((uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        (void)rt->t.bo_free(rt->t.ctx, h);   /* outside the window: give it straight back, never keep it */
        return NVMTL_PM4_ERR_STATE;
    }
    if (!nvmtl_native_arena_add(&rt->arena, h, va, size, NULL)) {
        (void)rt->t.bo_free(rt->t.ctx, h);
        return NVMTL_PM4_ERR_STATE;
    }
    rt->table_handle = h;
    rt->table_gpu_va = va;
    rt->table_size = size;
    rt->table_slots = (uint32_t)(size / NVMTL_PM4_SET0_TABLE_ALIGN);
    if (!rt->table_slots) rt->table_slots = 1;
    return rt->table_cpu ? NVMTL_PM4_OK : NVMTL_PM4_ERR_STATE;
}

/* Write one dispatch's table into `slot` of the (already placed) table BO, and point the dispatch at that slot.
 *
 * Each dispatch in a batch gets its OWN slot. That is not a nicety: two Set-0 dispatches in one IB can bind
 * different buffers -- the chained vecadd binds C as its A operand from step 1 on -- so a shared table would make
 * every step read the first step's bindings. Slot k lives at table_gpu_va + k*64, which is still inside the high
 * window because the whole BO is. */
static nvmtl_pm4_status rt_write_table_slot(nvmtl_native_rt *rt, nvmtl_pm4_set0_table *t, uint32_t slot)
{
    if (!rt || !t) return NVMTL_PM4_ERR_ARG;
    if (!rt->table_handle || !rt->table_cpu) return NVMTL_PM4_ERR_STATE;
    if (slot >= rt->table_slots) return NVMTL_PM4_ERR_OVERFLOW;
    if (t->ptr_sgprs == 1u && (uint32_t)(rt->table_gpu_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH)
        return NVMTL_PM4_ERR_STATE;

    const uint64_t slot_va = rt->table_gpu_va + (uint64_t)slot * NVMTL_PM4_SET0_TABLE_ALIGN;
    if (t->ptr_sgprs == 1u && (uint32_t)(slot_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return NVMTL_PM4_ERR_STATE;
    t->table_va = slot_va;

    const uint32_t need = nvmtl_pm4_set0_table_bytes(t->n_bindings);
    if (!need || need > NVMTL_PM4_SET0_TABLE_ALIGN) return NVMTL_PM4_ERR_OVERFLOW;
    uint8_t *dst = (uint8_t *)rt->table_cpu + (size_t)slot * NVMTL_PM4_SET0_TABLE_ALIGN;
    const nvmtl_pm4_status st = nvmtl_pm4_write_set0_table(t, dst, NVMTL_PM4_SET0_TABLE_ALIGN);
    if (st == NVMTL_PM4_OK) rt->stats.set0_tables_written++;
    return st;
}


/* ---- the address gate over one dispatch's BDA words --------------------------------------------------------------- */

static nvmtl_native_fallback rt_check_dispatch_addresses(const nvmtl_native_rt *rt,
                                                         const nvmtl_native_dispatch_rec *r)
{
    /* P1: an indirect dispatch names its argument buffer's VMID B GPU VA in the MEC DISPATCH_INDIRECT packet. Gate it
     * exactly like every other address: inside a live VMID B allocation, never a poisoned VMID A address, and
     * the 12-byte arguments region must actually fit inside the owning BO. */
    if (r->d.indirect) {
        const nvmtl_native_addr_verdict iv =
            nvmtl_native_check_address(&rt->arena, &rt->poison, r->d.indirect_va, 0);
        if (iv != NVMTL_NATIVE_ADDR_OK) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
        const nvmtl_native_bo *bo = nvmtl_native_arena_owner(&rt->arena, r->d.indirect_va);
        if (!bo || r->d.indirect_va < bo->gpu_va) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
        const uint64_t rem = bo->size - (r->d.indirect_va - bo->gpu_va);
        if ((uint64_t)r->d.indirect_offset > rem ||
            rem - (uint64_t)r->d.indirect_offset < (uint64_t)NVMTL_PM4_INDIRECT_ARGS_BYTES)
            return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
    }

    /* Stage 2C: a Set-0 dispatch names ONE address the shader will read -- the descriptor table -- and every
     * buffer address lives INSIDE the table the driver wrote. So the gate has two parts: the table's own address
     * must be VMID B (it is, by construction, but the check is what proves it), and every bound buffer in the
     * table must be VMID B too. A table is only as safe as the addresses in it. */
    if (r->set0.ptr_sgprs) {
        const nvmtl_native_addr_verdict tv =
            nvmtl_native_check_address(&rt->arena, &rt->poison, r->set0.table_va, 0);
        if (tv != NVMTL_NATIVE_ADDR_OK) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
        for (uint32_t i = 0; i < r->set0.n_bindings; i++) {
            const nvmtl_pm4_set0_binding *b = &r->set0.binding[i];
            if (!b->size_bytes) continue;
            const nvmtl_native_addr_verdict v =
                nvmtl_native_check_address(&rt->arena, &rt->poison, b->gpu_va, 0);
            if (v != NVMTL_NATIVE_ADDR_OK) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
        }
        return NVMTL_NATIVE_OK;
    }

    /* Only the leading 64-bit BDA pairs are addresses the encoder split from pointers. The rest of user_data is
     * scalars (a count, a stride), which the whole-IB poison scan covers without mistaking them for addresses. */
    if (!r->n_bda_user_data) return NVMTL_NATIVE_OK;
    if (r->n_bda_user_data > r->d.n_user_data) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
    if (r->n_bda_user_data & 1u) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
    for (uint32_t i = 0; i + 1 < r->n_bda_user_data; i += 2) {
        const uint64_t va = (uint64_t)r->d.user_data[i] | ((uint64_t)r->d.user_data[i + 1] << 32);
        /* A zero BDA is legal only where the caller meant "no buffer"; the encoder already refused a null it
         * needed. allow_zero = 1 keeps a legitimately absent optional binding encodable. */
        const nvmtl_native_addr_verdict v = nvmtl_native_check_address(&rt->arena, &rt->poison, va, 1);
        if (v != NVMTL_NATIVE_ADDR_OK) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
    }
    return NVMTL_NATIVE_OK;
}

/* ---- commit ------------------------------------------------------------------------------------------------------ */

void nvmtl_native_rt_note_fallback(nvmtl_native_rt *rt, nvmtl_native_fallback why)
{
    if (!rt) return;
    rt->stats.radv_fallbacks++;
    if (why < NVMTL_NATIVE_FALLBACK_REASON_COUNT) rt->stats.fallback_reason[why]++;
    if (why == NVMTL_NATIVE_FALLBACK_VMID_LEAK) rt->stats.vmid_refusals++;
}

nvmtl_pm4_status nvmtl_native_rt_commit(nvmtl_native_rt *rt, const nvmtl_native_dispatch_rec *dispatches,
                                        uint32_t n_dispatches, size_t *out_ib_dwords)
{
    if (out_ib_dwords) *out_ib_dwords = 0;
    if (!rt || !rt->opened) return NVMTL_PM4_ERR_STATE;
    if (!dispatches || n_dispatches == 0) return NVMTL_PM4_ERR_ARG;
    if (n_dispatches > NVMTL_NATIVE_RT_MAX_DISPATCH) return NVMTL_PM4_ERR_ARG;
    if (!rt->ib || rt->ib_capacity_dwords < 2) return NVMTL_PM4_ERR_STATE;

    rt->stats.commits++;

    /* 1. Every dispatch must be encodable before anything is written or copied. A Set-0 dispatch is validated by
     *    the Set-0 validator, which rebuilds its user data from the table and then runs the Stage 1C rules over
     *    the result, so the RSRC2 agreement is checked against the words that will actually be emitted. */
    for (uint32_t i = 0; i < n_dispatches; i++) {
        const int is_set0 = dispatches[i].set0.ptr_sgprs != 0;
        const nvmtl_pm4_status v = is_set0
            ? nvmtl_pm4_set0_validate(&(nvmtl_pm4_set0_dispatch){ .d = dispatches[i].d,
                                                                  .table = dispatches[i].set0 })
            : nvmtl_pm4_stage1c_validate(&dispatches[i].d);
        if (v != NVMTL_PM4_OK) {
            nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* 2. Place the descriptor-table BO if any dispatch needs one. Placement is separate from content: the table
     *    is written per dispatch, just before its own encode, because two Set-0 dispatches in one batch may bind
     *    different buffers. What every dispatch in the commit shares is the BO's ADDRESS, which is what the gate
     *    below needs. */
    int have_set0 = 0;
    for (uint32_t i = 0; i < n_dispatches; i++)
        if (dispatches[i].set0.ptr_sgprs) { have_set0 = 1; break; }
    if (have_set0) {
        const nvmtl_pm4_status ts = rt_ensure_table_bo(rt);
        if (ts != NVMTL_PM4_OK) {
            nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* 3. The address gate over every BDA word, and over the table and its bound buffers for a Set-0 dispatch. */
    for (uint32_t i = 0; i < n_dispatches; i++) {
        nvmtl_native_dispatch_rec probe = dispatches[i];
        if (probe.set0.ptr_sgprs) probe.set0.table_va = rt->table_gpu_va;
        const nvmtl_native_fallback why = rt_check_dispatch_addresses(rt, &probe);
        if (why != NVMTL_NATIVE_OK) {
            nvmtl_native_rt_note_fallback(rt, why);
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* 4. Inputs host -> VMID B. A zero-copy buffer is already there and is skipped inside. */
    rt_stage_in(rt);

    /* 5. Encode the batch into the IB. */
    nvmtl_pm4_batch b;
    nvmtl_pm4_status st = nvmtl_pm4_batch_begin(&b, rt->ib, rt->ib_capacity_dwords);
    if (st != NVMTL_PM4_OK) { nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING); return st; }

    for (uint32_t i = 0; i < n_dispatches; i++) {
        if (dispatches[i].set0.ptr_sgprs) {
            nvmtl_pm4_set0_table t = dispatches[i].set0;
            /* Slot i, so every dispatch in the batch gets its own table. A chained batch binds a different buffer
             * each step, and a shared table would make every step read step 0's bindings. */
            st = rt_write_table_slot(rt, &t, i);
            if (st == NVMTL_PM4_OK) {
                nvmtl_pm4_set0_dispatch sd;
                memset(&sd, 0, sizeof sd);
                sd.d = dispatches[i].d;
                sd.table = t;
                st = nvmtl_pm4_batch_append_dispatch_set0(&b, &sd, dispatches[i].need_barrier,
                                                          dispatches[i].same_pipeline);
                if (st == NVMTL_PM4_OK) rt->stats.set0_dispatches++;
            }
        } else {
            nvmtl_pm4_bda_dispatch d;
            memset(&d, 0, sizeof d);
            d.d = dispatches[i].d;
            d.need_barrier = dispatches[i].need_barrier;
            d.same_pipeline = dispatches[i].same_pipeline;
            st = nvmtl_pm4_batch_append_dispatch_bda(&b, &d, d.need_barrier);
        }
        if (st != NVMTL_PM4_OK) {
            nvmtl_pm4_batch_abort(&b);
            nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return st == NVMTL_PM4_ERR_OVERFLOW ? st : NVMTL_PM4_ERR_STATE;
        }
    }

    size_t ib_dwords = 0;
    st = nvmtl_pm4_batch_end(&b, &ib_dwords);   /* runs the CP packet-walk gate over the whole IB */
    if (st != NVMTL_PM4_OK) {
        nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return st;
    }

    /* 5. The whole-IB poison scan: the last line of defence. It does not trust step 2; it reads the dwords the
     *    encoder actually emitted and refuses if a VMID A address survived into the stream. */
    {
        size_t bad_at = 0;
        if (nvmtl_native_ib_scan_poison(rt->ib, ib_dwords, &rt->poison, &bad_at)) {
            nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_VMID_LEAK);
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* 6. ONE submit, one fence. */
    uint64_t seqno = 0;
    if (!rt->t.submit_ib(rt->t.ctx, rt->ctx_id, rt->ib_gpu_va, (uint32_t)ib_dwords, NVMTL_PM4_IP_COMPUTE, &seqno)) {
        nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
        return NVMTL_PM4_ERR_TRANSPORT;
    }
    int retired = 0;
    if (!rt->t.wait_seq(rt->t.ctx, seqno, rt->timeout_ns, &retired) || !retired) {
        nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
        return NVMTL_PM4_ERR_TRANSPORT;
    }

    /* 7. Outputs VMID B -> host, so the CPU map and any later RADV pass see the same bytes. */
    rt_stage_out(rt);

    rt->stats.native_submits++;
    rt->stats.dispatches_native += n_dispatches;
    for (uint32_t i = 0; i < n_dispatches; i++)
        if (dispatches[i].d.indirect) rt->stats.dispatches_indirect++;
    if (out_ib_dwords) *out_ib_dwords = ib_dwords;
    return NVMTL_PM4_OK;
}
