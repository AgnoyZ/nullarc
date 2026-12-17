/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_runtime.h - Stage 2B: the runtime ops that turn one eligible compute command buffer into one
 * VMID-B IB, submit it, and make the result coherent with the host.
 *
 * WHAT THIS IS. Stage 2 Phase 1 proved the batch encoder and the per-command-buffer eligibility state machine
 * offline. Stage 2B adds the two things a driver needs to actually run one: a place for the work to live (the
 * VMID B arena) and a rule for getting data in and out of it (staged copies, nvmtl_native_vmid.h). Everything here
 * is transport-agnostic: the SAME code drives the in-memory mock (tests) and the live PhxNativeABI (driver), so
 * the bytes a test asserts on are the bytes the driver would submit.
 *
 * THE COMMIT, in order. Nothing is submitted until every step has passed:
 *
 *   1. every dispatch is validated by nvmtl_pm4_stage1c_validate (wave32, s_endpgm, alignment, USER_SGPR);
 *   2. every declared 64-bit BDA pair is checked against the VMID B arena and the VMID A poison set
 *      (nvmtl_native_check_address) -- a poison address is a REFUSAL with NVMTL_NATIVE_FALLBACK_VMID_LEAK;
 *   3. inputs are copied host -> VMID B staging BOs;
 *   4. the batch is encoded into the IB BO by the Stage 2 batch engine;
 *   5. the mandatory CP packet walk (nvmtl_pm4_validate_ib) AND the whole-IB poison scan run over the emitted
 *      dwords -- this is the last line of defence and it does not trust step 2;
 *   6. the IB is submitted ONCE through the transport and the fence is waited on;
 *   7. outputs are copied VMID B -> host, so the CPU map and any later RADV pass see the same bytes.
 *
 * A refusal at 1, 2, 4 or 5 submits NOTHING and leaves the caller free to fall back to radv with no cleanup.
 * A failure at 6 or 7 is NVMTL_PM4_ERR_TRANSPORT and the caller must not retry the same IB.
 *
 * Default behaviour is unchanged: a runtime is only ever opened by a caller that has already decided native is
 * active (NVMTL_COMPUTE_BACKEND=native on an eligible process). This file opens no device on its own.
 *
 * Pure C: no Vulkan, no IOKit, no Objective-C. Compiles under ASan/UBSan and is driven by
 * tests/test_native_compute_backend.c against the mock transport.
 */
#ifndef NVMTL_NATIVE_RUNTIME_H
#define NVMTL_NATIVE_RUNTIME_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "nvmtl_pm4_compute.h"
#include "nvmtl_native_vmid.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_NATIVE_RT_MAX_STAGE    16u
#define NVMTL_NATIVE_RT_IB_DWORDS    16384u   /* 64 KiB: a 256-dispatch batch needs ~9.5 KiB */
#define NVMTL_NATIVE_RT_MAX_DISPATCH NVMTL_PM4_BATCH_MAX_DISPATCHES

/* Stage 2C: how many 64-byte descriptor tables the table BO holds. One per dispatch in a batch, because two
 * dispatches in the same IB may bind different buffers and therefore need different tables. Sized to the encoder's
 * 256-dispatch cap so a full batch never has to grow the BO mid-commit. */
#define NVMTL_NATIVE_RT_TABLE_SLOTS   NVMTL_PM4_BATCH_MAX_DISPATCHES

/* ---- Stage 2C: the VMID B BO reuse pool ---------------------------------------------------------------------------
 *
 * Every commit used to allocate its staging BOs once and keep them, which is fine for one command buffer and wrong
 * for a stream of them: a Metal app that submits 60 command buffers a second through the native path would either
 * grow the staging table until it is full or pay a bo_alloc/bo_free per submit. The pool is the fix, and it is
 * deliberately small and dumb:
 *
 *   - a BO is bucketed by the next power of two at or above its size, so a 16 KiB buffer and a 20 KiB buffer share
 *     one bucket and a 4-byte buffer does not cost a 16 KiB allocation;
 *   - a released BO goes back to its bucket, and an acquire of that bucket reuses it, so the steady state is zero
 *     allocations after the first few commits;
 *   - the pool is BOUNDED. NVMTL_NATIVE_POOL_MAX_BOS BOs in total and NVMTL_NATIVE_POOL_BUCKETS buckets; a release
 *     into a full pool frees the BO instead of caching it, so a burst of large buffers cannot pin memory;
 *   - teardown frees every cached BO exactly once, which is what makes the ASan run report zero leaks.
 *
 * The pool never owns the IB BO and never owns a zero-copy buffer: those are the runtime's own and the caller's
 * respectively, and freeing either here would be a use-after-free. `nvmtl_native_pool_release` therefore takes a
 * flag saying whether the caller wants the BO back in the pool or actually freed. */
