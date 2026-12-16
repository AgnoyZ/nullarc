/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_driver.h - Stage 2D: the opt-in NVMTLDriver native compute commit surface.
 *
 * Pure C declarations shared by NVMTLObjects.m / NVMTLEventSync.m (which record a command buffer's Set-0 compute
 * dispatches while still encoding the RADV command buffer as the fallback) and nvmtl_vk.c (which owns the lazily
 * opened nvmtl_native_async + nvmtl_pm4_phxn_c runtime and builds the real VMID B submission).
 *
 * DEFAULT BEHAVIOUR IS UNCHANGED: nothing here is called unless NVMTL_COMPUTE_BACKEND=native is set on a process
 * that is not excluded by nvmtl_compute_backend_excluded_process() (WindowServer, render/graphics/video processes).
 * When the env is unset, nvmtl_vk_native_optin_process() caches 0 and no native record is allocated, no runtime is
 * opened, no BO is created and no background thread starts.
 *
 * FAIL-CLOSED: a record starts as a candidate. Any ineligible op (texture, sampler, indirect dispatch, partial
 * tail, unbindable buffer, unsupported event, Wave64/unclassified pipeline) latches candidate = 0 with the first
 * reason. At commit, a refusal at classify/validate/VMID-gate/encode returns -1 so the existing RADV submission
 * runs with no native side effects; the exact fallback reason is counted in nvmtl_vk_compute_backend_counts().
 */
#ifndef NVMTL_NATIVE_DRIVER_H
#define NVMTL_NATIVE_DRIVER_H

#include <stdint.h>
#include <stddef.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_DRV_NATIVE_MAX_BUFS  32u
#define NVMTL_DRV_NATIVE_MAX_DISPS NVMTL_PM4_BATCH_MAX_DISPATCHES

typedef struct {
    const void *host;      /* CPU mapping of the Metal buffer slice, or NULL if not CPU-mapped */
    size_t      size;
    uint64_t    vmid_a;    /* RADV device address of the same slice: registered as poison, never named in the IB */
    int         bound;
} nvmtl_drv_native_buffer;

typedef struct {
    void    *pipeline;     /* nvk_pipeline* of the dispatch (opaque here) */
    uint32_t grid[3];      /* workgroup counts */
    uint32_t tg[3];        /* workgroup size */
    int      need_barrier; /* emit EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM before this dispatch */
    int      same_pipeline;
} nvmtl_drv_native_dispatch;

typedef struct nvmtl_drv_native_rec {
    int                 candidate;
    nvmtl_native_fallback why;
    nvmtl_drv_native_buffer  buf[NVMTL_DRV_NATIVE_MAX_BUFS];
    nvmtl_drv_native_dispatch disp[NVMTL_DRV_NATIVE_MAX_DISPS];
    uint32_t            n_disp;
    void               *wait_event;
    int                 has_wait;
    uint64_t            wait_value;
    int                 wait_satisfied;
    void               *signal_event;
    int                 has_signal;
    uint64_t            signal_value;
    int                 event_overflow;
    char                kernel[64];
} nvmtl_drv_native_rec;

typedef void (*nvmtl_drv_complete_fn)(void *user, uint64_t seqno, nvmtl_pm4_status status);

/* 1 when NVMTL_COMPUTE_BACKEND=native and this process is not in the hard exclusion set. Cached. */
int nvmtl_vk_native_optin_process(void);

/* Record lifecycle. rec_new returns NULL when the process is not opt-in (or out of memory). */
nvmtl_drv_native_rec *nvmtl_vk_native_rec_new(void);
void nvmtl_vk_native_rec_free(nvmtl_drv_native_rec *rec);

/* Latch the first ineligible-op reason. */
void nvmtl_vk_native_rec_note_ineligible(nvmtl_drv_native_rec *rec, nvmtl_native_fallback why);

/* Record a buffer bound at Metal buffer index `binding` (0..31). `host` is the CPU mapping of the bound slice. */
void nvmtl_vk_native_rec_note_buffer(nvmtl_drv_native_rec *rec, uint32_t binding, const void *host,
                                     size_t size, uint64_t vmid_a);

/* Record encodeSignalEvent / encodeWaitForEvent. `have_signaled`/`signaled` are the Metal event's current
 * signaledValue at record time. A wait not already satisfied by signaledValue or a promised prior native signal
 * fails closed (marks the record ineligible). */
void nvmtl_vk_native_rec_note_event(nvmtl_drv_native_rec *rec, int is_signal, void *event, uint64_t value,
                                    int have_signaled, uint64_t signaled);

/* Record one dispatch. Returns 0 when recorded, -1 when the dispatch made the command buffer ineligible. */
int nvmtl_vk_native_rec_record_dispatch(nvmtl_drv_native_rec *rec, void *pipeline,
                                        const uint32_t grid[3], const uint32_t tg[3], int need_barrier);

/* Try to submit the recorded command buffer through the native async runtime.
 * Returns 0 when the work was submitted natively (on_complete will be invoked later on the retirement thread),
 * or -1 when the caller must run the existing RADV submission. On -1 the exact fallback reason has been counted. */
int nvmtl_vk_native_commit(nvmtl_drv_native_rec *rec, nvmtl_drv_complete_fn on_complete, void *user);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_DRIVER_H */
