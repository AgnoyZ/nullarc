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
 * FAIL-CLOSED: a record starts as a candidate. Any ineligible op (texture, sampler, an invalid/unmapped indirect
 * descriptor, partial tail, unbindable buffer, unsupported event, Wave64/unclassified pipeline) latches
 * candidate = 0 with the first reason. At commit, a refusal at classify/validate/VMID-gate/encode returns -1 so
 * the existing RADV submission runs with no native side effects; the exact fallback reason is counted in
 * nvmtl_vk_compute_backend_counts() / nvmtl_vk_native_compute_stats(). P1 adds the native PKT3_DISPATCH_INDIRECT
 * path for a valid zero-copy indirect args buffer; invalid indirect descriptors still fall back with reason
 * NVMTL_NATIVE_FALLBACK_INDIRECT.
 */
#ifndef NVMTL_NATIVE_DRIVER_H
#define NVMTL_NATIVE_DRIVER_H

#include <stdint.h>
#include <stddef.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_tex.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_DRV_NATIVE_MAX_BUFS  32u
#define NVMTL_DRV_NATIVE_MAX_TEX   32u
#define NVMTL_DRV_NATIVE_MAX_SAMPS 16u
#define NVMTL_DRV_NATIVE_MAX_DISPS NVMTL_PM4_BATCH_MAX_DISPATCHES

/* P1: the push-constant member bits an indirect dispatch may read. metal2vulkan's 12-word
 * `metal2vulkan_dispatch_region` block is {threads[0..2], thread_base[0..2], group_base[0..2], groups[0..2]}.
 * An indirect dispatch's grid lives only on the GPU, so the driver cannot fill threads[0..2] (bits 0..2) or
 * groups[9..11] (bits 9..11). thread_base/group_base (bits 3..8) are zero for a whole-grid dispatch and safe. A
 * pipeline that reads any grid-derived member fails closed to RADV for an indirect dispatch. */
#define NVMTL_DRV_NATIVE_PC_INDIRECT_MASK 0x000001F8u

typedef struct {
    const void *host;      /* CPU mapping of the Metal buffer slice, or NULL if not CPU-mapped */
    size_t      size;
    uint64_t    vmid_a;    /* RADV device address of the same slice: registered as poison, never named in the IB */
    int         bound;

    /* P0 zero-copy (nvmtl_native_buf_coh.h). When native_buf is non-NULL the slice also has a persistent VMID B
     * BO; native_host / native_va / native_handle describe that slice and the runtime binds it with
     * is_native_backed = 1, copying nothing. vmid_a is still the RADV address of the same slice and stays
     * registered as poison. native_buf == NULL keeps the staged host <-> VMID B path. */
    void       *native_buf;
    const void *native_host;
    uint64_t    native_va;
    uint32_t    native_handle;
} nvmtl_drv_native_buffer;

/* P2: one bound plain 2D non-array 1-mip 1-sample texture recorded at Metal index 0..31.
 * `vk_image` / `vk_queue` point to the live nvk_image / nvk_queue for CPU staging read/write across the RADV
 * optimal-tiled image; `metal_tex` is the opaque NVMTLTexture* retained during native flight so storage writes
 * can drain safely on retirement. */
typedef struct {
    void                  *vk_image;        /* nvk_image* (opaque here) */
    void                  *vk_queue;        /* nvk_queue* (opaque here) */
    void                  *metal_tex;       /* opaque NVMTLTexture* for retain across async flight */
    nvmtl_gfx11_tex_format format;
    uint32_t               width;
    uint32_t               height;
    uint32_t               row_pitch_bytes; /* 256B-aligned linear row pitch */
    int                    bound;
} nvmtl_drv_native_texture;

/* P2: one bound eligible simple sampler recorded at Metal index 0..15. */
typedef struct {
    nvmtl_gfx11_sampler_desc desc;
    int                      bound;
} nvmtl_drv_native_sampler;