#define NVMTL_NATIVE_POOL_BUCKETS    9u     /* shifts 12..20, so the largest bucket is 1 MiB */
#define NVMTL_NATIVE_POOL_MAX_BOS    32u
#define NVMTL_NATIVE_POOL_MIN_SHIFT  12u    /* 4 KiB: the smallest bucket, one page */
#define NVMTL_NATIVE_POOL_MAX_SHIFT  20u    /* 1 MiB: the largest bucket; a bigger request is not pooled */

typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;      /* the size the transport actually returned */
} nvmtl_native_pool_bo;

typedef struct {
    nvmtl_native_pool_bo bo[NVMTL_NATIVE_POOL_BUCKETS][NVMTL_NATIVE_POOL_MAX_BOS];
    uint32_t             n[NVMTL_NATIVE_POOL_BUCKETS];
    uint64_t             allocs;      /* BOs the pool had to allocate from the transport */
    uint64_t             hits;        /* acquires served from a bucket */
    uint64_t             misses;      /* acquires that allocated */
    uint64_t             evictions;   /* releases that freed instead of caching (bucket or pool full) */
    uint64_t             frees;       /* BOs freed at teardown */
} nvmtl_native_bo_pool;

/* Which bucket a request of `size` bytes lands in, or NVMTL_NATIVE_POOL_BUCKETS when it is too big to pool. */
uint32_t nvmtl_native_pool_bucket(uint64_t size);

/* The bucket's capacity in bytes (1 << (MIN_SHIFT + bucket)). */
uint64_t nvmtl_native_pool_bucket_bytes(uint32_t bucket);

/* Take a BO of at least `size` bytes. Reuses a cached one when the bucket has one, otherwise allocates through the
 * transport. `out_size` receives the BO's real size. Returns 0 on success, -1 on a bad argument, -2 when the
 * transport refused. */
int nvmtl_native_pool_acquire(nvmtl_native_bo_pool *p, nvmtl_pm4_transport *t, uint64_t size,
                              uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size);

/* Give a BO back. When the pool can cache it, it does and the transport is not called; otherwise the BO is freed.
 * Returns 0 when the BO was cached, 1 when it was freed, -1 on a bad argument. */
int nvmtl_native_pool_release(nvmtl_native_bo_pool *p, nvmtl_pm4_transport *t, uint32_t handle,
                              uint64_t gpu_va, uint64_t size);

/* Free every cached BO. Idempotent: a second call frees nothing. */
void nvmtl_native_pool_drain(nvmtl_native_bo_pool *p, nvmtl_pm4_transport *t);

/* One host buffer staged across the VMID boundary. `host` is the CPU map the Metal layer already holds
 * (nvk_buffer.map for a Shared buffer); `vmid_a` is the RADV address of that same buffer, registered as poison so
 * a stale address can never reach the IB.
 *
 * Stage 2C adds `is_native_backed`: when set, the buffer is ALREADY a VMID B allocation (the Metal layer allocated
 * it through the native transport, so its bytes are already where the GPU will read them) and the runtime binds it
 * directly. No host -> VMID B staging copy runs, which is the zero-copy path. `native_va` is its GPU address and
 * `native_handle` its transport handle; the runtime does not free it, because it did not allocate it. */
typedef struct {
    const void *host;
    size_t      size;
    uint64_t    vmid_a;
    int         input;    /* copy host -> VMID B before the submit */
    int         output;   /* copy VMID B -> host after the fence */

    /* Stage 2C zero-copy. is_native_backed = 1 means the buffer is already VMID B; the two fields below say where.
     * A native-backed buffer ignores input/output (there is nothing to copy) and is never freed by the runtime. */
    int         is_native_backed;
    uint64_t    native_va;
    uint32_t    native_handle;
} nvmtl_native_stage;

