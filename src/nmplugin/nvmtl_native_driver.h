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
#include "nvmtl_pm4_gfx11_blit.h"
#include "nvmtl_native_compute.h"
#include "nvmtl_native_buf_coh.h"
#include "nvmtl_g2_private_mirror.h"
#include "nvmtl_g2_managed_mirror.h"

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
    int         is_private; /* P3 opt-in (Item 197): 1 when backed by bounded MTLStorageModePrivate VMID B BO */
} nvmtl_drv_native_buffer;

/* P2 / Phase 12 / P3: one bound plain 2D (or opt-in 2D-array) 1-mip 1-sample texture recorded at Metal index 0..31.
 * `vk_image` / `vk_queue` point to the live nvk_image / nvk_queue for CPU staging read/write across the RADV
 * optimal-tiled image; `metal_tex` is the opaque NVMTLTexture* retained during native flight so storage writes
 * can drain safely on retirement. `array_len` is 0 for plain 2D and 1..8192 layers for MTLTextureType2DArray. */
typedef struct {
    void                  *vk_image;        /* nvk_image* (opaque here) */
    void                  *vk_queue;        /* nvk_queue* (opaque here) */
    void                  *metal_tex;       /* opaque NVMTLTexture* for retain across async flight */
    nvmtl_gfx11_tex_format format;
    uint32_t               width;
    uint32_t               height;
    uint32_t               array_len;       /* 0 = plain 2D; 1..8192 = 2D-array layers */
    uint32_t               row_pitch_bytes; /* 256B-aligned linear row pitch */
    int                    bound;
    int                    writable;        /* P3: 1 when texture has MTLTextureUsageShaderWrite + storage view */
    int                    is_private;      /* P3: 1 when texture storageMode == MTLStorageModePrivate */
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

    /* P2 dynamic threadgroup LDS snapshot captured at dispatch record time. */
    int                       p2_lds_enable;
    nvmtl_native_p2_lds_state p2_lds;
} nvmtl_drv_native_dispatch;