typedef struct {
    void    *pipeline;     /* nvk_pipeline* of the dispatch (opaque here) */
    uint32_t grid[3];      /* workgroup counts (zero for an indirect dispatch) */
    uint32_t tg[3];        /* workgroup size */
    int      need_barrier; /* emit EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM before this dispatch */
    int      same_pipeline;

    /* P1 indirect dispatch (P1: PKT3_DISPATCH_INDIRECT). When `indirect` is non-zero, `grid` is zero and the CP
     * reads the 3 x uint32 MTLDispatchThreadgroupsIndirectArguments at indirect_va + indirect_offset. The args
     * buffer is always a P0 persistent VMID B zero-copy BO; a missing/unmapped/unaligned/OOB descriptor is
     * refused at record time and the whole command buffer falls back to RADV. */
    int         indirect;
    void       *indirect_native_buf;   /* opaque nvmtl_native_buf*: coherence reference + dedup */
    const void *indirect_native_host;  /* VMID B CPU map */
    uint64_t    indirect_va;           /* VMID B BO base GPUVA (MEC DISPATCH_INDIRECT effective VA base) */
    uint64_t    indirect_size;         /* logical MTLBuffer length in bytes */
    uint64_t    indirect_vmid_a;       /* RADV address of the same buffer: poison, never named in the IB */
    uint32_t    indirect_handle;       /* VMID B BO handle */
    uint32_t    indirect_offset;       /* byte offset of the args inside the buffer */
} nvmtl_drv_native_dispatch;