/* One dispatch to commit: the encoder's own description plus the count of LEADING user-data words that are
 * 64-bit BDA pairs. The runtime checks exactly those against the arena; the whole-IB scan covers the rest.
 *
 * Stage 2C: `set0` is the descriptor-table description for a shape-(B) dispatch. When `set0.ptr_sgprs` is non-zero
 * the record is a Set-0 dispatch: the runtime rebuilds its user data from the table, writes the table through the
 * table BO's CPU mapping before the submit, and checks the table's address against the arena exactly as it checks
 * a BDA. When it is zero the record is the Stage 1C/2 BDA dispatch and `n_bda_user_data` applies. */
typedef struct {
    nvmtl_pm4_stage1c_dispatch d;
    uint32_t                   n_bda_user_data;   /* even; the first N words are N/2 64-bit addresses */
    int                        need_barrier;      /* emit EVENT_WRITE + ACQUIRE_MEM before this dispatch */
    int                        same_pipeline;     /* the Stage 2 fast path, verified by the encoder */

    nvmtl_pm4_set0_table       set0;              /* used when set0.ptr_sgprs != 0 */
} nvmtl_native_dispatch_rec;

typedef struct {
    uint64_t commits;                                  /* commit() calls that reached the encode */
    uint64_t native_submits;                           /* IB submissions made */
    uint64_t radv_fallbacks;                           /* commits refused before any submit */
    uint64_t fallback_reason[NVMTL_NATIVE_FALLBACK_REASON_COUNT];
    uint64_t vmid_refusals;                            /* refused by the address gate or the IB scan */
    uint64_t dispatches_native;
    uint64_t bytes_staged_in;
    uint64_t bytes_staged_out;
    /* Stage 2C. */
    uint64_t set0_dispatches;                          /* dispatches encoded from a descriptor table */
    uint64_t set0_tables_written;                      /* tables written into a VMID B BO */
    uint64_t zerocopy_binds;                           /* buffers bound with no staging copy */
    uint64_t bytes_staged_in_saved;                    /* the copy volume the zero-copy path avoided */
    uint64_t dispatches_indirect;                      /* P1: dispatches encoded as DISPATCH_INDIRECT */
} nvmtl_native_rt_stats;

typedef struct {
    /* The transport, by value: the caller hands in mock ops or the live PhxNativeABI ops. */
    nvmtl_pm4_transport t;
    uint32_t            ctx_id;

    nvmtl_native_arena  arena;
    nvmtl_native_poison poison;

    /* Staging, one VMID B BO per staged host buffer, allocated once and reused across commits. */
    nvmtl_native_stage  stage[NVMTL_NATIVE_RT_MAX_STAGE];
    nvmtl_native_bo     stage_bo[NVMTL_NATIVE_RT_MAX_STAGE];
    uint32_t            n_stages;

    /* The IB BO. */
    uint32_t           *ib;
    uint32_t            ib_handle;
    uint64_t            ib_gpu_va;
    size_t              ib_capacity_dwords;

    /* Stage 2C: the BO reuse pool and the descriptor-table BO. The table BO is allocated from the pool on the
     * first Set-0 commit and kept, because its address is baked into the extracted header's window rule and
     * because re-pointing it every commit would defeat the reuse the pool exists for.
     *
     * ONE BO, MANY TABLES. A batch of N Set-0 dispatches needs N different tables: two dispatches in the same IB
     * may bind different buffers (the chained vecadd binds C as its A operand from step 1 on), so they cannot
     * share one 48-byte table. The BO therefore holds NVMTL_NATIVE_RT_TABLE_SLOTS tables at 64-byte stride, and a
     * dispatch names the slot it owns. A commit that needs more slots than the BO holds grows the BO once, in
     * place, by asking the pool for a larger one. */
    nvmtl_native_bo_pool pool;
    uint32_t            table_handle;
    uint64_t            table_gpu_va;
    uint64_t            table_size;
    uint32_t           *table_cpu;      /* the table BO's CPU mapping, set by nvmtl_native_rt_set_table_map */
    uint32_t            table_slots;    /* how many 64-byte tables the current BO holds */

    uint64_t            timeout_ns;
    int                 opened;

    nvmtl_native_rt_stats stats;
} nvmtl_native_rt;

/* Open the runtime over a transport: allocate the context and the IB BO, and learn the arena range the kernel
 * reports. `va_low`/`va_high` are the GPUVA window the transport's BOs are placed in (0/0 when the transport does
 * not report one, in which case the arena accepts any address the transport hands back). Returns 0 on success. */