typedef struct nvmtl_drv_native_rec {
    int                 candidate;
    nvmtl_native_fallback why;
    nvmtl_drv_native_buffer  buf[NVMTL_DRV_NATIVE_MAX_BUFS];
    nvmtl_drv_native_texture tex[NVMTL_DRV_NATIVE_MAX_TEX];
    nvmtl_drv_native_sampler samp[NVMTL_DRV_NATIVE_MAX_SAMPS];
    nvmtl_drv_native_dispatch disp[NVMTL_DRV_NATIVE_MAX_DISPS];
    uint32_t            n_disp;
    nvmtl_native_p2_lds_state lds_cur; /* P2: active setThreadgroupMemoryLength:atIndex: table */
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

/* 1 when NVMTL_COMPUTE_BACKEND=native and this process is not in the hard exclusion set
 * (and NVMTL_NO_NATIVE_COMPUTE != "1"). Cached. */
int nvmtl_vk_native_optin_process(void);

/* P2 opt-in gate: 1 only when nvmtl_vk_native_optin_process() == 1 and NVMTL_COMPUTE_P2=1. Cached. */
int nvmtl_vk_native_p2_optin_process(void);

/* P3 opt-in gate (Item 180): 1 only when nvmtl_vk_native_optin_process() == 1 and NVMTL_COMPUTE_P3=1
 * (and NVMTL_NO_NATIVE_COMPUTE != "1"). Implemented in nvmtl_native_compute_p3.c. Cached. */
int nvmtl_vk_native_p3_optin_process(void);

/* P2: record setThreadgroupMemoryLength:atIndex: into the command buffer's native record.
 * When P2 is off (default), non-zero length latches NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING.
 * When P2 is on, validates index and length (<= 64 KiB), latching NVMTL_NATIVE_FALLBACK_LDS_LIMIT
 * on overflow or NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING on invalid index/alignment. */
void nvmtl_vk_native_rec_note_tg_memory(nvmtl_drv_native_rec *rec, uint32_t index, uint64_t length_bytes);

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

/* P3 opt-in (Item 197): record a buffer with explicit Private-storage flag (`is_private = 1` admitted only
 * when NVMTL_COMPUTE_P3=1 + valid VMID B VA/handle/host/bounds). */
void nvmtl_vk_native_rec_note_buffer_p3(nvmtl_drv_native_rec *rec, uint32_t binding, const void *host,
                                        size_t size, uint64_t vmid_a,
                                        void *native_buf, const void *native_host, uint64_t native_va,
                                        uint32_t native_handle, int is_private);

/* P2: record a plain 2D non-array 1-mip 1-sample texture bound at Metal texture index `binding` (0..31).
 * Any invalid/unsupported dimension, format, pitch, or mid-CB rebind latches NVMTL_NATIVE_FALLBACK_TEXTURE. */
void nvmtl_vk_native_rec_note_texture(nvmtl_drv_native_rec *rec, uint32_t binding,
                                      void *vk_image, void *vk_queue, void *metal_tex,
                                      nvmtl_gfx11_tex_format format, uint32_t width, uint32_t height);

/* P3 opt-in (Item 197): record a 2D or 2D-Array texture with explicit writable & Private-storage flags. */
void nvmtl_vk_native_rec_note_texture_p3(nvmtl_drv_native_rec *rec, uint32_t binding,
                                         void *vk_image, void *vk_queue, void *metal_tex,
                                         nvmtl_gfx11_tex_format format, uint32_t width, uint32_t height,
                                         int writable, int is_private);

/* P2: record an eligible simple sampler bound at Metal sampler index `binding` (0..15).
 * Any unsupported mode (comparison, aniso > 1, custom border, mid-CB rebind) latches NVMTL_NATIVE_FALLBACK_TEXTURE. */
void nvmtl_vk_native_rec_note_sampler(nvmtl_drv_native_rec *rec, uint32_t binding,
                                      const nvmtl_gfx11_sampler_desc *desc);

/* ---- P0 zero-copy native-backed MTLBuffers ---------------------------------------------------------------- */

/* Allocate a persistent VMID B BO for one plain StorageModeShared MTLBuffer in an opt-in native process.
 * Returns an opaque nvmtl_native_buf * or NULL (not opt-in, not eligible, or the transport refused). The RADV
 * copy is untouched and remains the RADV fallback. Never called on the default radv path. */
void *nvmtl_vk_native_buf_create(void *owner, void *radv_map, size_t size);

/* P3 opt-in (Item 197): allocate a persistent VMID B BO for one plain bounded MTLStorageModePrivate buffer
 * (<= NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES) ONLY when nvmtl_vk_native_p3_optin_process() == 1.
 * Returns NULL when P3 is off, ineligible, or allocation fails. */
void *nvmtl_vk_native_buf_create_private(void *owner, void *radv_map, size_t size);

/* Item 275 (G2-PB1): default-OFF, exact-"1" NVMTL_RENDER_G2_PRIVATE_BUF opt-in for the G2 private
 * fragment-buffer mirror. Independent of NVMTL_COMPUTE_P3 / compute backend / Wave32; requires the
 * existing G2 opt-in contract. The RADV host-mapped VMID-A copy is authoritative and the VMID-B
 * mirror is read-only for native G2 (one-way A->B refresh, native writes refused, sticky fail-closed). */
int nvmtl_vk_native_render_g2_private_buf_optin_process(void);
/* Allocate the bounded VMID-B mirror for a host-mapped Private buffer when the G2 private gate is on.
 * Returns NULL when the gate is off, the buffer is ineligible (plain Private <= 64 MiB), or the host
 * alias / VMID-B BO is unavailable; G2 then refuses the Private binding fail-closed. */
void *nvmtl_vk_native_buf_create_g2_private(void *owner, void *radv_map, size_t size);
/* Non-NULL only for a G2 private mirror backing; typed opaque as nvmtl_g2_pmirror * inside nvmtl_vk.c.
 * G2 requires this mirror for every MTLStorageModePrivate buffer binding; a compute-P3-only private
 * backing returns NULL here and is refused by G2. */
void *nvmtl_vk_native_buf_g2_private_mirror(void *nb);
int   nvmtl_vk_native_buf_is_g2_private(void *nb);

/* Item 287 (G2-MB1): default-OFF, exact-"1" NVMTL_RENDER_G2_MANAGED_BUF opt-in for the G2 Managed
 * buffer snapshot mirror. Independent of NVMTL_RENDER_G2_PRIVATE_BUF and the compute P3 opt-in;
 * requires the existing G2 opt-in contract. The Managed CPU shadow stays the RADV VMID-A upload
 * source; the VMID-B BO is a read-only snapshot mirror refreshed only under exclusive ownership. */
int nvmtl_vk_native_render_g2_managed_buf_optin_process(void);
/* Allocate the bounded VMID-B snapshot mirror for a plain Managed buffer when the G2 managed gate is
 * on. `shadow_host` is the Managed CPU shadow (also the RADV VMID-A upload source). Returns NULL when
 * the gate is off, the buffer is ineligible (plain Managed <= 64 MiB), or allocation fails. */
void *nvmtl_vk_native_buf_create_g2_managed(void *owner, void *shadow_host, size_t size);
/* Non-NULL only for a G2 managed snapshot mirror; typed opaque as nvmtl_g2_mmirror * inside nvmtl_vk.c. */
void *nvmtl_vk_native_buf_g2_managed_mirror(void *nb);
int   nvmtl_vk_native_buf_is_g2_managed(void *nb);
/* The Managed CPU shadow changed (didModifyRange:). Marks the native snapshot stale; B is never
 * touched here. A later commit takes the ordered exclusive snapshot before acquiring a native read. */
void  nvmtl_vk_native_buf_g2_managed_shadow_modified(void *nb);

/* Wave 11 W11-NM3: allocate a persistent 64 KiB-aligned VMID B BO for an opt-in G2 depth/stencil plane
 * (Depth32Float / split Depth32Float_Stencil8, SW_64KB_Z_X) or 4x MSAA color attachment ONLY when
 * nvmtl_vk_native_render_g2_optin_process() == 1. Returns NULL when G2 is off, ineligible, or allocation fails. */
void *nvmtl_vk_native_buf_create_g2_surface(size_t size, uint32_t align);

/* 1 when the native buffer's VMID A <-> VMID B coherency is intact (always 1 for Shared; for Private,
 * becomes 0 fail-closed if a RADV boundary occurred without a CPU-mappable RADV backing). */
int nvmtl_vk_native_buf_is_coherent(void *nb);

/* Immutable properties of the VMID B BO. The host map is also what -[MTLBuffer contents] returns. */
void     *nvmtl_vk_native_buf_host(void *nb);
uint64_t  nvmtl_vk_native_buf_va(void *nb);
uint32_t  nvmtl_vk_native_buf_handle(void *nb);
/* Wave 12 W12-NM2: byte length of the VMID B BO (0 when nb is NULL). */
uint64_t  nvmtl_vk_native_buf_size(void *nb);

/* CPU may write the native copy (contents / didModifyRange / zero-fill): mark B authoritative. */
void nvmtl_vk_native_buf_touch(void *nb);

/* Wave 17 integration (Item 269): a CPU upload (replaceRegion:) wrote identical bytes into BOTH the RADV
 * VkImage and the VMID-B plane, so A and B are coherent again without a RADV boundary. For a G2 surface plane
 * with radv_map == NULL this clears a clean (BOTH_CLEAN) state only; a sticky desync latch is never cleared.
 * Wave 18C (Item 273): nvmtl_vk_native_buf_mark_cpu_upload_ex(nb, full_plane) additionally clears a sticky
 * desync latch and restores BOTH_CLEAN when the caller positively proved the upload covered the FULL plane
 * (level 0, all layers, full width x height) and no native/RADV reference is in flight. Partial uploads
 * (full_plane == 0) keep the fail-closed behavior; the 1-argument function forwards full_plane = 0. */
void nvmtl_vk_native_buf_mark_cpu_upload(void *nb);
void nvmtl_vk_native_buf_mark_cpu_upload_ex(void *nb, int full_plane);

/* Coherence boundaries driven by the driver:
 *   acquire   wait for any RADV in-flight user, copy A -> B when needed, hold a native reference until release
 *   release   native submission retired (called on the runtime retirement thread before the user callback)
 *   before_radv  drain native references, copy B -> A when needed, hold a RADV reference
 *   after_radv   RADV submission retired, copy A -> B when needed, drop the RADV reference
 *   abort_radv   RADV submission never started: drop the RADV reference without writing back
 * Wave 18C (Item 273): nvmtl_vk_native_buf_after_radv_ex(nb, ok, radv_wrote) lets the caller pass
 * radv_wrote = 0 only when it positively proved the RADV submission only READ the G2 plane (sampled). The
 * 2-argument function forwards radv_wrote = 1 (fail-closed: treat as written). */
void nvmtl_vk_native_buf_acquire(void *nb);
void nvmtl_vk_native_buf_release(void *nb, int ok);
void nvmtl_vk_native_buf_before_radv(void *nb);
void nvmtl_vk_native_buf_after_radv(void *nb, int ok);
void nvmtl_vk_native_buf_after_radv_ex(void *nb, int ok, int radv_wrote);
void nvmtl_vk_native_buf_abort_radv(void *nb);

/* Wave 18C (Item 273): optional per-command-buffer G2 plane access classification hooks. NVMTLObjects.m
 * integration may call these while encoding: mark_write for render/resolve attachments, storage images and
 * blit/copy destinations; mark_read for sampled reads. When a plane is unmarked, the RADV boundary
 * classifier stays strictly conservative (unclassified => treated as written). Passing a cb pointer that is
 * not an NVMTLCommandBuffer is a safe no-op. */
void nvmtl_cb_g2_plane_mark_write(void *cb, void *native_buf);
void nvmtl_cb_g2_plane_mark_read(void *cb, void *native_buf);

/* The MTLBuffer is being deallocated. Frees the VMID B BO now or defers it until every in-flight native/RADV
 * reference has retired (never a GPU use-after-free). The opaque pointer is invalid afterwards. */
void nvmtl_vk_native_buf_owner_released(void *nb);

/* Record encodeSignalEvent / encodeWaitForEvent. `have_signaled`/`signaled` are the Metal event's current
 * signaledValue at record time. A wait not already satisfied by signaledValue or a promised prior native signal
 * fails closed (marks the record ineligible). */
void nvmtl_vk_native_rec_note_event(nvmtl_drv_native_rec *rec, int is_signal, void *event, uint64_t value,
                                    int have_signaled, uint64_t signaled);

/* Wave 14 W14-NM2: propagate a host-side Metal event signal into the native async event slots so deferred
 * cross-queue waits (e.g. G2 waiting on a compute or bus-takeover event) observe it. No-op when no native path
 * is opted in. */
void nvmtl_vk_native_event_host_signal(void *event, uint64_t value);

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

/* ---- P3B: independent opt-in native MEC CP-DMA blit backend (NVMTL_BLIT_BACKEND=native) ------------------- */

#define NVMTL_DRV_BLIT_MAX_OPS  128u
#define NVMTL_DRV_BLIT_MAX_BUFS 16u

typedef enum {
    NVMTL_DRV_BLIT_COPY_BUF   = 1,
    NVMTL_DRV_BLIT_FILL_BUF   = 2,
    NVMTL_DRV_BLIT_BUF_TO_TEX = 3,
    NVMTL_DRV_BLIT_TEX_TO_BUF = 4,
    NVMTL_DRV_BLIT_TEX_TO_TEX = 5
} nvmtl_drv_blit_kind;

typedef struct {
    nvmtl_drv_blit_kind kind;
    void               *src_native_buf;  /* NULL for FILL_BUF */
    uint64_t            src_va;          /* row 0 or buffer base + offset (VMID B) */
    uint64_t            src_stride;      /* bytes per row (2D only) */
    void               *dst_native_buf;  /* always non-NULL */
    uint64_t            dst_va;          /* row 0 or buffer base + offset (VMID B) */
    uint64_t            dst_stride;      /* bytes per row (2D only) */
    uint64_t            row_bytes;       /* width * bpp (2D) or size (1D) */
    uint32_t            rows;            /* 1 for 1D, height for 2D */
    uint64_t            total_bytes;     /* row_bytes * rows */
    int                 contiguous;      /* 1 iff 1D or tightly packed 2D */
    uint8_t             fill_value;      /* FILL_BUF only */
} nvmtl_drv_blit_op;

typedef struct {
    void    *native_buf;     /* opaque nvmtl_native_buf* */
    uint64_t vmid_a;         /* RADV GPUVA registered as poison */
    uint64_t size;           /* logical buffer length */
    int      written;        /* 1 if any op in this CB writes this buffer */
} nvmtl_drv_blit_buf_ref;

typedef struct nvmtl_drv_blit_rec {
    int                        candidate;
    nvmtl_blit_fallback_reason why;
    nvmtl_drv_blit_op          ops[NVMTL_DRV_BLIT_MAX_OPS];
    uint32_t                   n_ops;
    nvmtl_drv_blit_buf_ref     bufs[NVMTL_DRV_BLIT_MAX_BUFS];
    uint32_t                   n_bufs;
    void                      *wait_event;
    int                        has_wait;
    uint64_t                   wait_value;
    int                        wait_satisfied;
    void                      *signal_event;
    int                        has_signal;
    uint64_t                   signal_value;
    int                        event_overflow;
} nvmtl_drv_blit_rec;

/* 1 when NVMTL_BLIT_BACKEND=native and this process is not excluded. Cached independently of compute. */
int nvmtl_vk_native_blit_optin_process(void);

/* ---- Item 166: opt-in native render G1a offscreen backend (NVMTL_RENDER_BACKEND=native) ------------------- */

struct nvmtl_g1_runtime_capture;
typedef struct nvmtl_g1_runtime_capture nvmtl_g1_runtime_capture;

/* 1 when the strict render opt-in contract holds for this process:
 * NVMTL_RENDER_BACKEND=native, exact NVMTL_RENDER_ALLOW_PROC match, NVMTL_NO_NATIVE_RENDER != "1". Cached. */
int nvmtl_vk_native_render_optin_process(void);

/* Try to compile/encode/submit a captured offscreen G1a render pass on IP_GFX (NVMTL_PM4_IP_GFX).
 * Returns 0 when submitted natively (on_complete invoked on the retirement thread), or -1 to fall back to
 * the existing RADV submission. On -1 the exact fallback reason is counted in the runtime telemetry. */
int nvmtl_vk_native_render_commit(nvmtl_g1_runtime_capture *cap, nvmtl_drv_complete_fn on_complete, void *user);

/* ---- Item 171: opt-in native render G2 3D offscreen backend (NVMTL_RENDER_G2=1 / NVMTL_RENDER_G2_ENABLE=1) -- */

struct nvmtl_g2_runtime_capture;
typedef struct nvmtl_g2_runtime_capture nvmtl_g2_runtime_capture;

/* 1 when the strict G2 opt-in contract holds for this process: the G1 render opt-in contract
 * (NVMTL_RENDER_BACKEND=native, exact NVMTL_RENDER_ALLOW_PROC match, NVMTL_NO_NATIVE_RENDER != "1")
 * AND NVMTL_RENDER_G2=1 (or the NVMTL_RENDER_G2_ENABLE=1 alias). Cached; default OFF even when G1 is on. */
int nvmtl_vk_native_render_g2_optin_process(void);

/* Try to compile/encode/submit a captured offscreen G2 3D render pass on IP_GFX. Returns 0 when submitted
 * natively, or -1 to fall back to RADV with G2 telemetry updated (zero GPU submission on refusal). */
int nvmtl_vk_native_render_g2_commit(nvmtl_g2_runtime_capture *cap, nvmtl_drv_complete_fn on_complete, void *user);

/* Wave 14 W14-NM2: G2 commit with explicit cross-stage Metal event sync. `wait_event` (when non-NULL and not
 * already satisfied) defers the async submission until the event reaches `wait_value`; `signal_event` is
 * signaled on native retirement. Passing NULL/0/0 is identical to nvmtl_vk_native_render_g2_commit(). */
int nvmtl_vk_native_render_g2_commit_ex(nvmtl_g2_runtime_capture *cap,
                                        void *wait_event, uint64_t wait_value, int wait_satisfied,
                                        void *signal_event, uint64_t signal_value,
                                        nvmtl_drv_complete_fn on_complete, void *user);

/* ---- Wave 7C / P10-3b (Item 206): Multi-Pass Commit Bridge & Native Present Opt-In ----------------------- */

struct nvmtl_mp_cb_capture;
typedef struct nvmtl_mp_cb_capture nvmtl_mp_cb_capture;
struct nvmtl_vk_shadow_diff_session;
typedef struct nvmtl_vk_shadow_diff_session nvmtl_vk_shadow_diff_session;

/* 1 when NVMTL_RENDER_PRESENT=1 AND the native render opt-in contract holds. Cached; default OFF. */
int nvmtl_vk_native_present_optin_process(void);

/* Try to encode/validate/submit a captured multi-pass command buffer through the unified GFX11
 * multi-pass coordinator. Gated behind NVMTL_RENDER_MULTIPASS=1 (default OFF: fails closed with
 * NVMTL_MP_FB_COMMIT_BRIDGE_OFF). Retains native VMID-B buffers + IOSurface leases across flight. */
int nvmtl_vk_native_render_multipass_commit(nvmtl_mp_cb_capture *cb, nvmtl_drv_complete_fn on_complete, void *user);

/* Start an isolated native multi-pass shadow-diff submit comparing the FINAL pass color0 output
 * against the authoritative RADV reference on completion. NULL on skip/refusal. */
nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_multipass_shadow_diff_start(nvmtl_mp_cb_capture *cb,
                                                                                const void *initial_ref_pixels,
                                                                                size_t initial_ref_bytes);

/* ---- Wave 7A / P10-3a (Item 198): Real IOSurface -> VMID-B Import & Live G1/G2 Shadow-Diff ---------------- */

/* Ensure the process-global selector-23 IOSurface -> VMID-B import cache (backed by a borrowed
 * nvmtl_native_phx_transport) is attached to the G1 runtime, and register the live selector-23 share
 * cookie for (surface_id, plane=0) when available. Fail-closed no-op when native render is off. */
int nvmtl_vk_native_iosurface_prepare_import(uint32_t surface_id, uint32_t plane);

/* Invalidate cached VMID-B IOSurface BOs on texture dealloc (zero leaks; deferred if in-flight). */
void nvmtl_vk_native_iosurface_invalidate(uint32_t surface_id, uint32_t plane);

/* Opaque in-flight shadow-diff session (isolated native shadow BO + completion sync). */
typedef struct nvmtl_vk_shadow_diff_session nvmtl_vk_shadow_diff_session;

/* Start an isolated native G1 shadow-diff submit onto a dedicated CPU-mapped VMID-B BO without
 * touching the user's authoritative render target. Returns non-NULL session on submit, NULL on
 * skip/refusal (exact skip reason recorded in nvmtl_g1_shadow_diff_stats). */
nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_g1_shadow_diff_start(nvmtl_g1_runtime_capture *cap,
                                                                         const void *initial_ref_pixels,
                                                                         size_t initial_ref_bytes);

/* Start an isolated native G2 shadow-diff submit onto a dedicated CPU-mapped VMID-B BO without
 * touching the user's authoritative render target. */
nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_g2_shadow_diff_start(nvmtl_g2_runtime_capture *cap,
                                                                         const void *initial_ref_pixels,
                                                                         size_t initial_ref_bytes);

/* Wait for native completion, compare isolated native pixels against authoritative RADV ref pixels
 * via nvmtl_g1_shadow_diff_run_live(), free the shadow BO, and release the session. */
int nvmtl_vk_shadow_diff_session_finish(nvmtl_vk_shadow_diff_session *sess,
                                        const uint8_t *ref_pixels,
                                        uint32_t ref_row_pitch,
                                        size_t ref_buf_bytes,
                                        uint32_t ref_mtl_format);

/* Discard an active session without comparing (waits for in-flight native BO before freeing). */
void nvmtl_vk_shadow_diff_session_discard(nvmtl_vk_shadow_diff_session *sess);

/* Wave 11 / W11-NM2: 1 when NVMTL_BACKEND=native and NVMTL_NATIVE_BUS_TAKEOVER=1 are both set
 * (strictly default-OFF; does not require NVMTL_COMPUTE_BACKEND=native). Enables persistent VMID B
 * _nativeBuf allocation for Shared MTLBuffers and A<->B coherency boundaries. */
int nvmtl_vk_native_bus_takeover_optin_process(void);

/* Wave 11 / W11-NM2: returns the process's open VMID-B PhxBringup ('N48N') io_connect_t (g_native_phxn),
 * opening it lazily when any native opt-in (including bus TAKEOVER) is active. Returns 0 when default-OFF
 * or if opening fails. */
uint64_t nvmtl_vk_native_phxn_connection(void);

/* 1 when compute, blit, native render (G1 or G2), or unified-bus TAKEOVER opt-in is active on this process.
 * Used for P0 persistent VMID B BO allocation and RADV <-> Native coherence boundaries. */
static inline int nvmtl_vk_native_any_optin_process(void)
{
    return nvmtl_vk_native_optin_process() || nvmtl_vk_native_blit_optin_process() ||
           nvmtl_vk_native_render_optin_process() || nvmtl_vk_native_render_g2_optin_process() ||
           nvmtl_vk_native_bus_takeover_optin_process();
}

nvmtl_drv_blit_rec *nvmtl_vk_native_blit_rec_new(void);
void nvmtl_vk_native_blit_rec_free(nvmtl_drv_blit_rec *rec);
void nvmtl_vk_native_blit_rec_note_ineligible(nvmtl_drv_blit_rec *rec, nvmtl_blit_fallback_reason why);
void nvmtl_vk_native_blit_rec_note_event(nvmtl_drv_blit_rec *rec, int is_signal, void *event, uint64_t value,
                                         int have_signaled, uint64_t signaled);

int nvmtl_vk_native_blit_rec_add_copy_buf(nvmtl_drv_blit_rec *rec,
                                          void *src_nb, uint64_t src_base_va, uint64_t src_size,
                                          uint64_t src_vmid_a, uint64_t src_off,
                                          void *dst_nb, uint64_t dst_base_va, uint64_t dst_size,
                                          uint64_t dst_vmid_a, uint64_t dst_off,
                                          uint64_t size);

int nvmtl_vk_native_blit_rec_add_fill_buf(nvmtl_drv_blit_rec *rec,
                                          void *dst_nb, uint64_t dst_base_va, uint64_t dst_size,
                                          uint64_t dst_vmid_a, uint64_t dst_off,
                                          uint64_t size, uint8_t value);

int nvmtl_vk_native_blit_rec_add_span2d(nvmtl_drv_blit_rec *rec, nvmtl_drv_blit_kind kind,
                                        void *src_nb, uint64_t src_buf_size, uint64_t src_vmid_a,
                                        void *dst_nb, uint64_t dst_buf_size, uint64_t dst_vmid_a,
                                        const nvmtl_blit_2d_span *span);

/* Try to submit a recorded native blit CB on the shared IP_COMPUTE async ring.
 * Returns 0 when submitted natively (on_complete invoked on retirement thread), or -1 to fall back to RADV.
 * On -1, every fallback counter is updated cleanly and nothing was submitted. */
int nvmtl_vk_native_blit_commit(nvmtl_drv_blit_rec *rec, nvmtl_drv_complete_fn on_complete, void *user);

/* Record a single blit fallback reason (used when a CB became ineligible before/outside a blit record). */
void nvmtl_vk_native_blit_count_fallback(nvmtl_blit_fallback_reason why);

/* Copy a snapshot of the native blit telemetry counters into *out. */
void nvmtl_vk_native_blit_stats(NVMTLNativeBlitStats *out);

/* ---- Wave 16 W16-NM3 (Item 266): real-app coherency, auto-demotion & capture guards ------------------------ */

/* Auto-demotion / transport-failure observability. `transport_failures` is the cumulative count of native
 * transport failures recorded by the resilience policy; `fallback_forced` is 1 once native fallback has been
 * latched (>=2 failures in 30 s, or kernel fail-closed). Safe to call on the default (RADV) path. */
void nvmtl_vk_native_resilience_stats(uint64_t *transport_failures, int *fallback_forced);

/* G2-surface VMID-B plane RADV-boundary counters. `radv_boundaries` counts RADV submissions that touched a
 * G2-surface (depth/stencil or color/sampled) plane; `desync_rejects` counts native G2 commits refused
 * fail-closed because such a plane's VMID-A/RADV backing could not be synchronized. */
void nvmtl_vk_native_coh_stats(uint64_t *radv_boundaries, uint64_t *desync_rejects);
void nvmtl_vk_native_coh_note_desync_reject(void);

/* Pure-C G2 surface backing coherency policy (nvmtl_native_buf_coh.h state machine).
 *
 * A G2 surface plane (depth/stencil SW_64KB_Z_X or color/sampled SW_LINEAR) is a dedicated VMID-B BO with
 * radv_map == NULL. It is written by native G2 and read/written by RADV fallback passes through the separate
 * VMID-A image. Because there is no CPU-mappable RADV alias to copy through, any boundary that would need a
 * B->A or A->B transfer latches the sticky `fail_closed` flag (desync): subsequent native G2 commits refuse
 * fail-closed to RADV instead of binding a stale VMID-B copy. All helpers mutate the state machine exactly
 * like nvmtl_vk.c so tests/test_wave16_nm3_coherency.c exercises the production rules. */
typedef enum {
    NVMTL_G2_COH_OK = 0,              /* no copy needed */
    NVMTL_G2_COH_WAIT_RADV_REFS = 1,  /* native acquire must wait for in-flight RADV refs to drain */
    NVMTL_G2_COH_WAIT_NATIVE_REFS = 2,/* RADV boundary must wait for in-flight native refs to drain */
    NVMTL_G2_COH_COPY_A_TO_B = 3,     /* caller must copy VMID-A -> VMID-B (requires has_radv_alias) */
    NVMTL_G2_COH_COPY_B_TO_A = 4,     /* caller must copy VMID-B -> VMID-A (requires has_radv_alias) */
    NVMTL_G2_COH_FAIL_CLOSED = 5      /* dirty transfer impossible: sticky fail_closed latched */
} nvmtl_g2_surface_coh_action;

static inline nvmtl_g2_surface_coh_action nvmtl_g2_coh_native_acquire(nvmtl_buf_coh *c,
                                                                      int has_radv_alias,
                                                                      int *fail_closed)
{
    if (!c) return NVMTL_G2_COH_FAIL_CLOSED;
    if (c->in_flight_radv_refs > 0u) return NVMTL_G2_COH_WAIT_RADV_REFS;
    const int need = nvmtl_coh_native_acquire(c);
    if (need == 1 && !has_radv_alias) {
        if (fail_closed) *fail_closed = 1;
        return NVMTL_G2_COH_FAIL_CLOSED;
    }
    if (fail_closed && *fail_closed) return NVMTL_G2_COH_FAIL_CLOSED;
    return need ? NVMTL_G2_COH_COPY_A_TO_B : NVMTL_G2_COH_OK;
}

static inline nvmtl_g2_surface_coh_action nvmtl_g2_coh_radv_before(nvmtl_buf_coh *c,
                                                                  int has_radv_alias,
                                                                  int *fail_closed)
{
    if (!c) return NVMTL_G2_COH_FAIL_CLOSED;
    if (c->in_flight_native_refs > 0u) return NVMTL_G2_COH_WAIT_NATIVE_REFS;
    const int need = nvmtl_coh_radv_acquire(c);
    if (need < 0) return NVMTL_G2_COH_FAIL_CLOSED;
    if (need == 1 && !has_radv_alias) {
        if (fail_closed) *fail_closed = 1;
        return NVMTL_G2_COH_FAIL_CLOSED;
    }
    if (fail_closed && *fail_closed) return NVMTL_G2_COH_FAIL_CLOSED;
    return need ? NVMTL_G2_COH_COPY_B_TO_A : NVMTL_G2_COH_OK;
}

static inline nvmtl_g2_surface_coh_action nvmtl_g2_coh_radv_after(nvmtl_buf_coh *c,
                                                                 int gpu_wrote,
                                                                 int has_radv_alias,
                                                                 int *fail_closed)
{
    if (!c) return NVMTL_G2_COH_FAIL_CLOSED;
    const int need = nvmtl_coh_radv_release(c, gpu_wrote ? 1 : 0);
    if (need == 1) {
        if (!has_radv_alias) {
            if (fail_closed) *fail_closed = 1;
            return NVMTL_G2_COH_FAIL_CLOSED;
        }
        return NVMTL_G2_COH_COPY_A_TO_B;
    }
    return NVMTL_G2_COH_OK;
}

static inline void nvmtl_g2_coh_radv_abort(nvmtl_buf_coh *c, int *fail_closed)
{
    (void)fail_closed; /* sticky desync is never cleared by an aborted boundary */
    if (c) nvmtl_coh_radv_abort(c);
}

/* Native G2 may bind the VMID-B plane only when the sticky desync flag is clear and no RADV ref is live. */
static inline int nvmtl_g2_coh_native_usable(const nvmtl_buf_coh *c, int fail_closed)
{
    if (!c || fail_closed) return 0;
    if (c->in_flight_radv_refs != 0u) return 0;
    return c->state != NVMTL_COH_RADV;
}

/* Wave 17 W17-NM1 (Item 269): recoverable overwrite-aware desync clearance.
 *
 * A G2 surface plane whose sticky desync latch is set (VMID-B-only plane touched by a prior RADV
 * fallback with no CPU-mappable RADV alias) may be reused natively ONLY when ALL hold:
 *   - no RADV submission still references the plane (in_flight_radv_refs == 0);
 *   - the current native capture uses the plane ONLY as a full-overwrite attachment
 *     (MTLLoadActionClear, or MTLLoadActionDontCare with MTLStoreActionStore) and never as
 *     MTLLoadActionLoad, a sampled texture, or any other read binding (enforced by the caller via
 *     nvmtl_g2_plane_overwrite_ok());
 *   - the native overwrite/clear actually executes (existing fill_native for depth/stencil, the G0
 *     clear draw for color) and the recovery is committed before the submission becomes visible.
 * LoadActionLoad and sampled uses stay strictly fail-closed (g2_coh_desync_rejects). IOSurface /
 * SurfaceShare drawables are never _g2NativeBuf planes and stay disjoint from this state machine. */
static inline int nvmtl_g2_coh_overwrite_recoverable(const nvmtl_buf_coh *c, int fail_closed)
{
    if (!c || !fail_closed) return 0;
    if (c->in_flight_radv_refs != 0u) return 0;
    return 1;
}

/* Acquire the native reference for a recoverable full-overwrite pass. The sticky desync latch stays
 * set (nvmtl_g2_coh_native_usable() still refuses) until nvmtl_g2_coh_overwrite_committed() is called
 * after the native overwrite/clear actually submitted. */
static inline void nvmtl_g2_coh_overwrite_acquire(nvmtl_buf_coh *c)
{
    if (!c) return;
    /* Wave 18C: a recovery group is never "started clean"; the overwrite itself writes B. */
    if (c->in_flight_native_refs == 0u) {
        c->native_started_clean = 0u;
        c->native_group_wrote = 0u;
    }
    c->state = NVMTL_COH_NATIVE;
    c->in_flight_native_refs++;
    c->native_submits++;
    c->overwrite_recoveries++;
}

/* The native full-overwrite/clear executed and was submitted: B is now native-authoritative and the
 * sticky desync latch clears atomically. */
static inline void nvmtl_g2_coh_overwrite_committed(nvmtl_buf_coh *c, int *fail_closed)
{
    if (c) c->state = NVMTL_COH_NATIVE;
    if (fail_closed) *fail_closed = 0;
}

/* ---- Wave 17 W17-NM1: I-ALIGN G2 surface allocator alignment contract ------------------------------------ */

/* nvmtl_vk_native_buf_create_g2_surface(size, align) accepts any power-of-two align >= 256 and always
 * allocates at max(align, 64 KiB) so the returned VA satisfies the 64 KiB DB/SW alignment rule. */
#define NVMTL_G2_SURFACE_MIN_ALIGN   256u
#define NVMTL_G2_SURFACE_BASE_ALIGN  65536u

static inline int nvmtl_g2_surface_align_resolve(uint32_t align, uint32_t *out_eff_align)
{
    if (out_eff_align) *out_eff_align = 0u;
    if (!out_eff_align) return -1;
    if (align < NVMTL_G2_SURFACE_MIN_ALIGN) return -1;
    if ((align & (align - 1u)) != 0u) return -1;
    *out_eff_align = align < NVMTL_G2_SURFACE_BASE_ALIGN ? NVMTL_G2_SURFACE_BASE_ALIGN : align;
    return 0;
}

/* ---- Wave 17 W17-NM1: overwrite-aware plane usage classification ------------------------------------------ */

#define NVMTL_G2_PLANE_MAX_RECS   16u
#define NVMTL_G2_PLANE_F_OVERWRITE (1u << 0) /* used as a full-overwrite attachment (Clear or DontCare+Store) */
#define NVMTL_G2_PLANE_F_UNSAFE    (1u << 1) /* LoadActionLoad, sampled, buffer binding, resolve, or overflow */

#define NVMTL_G2_PLANE_LOAD_DONT_CARE 0u
#define NVMTL_G2_PLANE_LOAD_LOAD      1u
#define NVMTL_G2_PLANE_LOAD_CLEAR     2u
#define NVMTL_G2_PLANE_STORE_DONT_CARE 0u
#define NVMTL_G2_PLANE_STORE_STORE     1u

typedef struct {
    void    *native_buf; /* opaque nvmtl_native_buf* */
    uint32_t flags;      /* NVMTL_G2_PLANE_F_* */
} nvmtl_g2_plane_usage_rec;

/* A full-overwrite attachment action is Clear, or DontCare with a full Store. */
static inline int nvmtl_g2_plane_action_is_full_overwrite(uint32_t load_action, uint32_t store_action)
{
    if (load_action == NVMTL_G2_PLANE_LOAD_CLEAR) return 1;
    if (load_action == NVMTL_G2_PLANE_LOAD_DONT_CARE &&
        store_action == NVMTL_G2_PLANE_STORE_STORE) return 1;
    return 0;
}

static inline void nvmtl_g2_plane_note(nvmtl_g2_plane_usage_rec *recs, uint32_t *n,
                                       void *native_buf, uint32_t flags)
{
    if (!recs || !n || !native_buf) return;
    for (uint32_t i = 0u; i < *n && i < NVMTL_G2_PLANE_MAX_RECS; i++) {
        if (recs[i].native_buf == native_buf) {
            recs[i].flags |= flags;
            return;
        }
    }
    if (*n < NVMTL_G2_PLANE_MAX_RECS) {
        recs[*n].native_buf = native_buf;
        recs[*n].flags = flags;
        (*n)++;
        return;
    }
    /* Overflow: fail closed — no plane in the table may be treated as overwrite-recoverable. */
    for (uint32_t i = 0u; i < NVMTL_G2_PLANE_MAX_RECS; i++) recs[i].flags |= NVMTL_G2_PLANE_F_UNSAFE;
}

/* 1 iff `native_buf` appears in the table and was used ONLY as a full-overwrite attachment. */
static inline int nvmtl_g2_plane_overwrite_ok(const nvmtl_g2_plane_usage_rec *recs, uint32_t n,
                                              const void *native_buf)
{
    if (!recs || !native_buf) return 0;
    for (uint32_t i = 0u; i < n && i < NVMTL_G2_PLANE_MAX_RECS; i++) {
        if (recs[i].native_buf == native_buf) {
            return (recs[i].flags & NVMTL_G2_PLANE_F_OVERWRITE) != 0u &&
                   (recs[i].flags & NVMTL_G2_PLANE_F_UNSAFE) == 0u;
        }
    }
    return 0;
}

/* ---- Wave 18C (Item 273): RADV boundary read-only vs write classification for G2 surface planes ----------- */

/* A RADV fallback submission that touches a G2 VMID-B-only plane (radv_map == NULL) may only release the
 * plane with gpu_wrote = 0 when the caller POSITIVELY proves the plane was only read (sampled) and was NOT
 * used as a color/depth/stencil/resolve attachment, storage image, or blit/copy destination. Everything
 * unclassified fails closed to write (sticky desync latch). */
#define NVMTL_G2_RADV_ACCESS_UNKNOWN 0u /* unclassified: fail closed, treated as write */
#define NVMTL_G2_RADV_ACCESS_READ    1u /* positively proven read-only (sampled) */
#define NVMTL_G2_RADV_ACCESS_WRITE   2u /* attachment / storage write / blit destination */

/* Look up `native_buf` in a G2 plane usage table snapshot. Returns 1 when found (and writes *flags_out). */
static inline int nvmtl_g2_plane_lookup(const nvmtl_g2_plane_usage_rec *recs, uint32_t n,
                                        const void *native_buf, uint32_t *flags_out)
{
    if (flags_out) *flags_out = 0u;
    if (!recs || !native_buf) return 0;
    for (uint32_t i = 0u; i < n && i < NVMTL_G2_PLANE_MAX_RECS; i++) {
        if (recs[i].native_buf == native_buf) {
            if (flags_out) *flags_out = recs[i].flags;
            return 1;
        }
    }
    return 0;
}

/* Conservative per-plane RADV access classification (pure C, unit-testable).
 *   plane_flags / plane_listed : entry from the CB's G2 plane usage table snapshot
 *   had_write_encoder          : 1 when the part/CB ran any blit/compute/other encoder, or the encoder
 *                                sequence could not be classified
 *   usage_known_read_only      : 1 when every texture referencing the plane declares positive ShaderRead-only
 *                                usage (non-zero, no RenderTarget/ShaderWrite, no storage twin, not dirty)
 *   explicit_access            : NVMTL_G2_RADV_ACCESS_* recorded by the optional CB integration hook
 * Returns READ only on positive proof; UNKNOWN/WRITE both mean radv_wrote = 1 (fail-closed). */
static inline uint32_t nvmtl_g2_radv_plane_access(uint32_t plane_flags, int plane_listed,
                                                  int had_write_encoder,
                                                  int usage_known_read_only,
                                                  uint32_t explicit_access)
{
    if (explicit_access == NVMTL_G2_RADV_ACCESS_WRITE) return NVMTL_G2_RADV_ACCESS_WRITE;
    if (explicit_access == NVMTL_G2_RADV_ACCESS_READ) {
        /* A full-overwrite attachment in the same CB always wins over a read mark. */
        if (plane_listed && (plane_flags & NVMTL_G2_PLANE_F_OVERWRITE) != 0u)
            return NVMTL_G2_RADV_ACCESS_WRITE;
        return NVMTL_G2_RADV_ACCESS_READ;
    }
    if (!plane_listed) return NVMTL_G2_RADV_ACCESS_UNKNOWN;
    if ((plane_flags & NVMTL_G2_PLANE_F_OVERWRITE) != 0u) return NVMTL_G2_RADV_ACCESS_WRITE;
    if (had_write_encoder) return NVMTL_G2_RADV_ACCESS_WRITE;
    if (!usage_known_read_only) return NVMTL_G2_RADV_ACCESS_UNKNOWN;
    return NVMTL_G2_RADV_ACCESS_READ;
}

/* 1 unless the access was positively proven read-only. */
static inline int nvmtl_g2_radv_plane_wrote(uint32_t access)
{
    return (access == NVMTL_G2_RADV_ACCESS_READ) ? 0 : 1;
}

/* Attachment subresource guard: G2 captures only level 0 / slice 0 / depthPlane 0 until render-to-mip/slice
 * support lands; any other subresource fails closed (never silently target mip 0 / slice 0). */
static inline int nvmtl_g2_attachment_subresource_supported(uint32_t level, uint32_t slice, uint32_t depth_plane)
{
    return level == 0u && slice == 0u && depth_plane == 0u;
}

/* Sampled fragment texture guard: G2/G1 T# encoding only models 1-mip, non-array, 1x 2D linear textures.
 * Mipmapped / arrayed / multisampled / non-2D textures fail closed until the T# encoder supports them. */
static inline int nvmtl_g2_sampled_texture_supported(uint32_t mtl_tex_type, uint32_t mip_count,
                                                     uint32_t array_length, uint32_t sample_count)
{
    if (mtl_tex_type != 2u /* MTLTextureType2D */) return 0;
    if (mip_count > 1u || array_length > 1u || sample_count > 1u) return 0;
    return 1;
}

/* Wave 17 integration (Item 269): bounded linear 2D-array sampled textures.
 *
 * The GFX11 2D-array T# (SQ_RSRC_IMG_2D_ARRAY, SW_LINEAR, canonical pitch = align(width*bpp, 256)) already
 * exists; Wave 17 adds a matching linear VMID-B backing plan (slice_stride = pitch * height) and the
 * NVMTLObjects.m explicit-format T# wiring. Admission stays strictly OPT-IN: an arrayed sampled texture is
 * admitted ONLY when the caller passes allow_2d_array != 0 (derived from the loader's exact
 * NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 / NVMTL_AIR_COMPILER_TEX=1 opt-in) and is bounded to 1 mip, 1 sample and
 * 2..NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS layers. Non-array / mipmapped / multisampled / non-2D textures keep
 * the exact legacy nvmtl_g2_sampled_texture_supported() verdict. */
#ifndef NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS
#define NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS 8u
#endif

static inline int nvmtl_g2_sampled_texture_supported_ex(uint32_t mtl_tex_type, uint32_t mip_count,
                                                        uint32_t array_length, uint32_t sample_count,
                                                        int allow_2d_array)
{
    if (nvmtl_g2_sampled_texture_supported(mtl_tex_type, mip_count, array_length, sample_count)) return 1;
    if (!allow_2d_array) return 0;
    if (mtl_tex_type != 3u /* MTLTextureType2DArray */) return 0;
    if (mip_count > 1u || sample_count > 1u) return 0;
    if (array_length < 2u || array_length > NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS) return 0;
    return 1;
}

/* Command-buffer-level G2 fallback classifier (mirrors nvmtlTryNativeCommit in NVMTLObjects.m). Returns a
 * bitmask of NVMTL_NATIVE_CB_FB_* reasons; 0 when the CB was not a G2 attempt or had no CB-level reason. */
#define NVMTL_NATIVE_CB_FB_MIXED_ENCODER        (1u << 0)
#define NVMTL_NATIVE_CB_FB_UNCOMMITTED_ENQUEUE  (1u << 1)
#define NVMTL_NATIVE_CB_FB_EVENT_OVERFLOW       (1u << 2)

static inline uint32_t nvmtl_native_g2_cb_fallback_reasons(int g2_used, int n_enc, int blit_used,
                                                           int has_blit_rec, int has_compute_rec,
                                                           int uncommitted_enqueued, int event_overflow)
{
    if (!g2_used) return 0u;
    uint32_t r = 0u;
    if (n_enc != 1 || blit_used || has_blit_rec || has_compute_rec)
        r |= NVMTL_NATIVE_CB_FB_MIXED_ENCODER;
    if (uncommitted_enqueued) r |= NVMTL_NATIVE_CB_FB_UNCOMMITTED_ENQUEUE;
    if (event_overflow) r |= NVMTL_NATIVE_CB_FB_EVENT_OVERFLOW;
    return r;
}

/* ---- Wave 17 W17-NM1 (Item 269): mixed-encoder (Render G2 -> native MEC blit) CB split decision matrix ----
 *
 * A command buffer whose encoder sequence is exactly [render G2 pass(es)] followed by [one native MEC blit]
 * may execute wholly natively: the render segment runs on IP_GFX (single-pass G2 capture or the unified
 * multi-pass G2 coordinator) and the blit segment runs on IP_COMPUTE (MEC CP-DMA), ordered strictly by an
 * internal native event signaled from the render retirement callback (no GPU-side cross-ring packets).
 *
 * The decision is fail-closed: ANY other mixed pattern (blit->render, compute+render, interleaved encoders,
 * RADV-contaminated capture, uncommitted enqueued predecessor, event overflow, or an ineligible segment)
 * returns a FALLBACK_* verdict and the whole CB stays on the untouched RADV recording with zero native work. */

#define NVMTL_MIXED_ENC_KIND_RENDER 1u
#define NVMTL_MIXED_ENC_KIND_BLIT   2u
#define NVMTL_MIXED_ENC_KIND_OTHER  3u /* compute / parallel / acceleration / unknown */

typedef enum {
    NVMTL_MIXED_CB_NONE = 0,                  /* not a mixed render+blit CB (single encoder or unrelated) */
    NVMTL_MIXED_CB_RENDER_BLIT_CHAIN,         /* supported: render G2 then one final native MEC blit */
    NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ,  /* wrong encoder order/kind or extra encoder */
    NVMTL_MIXED_CB_FALLBACK_PRIOR_RADV,       /* capture contaminated by a prior RADV encoder */
    NVMTL_MIXED_CB_FALLBACK_UNCOMMITTED,      /* blocked by an uncommitted enqueued predecessor */
    NVMTL_MIXED_CB_FALLBACK_EVENT_OVERFLOW,   /* >1 wait/signal event recorded on the render capture */
    NVMTL_MIXED_CB_FALLBACK_RENDER_INELIGIBLE,/* render segment capture is ineligible / not validated */
    NVMTL_MIXED_CB_FALLBACK_BLIT_INELIGIBLE   /* blit record ineligible / empty / unsatisfied wait */
} nvmtl_mixed_cb_decision;

typedef struct {
    int g2_used;            /* CB has a G2 render capture */
    int render_kind;        /* 1 = single-pass G2 capture, 2 = unified multi-pass capture, 0 = none */
    int n_enc;              /* total encoders created on the CB */
    int render_encoders;    /* number of render encoders (1 single, N multipass) */
    int blit_used;          /* CB created a blit encoder under the native blit opt-in */
    int blit_after_render;  /* 1 iff the encoder sequence is exactly [render]*(N) + [blit] (1) */
    int has_compute_rec;    /* CB also recorded a compute encoder/record */
    int has_other_encoder;  /* CB also created a non-render/non-blit encoder */
    int render_eligible;    /* render capture mask == 0 and every pass is G2 */
    int blit_eligible;      /* blit record candidate, >0 ops, no unsatisfied wait / event overflow */
    int prior_radv;         /* capture poisoned by a prior RADV encoder */
    int uncommitted;        /* blocked by an uncommitted enqueued predecessor */
    int event_overflow;     /* CB event overflow */
} nvmtl_mixed_cb_inputs;

/* Pure-C encoder sequence check: exactly N>=1 render encoders followed by one blit encoder.
 * Returns 1 and writes *out_render_encoders on success; 0 fail-closed otherwise. */
static inline int nvmtl_mixed_cb_seq_render_then_blit(const uint8_t *seq, uint32_t n,
                                                      uint32_t *out_render_encoders)
{
    if (out_render_encoders) *out_render_encoders = 0u;
    if (!seq || n < 2u) return 0;
    for (uint32_t i = 0u; i + 1u < n; i++) {
        if (seq[i] != NVMTL_MIXED_ENC_KIND_RENDER) return 0;
    }
    if (seq[n - 1u] != NVMTL_MIXED_ENC_KIND_BLIT) return 0;
    if (out_render_encoders) *out_render_encoders = n - 1u;
    return 1;
}

static inline nvmtl_mixed_cb_decision nvmtl_mixed_cb_decide(const nvmtl_mixed_cb_inputs *in)
{
    if (!in) return NVMTL_MIXED_CB_NONE;
    if (!in->g2_used || !in->blit_used || in->n_enc < 2) return NVMTL_MIXED_CB_NONE;
    if (in->has_compute_rec || in->has_other_encoder) return NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ;
    if (in->render_encoders < 1 || in->n_enc != in->render_encoders + 1)
        return NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ;
    if (!in->blit_after_render) return NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ;
    if (in->prior_radv) return NVMTL_MIXED_CB_FALLBACK_PRIOR_RADV;
    if (in->uncommitted) return NVMTL_MIXED_CB_FALLBACK_UNCOMMITTED;
    if (in->event_overflow) return NVMTL_MIXED_CB_FALLBACK_EVENT_OVERFLOW;
    if (!in->render_eligible) return NVMTL_MIXED_CB_FALLBACK_RENDER_INELIGIBLE;
    if (!in->blit_eligible) return NVMTL_MIXED_CB_FALLBACK_BLIT_INELIGIBLE;
    return NVMTL_MIXED_CB_RENDER_BLIT_CHAIN;
}

/* ---- Wave 17 W17-NM1: overwrite-aware coherency + mixed-CB commit entry points --------------------------- */

/* Overwrite-aware desync recovery counter (new additive telemetry; existing key names unchanged). */
void nvmtl_vk_native_coh_recovery_stats(uint64_t *desync_recoveries);

/* Wave 17 W17-NM1: G2 commit with the per-CB plane usage table (overwrite-aware desync recovery). */
int nvmtl_vk_native_render_g2_commit_ex2(nvmtl_g2_runtime_capture *cap,
                                         void *wait_event, uint64_t wait_value, int wait_satisfied,
                                         void *signal_event, uint64_t signal_value,
                                         const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                         nvmtl_drv_complete_fn on_complete, void *user);

/* Wave 17 W17-NM1: unified multi-pass commit with the per-CB plane usage table. */
int nvmtl_vk_native_render_multipass_commit_ex(nvmtl_mp_cb_capture *cb,
                                               const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                               nvmtl_drv_complete_fn on_complete, void *user);

/* Wave 17 W17-NM1: fail-closed whole-CB mixed-encoder chain commits.
 * Validate/encode/acquire BOTH segments before submitting either; render (IP_GFX) and native MEC blit
 * (IP_COMPUTE) are enqueued atomically on the shared async ring with the blit ordered strictly after render
 * retirement by an internal native event. On any refusal nothing is submitted and all refs are released. */
int nvmtl_vk_native_render_g2_blit_chain_commit(nvmtl_g2_runtime_capture *cap,
                                                void *wait_event, uint64_t wait_value, int wait_satisfied,
                                                void *signal_event, uint64_t signal_value,
                                                const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                                nvmtl_drv_blit_rec *blit_rec,
                                                nvmtl_drv_complete_fn on_complete, void *user);
int nvmtl_vk_native_render_multipass_blit_chain_commit(nvmtl_mp_cb_capture *cb,
                                                       const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                                                       nvmtl_drv_blit_rec *blit_rec,
                                                       nvmtl_drv_complete_fn on_complete, void *user);

/* Wave 17 W17-NM1: expose whether a native blit record is eligible for the mixed chain (candidate, >0 ops,
 * no unsatisfied Metal wait, no event overflow). Pure-C helper mirroring the classifier input. */
static inline int nvmtl_mixed_cb_blit_rec_eligible(const nvmtl_drv_blit_rec *rec)
{
    if (!rec) return 0;
    if (!rec->candidate || rec->n_ops == 0u) return 0;
    if (rec->event_overflow) return 0;
    if (rec->has_wait && !rec->wait_satisfied) return 0;
    return 1;
}

/* Wave 17B (Item 269): an event-only native blit record (0 ops, created by encodeWaitForEvent:/
 * encodeSignalEvent: before or after a render encoder) can never submit. When no blit encoder ran on the
 * command buffer it must be dropped (Wave 14D semantics) so it neither blocks a single-encoder native G2
 * render commit nor counts a spurious mixed-encoder fallback. A record with real blit ops (the Wave 17
 * mixed Render G2 -> MEC blit chain), or any CB that created a blit encoder, is never dropped. */
static inline int nvmtl_blit_rec_event_only_drop(const nvmtl_drv_blit_rec *rec, int blit_used)
{
    return (rec && !blit_used && rec->n_ops == 0u) ? 1 : 0;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_DRIVER_H */
