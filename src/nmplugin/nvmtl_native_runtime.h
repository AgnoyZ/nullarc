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

/* One host buffer staged across the VMID boundary. `host` is the CPU map the Metal layer already holds
 * (nvk_buffer.map for a Shared buffer); `vmid_a` is the RADV address of that same buffer, registered as poison so
 * a stale address can never reach the IB. */
typedef struct {
    const void *host;
    size_t      size;
    uint64_t    vmid_a;
    int         input;    /* copy host -> VMID B before the submit */
    int         output;   /* copy VMID B -> host after the fence */
} nvmtl_native_stage;

/* One dispatch to commit: the encoder's own description plus the count of LEADING user-data words that are
 * 64-bit BDA pairs. The runtime checks exactly those against the arena; the whole-IB scan covers the rest. */
typedef struct {
    nvmtl_pm4_stage1c_dispatch d;
    uint32_t                   n_bda_user_data;   /* even; the first N words are N/2 64-bit addresses */
    int                        need_barrier;      /* emit EVENT_WRITE + ACQUIRE_MEM before this dispatch */
    int                        same_pipeline;     /* the Stage 2 fast path, verified by the encoder */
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