int nvmtl_native_rt_open(nvmtl_native_rt *rt, nvmtl_pm4_transport t, uint64_t va_low, uint64_t va_high,
                         uint64_t timeout_ns);

/* Free every BO the runtime allocated and close it. Safe on a never-opened or already-closed runtime. */
void nvmtl_native_rt_close(nvmtl_native_rt *rt);

/* Hand the runtime the IB's CPU storage (a test's array, or the driver's mapping of the IB BO). The transport is
 * told the GPU VA from bo_alloc; this is where the encoder writes the dwords that VA names. `capacity_dwords`
 * may only shrink the runtime's own capacity. Call it after open(), before the first commit. */
void nvmtl_native_rt_set_ib(nvmtl_native_rt *rt, uint32_t *storage, size_t capacity_dwords);

/* Stage one host buffer across the boundary. Allocates (or reuses) a VMID B BO of `size` bytes, registers the
 * buffer's RADV address as poison, and remembers the mapping. Returns 0 on success, -1 on a bad argument or a
 * full staging table, -2 when the transport refused the BO. */
int nvmtl_native_rt_stage(nvmtl_native_rt *rt, const nvmtl_native_stage *s);

/* The VMID B address for a staged host buffer, or 0 when it is not staged. This is the ONLY way a caller learns
 * an address it may put in user_data; it never returns a VMID A address. */
uint64_t nvmtl_native_rt_bda(const nvmtl_native_rt *rt, const void *host);

/* Attach the CPU mapping of a staged BO (what the live transport's IOConnectMapMemory64 returns, and what a test
 * supplies so it can read back the staged bytes). Without a mapping the staging copies are no-ops and the commit
 * still runs, which is what lets a bytes-only test skip the copy. */
void nvmtl_native_rt_set_stage_map(nvmtl_native_rt *rt, const void *host, void *map);

/* Stage 2C: report the kernel's high GPUVM window (PHXN_SEL_QUERYINFO va_high_first..va_high_last). A 32-bit
 * descriptor-set pointer can only name an address in this window, so without it the runtime refuses to place a
 * descriptor table and every Set-0 commit falls back to radv. Call after open(), before the first commit. */
void nvmtl_native_rt_set_high_window(nvmtl_native_rt *rt, uint64_t high_low, uint64_t high_high);

/* Stage 2C: attach the descriptor-table BO's CPU mapping. The runtime allocates the table BO from the pool on the
 * first Set-0 commit; this is where its bytes get written. Without a mapping a Set-0 commit is refused (the table
 * would never reach the GPU), which is the safe direction. */
void nvmtl_native_rt_set_table_map(nvmtl_native_rt *rt, uint32_t *map);

/* Stage 2C: the descriptor-table BO's GPU address, or 0 when no Set-0 commit has allocated one yet. A caller uses
 * this to fill nvmtl_pm4_set0_table::table_va before the commit; the runtime overwrites it with the same value, so
 * a caller that leaves it zero still gets a correct table. */
uint64_t nvmtl_native_rt_table_va(const nvmtl_native_rt *rt);

/* Stage 2C: a buffer that is ALREADY a VMID B allocation, bound with no staging copy. The runtime records the
 * buffer's address in the arena (so the address gate admits it), registers the RADV address as poison, and never
 * frees the BO: the caller allocated it and the caller frees it. Returns 0 on success, -1 on a bad argument or a
 * full staging table, -2 when the address is outside the arena. */
int nvmtl_native_rt_bind_native(nvmtl_native_rt *rt, const void *host, size_t size, uint64_t native_va,
                                uint32_t native_handle, uint64_t vmid_a);

/* Commit one command buffer's dispatches. Validates, stages inputs, encodes, gates (CP walk + poison scan),
 * submits once and waits, then drains outputs. `out_ib_dwords` (optional) receives the encoded length. Returns
 * NVMTL_PM4_OK on a retired submission, or the refusal; see the file comment for what each means. */
nvmtl_pm4_status nvmtl_native_rt_commit(nvmtl_native_rt *rt, const nvmtl_native_dispatch_rec *dispatches,
                                        uint32_t n_dispatches, size_t *out_ib_dwords);

/* Fold a refused commit's reason into the counters, so a live run can prove why a buffer stayed on radv. */
void nvmtl_native_rt_note_fallback(nvmtl_native_rt *rt, nvmtl_native_fallback why);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RUNTIME_H */