typedef struct nvmtl_drv_native_rec {
    int                 candidate;
    nvmtl_native_fallback why;
    nvmtl_drv_native_buffer  buf[NVMTL_DRV_NATIVE_MAX_BUFS];
    nvmtl_drv_native_texture tex[NVMTL_DRV_NATIVE_MAX_TEX];
    nvmtl_drv_native_sampler samp[NVMTL_DRV_NATIVE_MAX_SAMPS];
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

/* Record a buffer bound at Metal buffer index `binding` (0..31). `host` is the CPU mapping of the bound slice.
 * The trailing zero-copy fields are NULL/0 for a staged buffer or for a runtime-owned scratch binding. */
void nvmtl_vk_native_rec_note_buffer(nvmtl_drv_native_rec *rec, uint32_t binding, const void *host,
                                     size_t size, uint64_t vmid_a,
                                     void *native_buf, const void *native_host, uint64_t native_va,
                                     uint32_t native_handle);

/* P2: record a plain 2D non-array 1-mip 1-sample texture bound at Metal texture index `binding` (0..31).
 * Any invalid/unsupported dimension, format, pitch, or mid-CB rebind latches NVMTL_NATIVE_FALLBACK_TEXTURE. */
void nvmtl_vk_native_rec_note_texture(nvmtl_drv_native_rec *rec, uint32_t binding,
                                      void *vk_image, void *vk_queue, void *metal_tex,
                                      nvmtl_gfx11_tex_format format, uint32_t width, uint32_t height);

/* P2: record an eligible simple sampler bound at Metal sampler index `binding` (0..15).
 * Any unsupported mode (comparison, aniso > 1, custom border, mid-CB rebind) latches NVMTL_NATIVE_FALLBACK_TEXTURE. */
void nvmtl_vk_native_rec_note_sampler(nvmtl_drv_native_rec *rec, uint32_t binding,
                                      const nvmtl_gfx11_sampler_desc *desc);

/* ---- P0 zero-copy native-backed MTLBuffers ---------------------------------------------------------------- */

/* Allocate a persistent VMID B BO for one plain StorageModeShared MTLBuffer in an opt-in native process.
 * Returns an opaque nvmtl_native_buf * or NULL (not opt-in, not eligible, or the transport refused). The RADV
 * copy is untouched and remains the RADV fallback. Never called on the default radv path. */
void *nvmtl_vk_native_buf_create(void *owner, void *radv_map, size_t size);

/* Immutable properties of the VMID B BO. The host map is also what -[MTLBuffer contents] returns. */
void     *nvmtl_vk_native_buf_host(void *nb);
uint64_t  nvmtl_vk_native_buf_va(void *nb);
uint32_t  nvmtl_vk_native_buf_handle(void *nb);

/* CPU may write the native copy (contents / didModifyRange / zero-fill): mark B authoritative. */
void nvmtl_vk_native_buf_touch(void *nb);

/* Coherence boundaries driven by the driver:
 *   acquire   wait for any RADV in-flight user, copy A -> B when needed, hold a native reference until release
 *   release   native submission retired (called on the runtime retirement thread before the user callback)
 *   before_radv  drain native references, copy B -> A when needed, hold a RADV reference
 *   after_radv   RADV submission retired, copy A -> B when needed, drop the RADV reference
 *   abort_radv   RADV submission never started: drop the RADV reference without writing back */
void nvmtl_vk_native_buf_acquire(void *nb);
void nvmtl_vk_native_buf_release(void *nb, int ok);
void nvmtl_vk_native_buf_before_radv(void *nb);
void nvmtl_vk_native_buf_after_radv(void *nb, int ok);
void nvmtl_vk_native_buf_abort_radv(void *nb);

/* The MTLBuffer is being deallocated. Frees the VMID B BO now or defers it until every in-flight native/RADV
 * reference has retired (never a GPU use-after-free). The opaque pointer is invalid afterwards. */
void nvmtl_vk_native_buf_owner_released(void *nb);

/* Record encodeSignalEvent / encodeWaitForEvent. `have_signaled`/`signaled` are the Metal event's current
 * signaledValue at record time. A wait not already satisfied by signaledValue or a promised prior native signal
 * fails closed (marks the record ineligible). */
void nvmtl_vk_native_rec_note_event(nvmtl_drv_native_rec *rec, int is_signal, void *event, uint64_t value,
                                    int have_signaled, uint64_t signaled);

/* Record one dispatch. Returns 0 when recorded, -1 when the dispatch made the command buffer ineligible. */
int nvmtl_vk_native_rec_record_dispatch(nvmtl_drv_native_rec *rec, void *pipeline,
                                        const uint32_t grid[3], const uint32_t tg[3], int need_barrier);

/* P1: record one indirect dispatch. The caller supplies the persistent VMID B zero-copy BO of the Metal
 * MTLBuffer holding MTLDispatchThreadgroupsIndirectArguments (base VA, logical size, handle, CPU map), the
 * buffer's RADV address (registered as poison), and the byte offset into the buffer. Returns 0 when recorded;
 * -1 latches the first refusal reason (NVMTL_NATIVE_FALLBACK_INDIRECT for a bad descriptor / unmapped buffer,
 * the pipeline's own reason otherwise) and the command buffer stays on RADV. */
int nvmtl_vk_native_rec_record_dispatch_indirect(nvmtl_drv_native_rec *rec, void *pipeline,
                                                 const uint32_t tg[3], int need_barrier,
                                                 void *native_buf, const void *native_host,
                                                 uint64_t native_va, uint64_t native_size,
                                                 uint32_t native_handle, uint64_t vmid_a,
                                                 uint32_t offset);

/* Try to submit the recorded command buffer through the native async runtime.
 * Returns 0 when the work was submitted natively (on_complete will be invoked later on the retirement thread),
 * or -1 when the caller must run the existing RADV submission. On -1 the exact fallback reason has been counted. */
int nvmtl_vk_native_commit(nvmtl_drv_native_rec *rec, nvmtl_drv_complete_fn on_complete, void *user);

/* P1 telemetry: copy the native compute counters, including `dispatches_native_indirect`, into *out. */
void nvmtl_vk_native_compute_stats(NVMTLNativeComputeStats *out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_DRIVER_H */
