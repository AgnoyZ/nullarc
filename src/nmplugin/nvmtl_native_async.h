/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_async.h - Stage 2D: the true async multi-command-buffer native compute runtime.
 *
 * Stage 2B's nvmtl_native_rt_commit() submitted ONE command buffer and waited for its fence before returning.
 * This is the streaming version: a ring of NVMTL_NATIVE_ASYNC_DEPTH independent slots, each owning its own 64 KiB
 * IB BO, its own Set-0 descriptor-table BO in the kernel's high GPUVM window, and its own staged/zero-copy buffer
 * bindings acquired from a BO reuse pool on submit and returned on retirement.
 *
 * THE CONTRACT, per submission:
 *
 *   nvmtl_native_async_submit()   validates every dispatch (Wave32, s_endpgm, alignment, USER_SGPR), gates every
 *                                 ISA/table/BDA/buffer address against the VMID B arena and VMID A poison set,
 *                                 stages inputs (or binds zero-copy native-backed buffers), writes the Set-0 tables
 *                                 into this slot's table BO, encodes the whole command buffer's dispatches into one
 *                                 IB, runs the mandatory CP packet walk (nvmtl_pm4_validate_ib) AND the whole-IB
 *                                 poison scan, submits ONCE through the transport to get a seqno, enqueues the slot,
 *                                 and RETURNS IMMEDIATELY. It never calls wait_seq.
 *
 *                                 A refusal at validate/gate/encode submits NOTHING, releases every BO it acquired
 *                                 and returns an error; no slot is consumed and no callback runs.
 *
 *   completion                    A dedicated background retirement thread (started by open()) retires slots in
 *                                 strict FIFO order via wait_seq. For each retired slot it drains staged outputs to
 *                                 host memory, advances the slot's signaled nvmtl_native_event, invokes the
 *                                 completion callback, and ONLY THEN returns the pooled BOs and the ring slot.
 *
 *   wait_event / wait_value       An optional event dependency is enforced without blocking the caller. If the
 *                                 event is not yet at wait_value, the encoded slot is enqueued as deferred and the
 *                                 background thread submits it (in FIFO order, so the GPU still sees submission
 *                                 order) once event->value >= wait_value. A signaling command buffer must have
 *                                 been submitted before the waiting one; a Metal queue orders its command buffers
 *                                 that way. Callbacks run on the retirement thread and must not block on the ring.
 *
 *   backpressure                  When all 16 ring slots are occupied, submit waits on the retirement thread to
 *                                 free the oldest slot rather than overflowing or failing.
 *
 *   events                        nvmtl_native_event is a monotonic uint64_t counter with a condvar wait: the
 *                                 same shape as MTLEvent / MTLSharedEvent. Signal only ever raises the value.
 *
 * Transport-agnostic: the caller hands in the five-operation nvmtl_pm4_transport plus two optional helpers
 * (window-aware BO allocation and CPU-map lookup). The in-memory host-backed mock in the unit tests and the live
 * nvmtl_pm4_phxn_c transport both plug in here unchanged.
 *
 * Pure C11 + pthreads: no Vulkan, no IOKit, no Objective-C. Compiles under ASan/UBSan; tests drive it against the
 * mock with zero device access.
 */
#ifndef NVMTL_NATIVE_ASYNC_H
#define NVMTL_NATIVE_ASYNC_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_tex.h"
#include "nvmtl_air_nir_abi.h"
#include "nvmtl_native_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_NATIVE_ASYNC_DEPTH          16u
/* Wave 16 W16-NM2: 32768 dwords (128 KiB per slot) aligned with NVMTL_G2_RUNTIME_MAX_IB_DWORDS so large
 * native G2 passes (up to 256 draws / MRT4 / multi-clear) never fail late with IO_OR_SUBMIT. */
#define NVMTL_NATIVE_ASYNC_IB_DWORDS      32768u   /* 128 KiB per slot */
#define NVMTL_NATIVE_ASYNC_TABLE_SLOTS    NVMTL_PM4_BATCH_MAX_DISPATCHES  /* 256 tables per slot BO */
/* One table slot is sized for both the full 32-binding Set-0 storage-buffer band (512 B) and P2 mixed
 * buffer + 2D linear texture (T#, 32 B) + sampler (S#, 16 B) tables up to 1024 B (256 slots * 1 KiB = 256 KiB
 * per ring slot BO). */
#define NVMTL_NATIVE_ASYNC_TABLE_STRIDE   NVMTL_SET0_MIXED_MAX_BYTES
#define NVMTL_NATIVE_ASYNC_MAX_BINDINGS   16u      /* buffers per command buffer */
#define NVMTL_NATIVE_ASYNC_MAX_DISPATCHES NVMTL_PM4_BATCH_MAX_DISPATCHES
/* Wave 14E (Item 259): distinct shader ISA pool. Registration is content-addressed: an identical ISA returns the
 * existing aligned GPU VA without allocating a BO or consuming a slot, so a steady-state renderer that registers
 * VS+PS every pass uses 2 slots total. Wave 16 W16-NM2 raises the pool 256 -> 1024 entries and adds bounded LRU
 * eviction: when the pool is full, the least-recently-used shader that has been retired from every in-flight IB
 * (and was registered before the latest submitted IB epoch) is freed and recycled; a shader still referenced by
 * any queued/submitted slot is never freed, and exhaustion with no evictable candidate fails closed cleanly. */
#define NVMTL_NATIVE_ASYNC_MAX_SHADERS    1024u
#define NVMTL_NATIVE_ASYNC_WAIT_FOREVER   UINT64_MAX

/* Return codes beyond nvmtl_pm4_status: -2 is a wait timeout, -1 a bad argument / unopened runtime. */
#define NVMTL_NATIVE_ASYNC_ERR_ARG        (-1)
#define NVMTL_NATIVE_ASYNC_ERR_TIMEOUT    (-2)

/* ---- nvmtl_native_event: monotonic uint64 counter, MTLEvent-shaped -------------------------------------------- */

typedef struct nvmtl_native_event {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    uint64_t        value;
    int             initialized;
} nvmtl_native_event;

int nvmtl_native_event_init(nvmtl_native_event *e);
void nvmtl_native_event_destroy(nvmtl_native_event *e);
/* Monotonic: raises the value to `value` if greater, never lowers it, and wakes every waiter. */
void nvmtl_native_event_signal(nvmtl_native_event *e, uint64_t value);
/* Block until value >= wanted or timeout_ns elapses (0 = non-blocking poll, NVMTL_NATIVE_ASYNC_WAIT_FOREVER =
 * block until signaled). Returns 1 when satisfied, 0 on timeout, -1 on a bad/uninitialised event. */
int nvmtl_native_event_wait(nvmtl_native_event *e, uint64_t value, uint64_t timeout_ns);
uint64_t nvmtl_native_event_value(nvmtl_native_event *e);

/* ---- transport helpers ---------------------------------------------------------------------------------------- */

/* Optional helpers. `bo_alloc_window` allocates a BO in the low (high == 0) or kernel high (high != 0) window;
 * when NULL the runtime falls back to nvmtl_pm4_transport::bo_alloc and refuses a high request unless the
 * returned VA is in the reported high window. `bo_cpu_map` returns a BO's CPU mapping; it is required because the
 * runtime writes IB dwords, descriptor tables and staged bytes through it. `ctx` is passed to both. */
typedef struct {
    int (*bo_alloc_window)(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                           uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size);
    void *(*bo_cpu_map)(void *ctx, uint32_t handle);
    void *ctx;
} nvmtl_native_async_maps;

/* ---- per-command-buffer description ---------------------------------------------------------------------------- */

/* One buffer bound by the dispatches. Staged buffers (is_native_backed == 0) get a VMID B staging BO from the
 * pool; input copies host -> BO before submit and output copies BO -> host after retirement. Zero-copy buffers
 * (is_native_backed == 1) are already VMID B memory the caller owns: the runtime admits `native_va` in the arena
 * and never copies or frees it. `vmid_a`, when non-zero, is the RADV GPUVA of the same host buffer and is
 * registered as poison so it can never reach the IB. */
typedef struct {
    const void *host;
    size_t      size;
    uint64_t    vmid_a;
    int         input;
    int         output;
    int         is_native_backed;
    uint64_t    native_va;
    uint32_t    native_handle;
} nvmtl_native_async_buffer;

/* Stage 3 Phase 5C: the AIR -> NIR -> ACO dispatch layout carried by one nvmtl_native_async_dispatch.
 *
 * `slots` and `scalar` are the compiled allocation layout; `buffer_index[k]` is the index into the submit's
 * `buffers` array for AIR buffer slot k. In DIRECT mode the runtime writes each buffer BDA (low/high) and each
 * scalar word into USER_DATA at the exported slot offsets. In ARG_TABLE mode it writes an 8-byte-aligned table BO
 * in the VMID B arena with the same slot layout and passes its 64-bit GPUVA in USER_DATA[0:1] (user_sgpr 2).
 * When scratch_bytes_per_wave > 0 the runtime allocates a scratch BO of at least scratch_size bytes and the
 * encoder emits COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI + COMPUTE_TMPRING_SIZE (GFX11). */
/* Stage 3 Phase 5C / Phase 10 / Phase 12: one opt-in Set-0 T#/S# descriptor-table slot carried by an AIR layout.
 * AIR metadata lays textures/samplers out at 32-byte strides (`table_byte_off = metadata_slot * 32`).
 * For TEXTURE_2D / TEXTURE_2D_ARRAY, `buffer_index` names the 256B-aligned linear pixel backing in
 * desc->buffers and `tex_*` carry format/dimensions/pitch (plus `tex_array_len` for 2D-array layers); for
 * SAMPLER, `sampler` carries the inline GFX11 S# parameters. */
typedef struct {
    uint32_t                 kind;            /* NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D, _TEXTURE_2D_ARRAY or _SAMPLER */
    uint32_t                 metal_index;     /* Metal [[texture(N)]] / [[sampler(N)]] binding index */
    uint32_t                 table_byte_off;  /* 32-byte-aligned offset in the Set-0 descriptor table BO */
    uint32_t                 access_write;    /* texture: 1 storage write, 0 read/sample; sampler: 0 */
    uint32_t                 buffer_index;    /* texture: index into submit desc->buffers */
    nvmtl_gfx11_tex_format   tex_format;      /* TEXTURE_2D / TEXTURE_2D_ARRAY pixel format */
    uint32_t                 tex_width;
    uint32_t                 tex_height;
    uint32_t                 tex_array_len;   /* 0 for TEXTURE_2D; 1..8192 layers for TEXTURE_2D_ARRAY */
    uint32_t                 tex_row_pitch;   /* 256-byte aligned linear row pitch in bytes */
    nvmtl_gfx11_sampler_desc sampler;         /* SAMPLER parameters */
} nvmtl_native_async_air_tex_slot;

#define NVMTL_NATIVE_ASYNC_AIR_MAX_TEX_SLOTS 32u
#define NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D 0u
#define NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER    1u
#define NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY 2u

typedef struct {
    uint32_t arg_abi;                 /* NULLARC_AIR_NIR_LAYOUT_DIRECT or _ARG_TABLE */
    uint32_t user_sgpr_count;
    uint32_t arg_buffer_bytes;        /* arg-table mode: padded table size in bytes */
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t n_arg_slots;
    nullarc_air_nir_arg_slot slots[NULLARC_AIR_NIR_MAX_SLOTS];
    uint32_t buffer_index[NULLARC_AIR_NIR_MAX_BUFFERS];   /* index into submit desc->buffers */
    uint32_t scalar[NULLARC_AIR_NIR_MAX_SCALARS];         /* inline 32-bit scalar words */
    uint32_t scratch_bytes_per_wave;  /* 0 = no scratch */
    uint64_t scratch_size;            /* required scratch BO size when scratch_bytes_per_wave != 0 */

    /* Opt-in AIR 2D texture/sampler Set-0 descriptor table (Phase 10, gated by NVMTL_AIR_COMPILER_TEX=1).
     * Zero / desc_table_sgpr_offset == 0 for pure-buffer AIR shaders. When has_textures != 0 the runtime
     * writes the AIR T#/S# table into this dispatch's slot BO at desc_table_bytes and supplies the 64-bit
     * table GPUVA through the DESC_TABLE slot (direct USER_DATA) or USER_DATA[2:3] (arg-table mode). */
    uint32_t has_textures;
    uint32_t n_textures;
    uint32_t n_samplers;
    uint32_t desc_table_sgpr_offset;  /* USER_DATA word offset of the 2-word descriptor-table pointer */
    uint32_t desc_table_bytes;        /* descriptor table bytes to materialize (<= TABLE_STRIDE) */
    uint32_t n_tex_slots;             /* entries in tex_slots[] (metadata order) */
    nvmtl_native_async_air_tex_slot tex_slots[NVMTL_NATIVE_ASYNC_AIR_MAX_TEX_SLOTS];
} nvmtl_native_async_air_layout;

/* P2: one entry in a mixed Set-0 descriptor table (storage buffer V#, 2D LINEAR texture T#, or sampler S#).
 * For STORAGE_BUFFER, `buffer_index` names a slot in desc->buffers (or NVMTL_NATIVE_ASYNC_UNBOUND) and
 * `stride_bytes` is the element stride (default 4). For SAMPLED_IMAGE / STORAGE_IMAGE, `buffer_index` names
 * the 256B-pitch-aligned linear pixel backing in desc->buffers and `tex_*` carry format/dimensions/pitch.
 * For SAMPLER, `sampler` carries the inline GFX11 S# parameters (`buffer_index` is unused). */
typedef struct {
    uint32_t                 binding;       /* SPIR-V Set-0 binding number */
    nvmtl_set0_desc_kind     kind;          /* STORAGE_BUFFER / SAMPLED_IMAGE / STORAGE_IMAGE / SAMPLER */
    uint32_t                 buffer_index;  /* index into desc->buffers, or NVMTL_NATIVE_ASYNC_UNBOUND */
    uint32_t                 stride_bytes;  /* STORAGE_BUFFER element stride (0 -> 4) */
    nvmtl_gfx11_tex_format   tex_format;    /* SAMPLED_IMAGE / STORAGE_IMAGE pixel format */
    uint32_t                 tex_width;
    uint32_t                 tex_height;
    uint32_t                 tex_row_pitch; /* 256-byte aligned row pitch in bytes */
    nvmtl_gfx11_sampler_desc sampler;       /* SAMPLER parameters */

    /* P3 additive fields for 2D / 2D-Array writable storage UAV textures.
     * All zero preserves P2 behavior byte-for-byte. */
    uint32_t                 tex_array_len;    /* 0 for 2D; 1..8192 for 2D-Array */
    uint32_t                 tex_slice_stride; /* 0 = canonical row_pitch * height; or explicit >= canonical */
    uint32_t                 tex_sample_count; /* 0 or 1 = non-MSAA; >1 refused fail-closed */
    uint32_t                 tex_mip_levels;   /* 0 or 1 = single-mip; >1 refused fail-closed */
    int                      uav_writable;     /* 1 = writable UAV storage texture; 0 refused under p3_uav_strict */
    int                      p3_uav_strict;    /* 1 = enforce strict P3 UAV SRD validation & format/type gate */
} nvmtl_native_async_set0_entry;

/* One dispatch in a command buffer. `d.user_data` is ignored for the Set-0 shape (the runtime builds it from the
 * table) and for the BDA shape the leading pairs are filled from bda_buffer_index. When `air` is non-zero the
 * dispatch is encoded from `air_layout` instead (Stage 3 Phase 5C); the Set-0 and BDA fields must be zero. */
typedef struct {
    nvmtl_pm4_stage1c_dispatch d;
    int      need_barrier;
    int      same_pipeline;

    int      air;                     /* Stage 3 Phase 5C: use air_layout for USER_DATA / scratch */
    nvmtl_native_async_air_layout air_layout;

    /* Set-0 shape (set0_ptr_sgprs != 0):
     *   - Legacy buffer-only shape (`set0_mixed == 0`): bindings 0..n_set0_bindings-1 name indices into the
     *     submit's buffer array, or NVMTL_NATIVE_ASYNC_UNBOUND.
     *   - P2 mixed shape (`set0_mixed != 0`): `set0_entries[0..n_set0_entries-1]` describe buffers + 2D linear
     *     textures + samplers placed using RADV's exact 2-pass 16B/32B GFX11 descriptor layout.
     * `n_scalars` push-constant words follow the set pointer in both shapes. */
    uint32_t set0_ptr_sgprs;
    uint32_t n_set0_bindings;
    uint32_t set0_buffer_index[NVMTL_PM4_SET0_MAX_BINDINGS];
    uint32_t set0_stride_bytes[NVMTL_PM4_SET0_MAX_BINDINGS];

    int      set0_mixed;
    uint32_t n_set0_entries;
    nvmtl_native_async_set0_entry set0_entries[NVMTL_SET0_MIXED_MAX_ENTRIES];

    uint32_t n_scalars;
    uint32_t scalars[NVMTL_PM4_MAX_USER_DATA];

    /* BDA shape (set0_ptr_sgprs == 0): the runtime writes the leading 64-bit pairs from the named buffers. */
    uint32_t n_bda_buffers;
    uint32_t bda_buffer_index[NVMTL_PM4_MAX_USER_DATA / 2];
    int      bda_has_scalar;
    uint32_t bda_scalar;

    /* P1 indirect dispatch. When `indirect` is non-zero the grid is read by the CP from the 3 x uint32 args at
     * desc->buffers[indirect_buffer_index] + indirect_offset, and `d.grid` is ignored. The named buffer MUST be
     * native-backed (is_native_backed == 1: a P0 persistent VMID B zero-copy BO); a staged or unbindable args
     * buffer is refused in prevalidate, never submitted. */
    int      indirect;
    uint32_t indirect_buffer_index;
    uint32_t indirect_offset;

    /* P2 dynamic threadgroup LDS, atomics coherency gate & batched indirect dispatch metadata.
     * All zero preserves P0/P1 behavior byte-for-byte. */
    int                       p2_lds_enable;      /* 1 = patch COMPUTE_PGM_RSRC2.LDS_SIZE from static+dynamic LDS */
    uint32_t                  p2_static_lds_bytes;
    nvmtl_native_p2_lds_state p2_lds_state;
    nvmtl_native_atomic_op    p2_atomic_op;       /* NVMTL_NATIVE_ATOMIC_NONE when shader uses no gated atomics */
    int                       p2_atomic_shared;   /* 1 = buffer shared across dispatches; forces CS_PARTIAL_FLUSH + ACQUIRE_MEM */

    /* P3 writable storage texture (UAV image store) post-write coherency flags.
     * All zero preserves P0/P1/P2 behavior byte-for-byte. */
    int                       p3_uav_store;          /* 1 = dispatch writes UAV storage image; forces inter-dispatch flush */
    int                       p3_uav_trailing_flush; /* 1 = emit CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381) after final dispatch */
} nvmtl_native_async_dispatch;

#define NVMTL_NATIVE_ASYNC_UNBOUND UINT32_MAX

typedef void (*nvmtl_native_async_complete_fn)(void *user, uint64_t seqno, nvmtl_pm4_status status);

typedef struct {
    const nvmtl_native_async_buffer   *buffers;
    uint32_t                           n_buffers;
    const nvmtl_native_async_dispatch *dispatches;
    uint32_t                           n_dispatches;

    /* Optional cross-CB ordering: do not submit until wait_event->value >= wait_value. When wait_event is NULL or
     * already satisfied the IB is submitted synchronously inside submit() (still without waiting for it). */
    nvmtl_native_event *wait_event;
    uint64_t            wait_value;

    /* Optional completion event: raised to signal_value (monotonically) when this submission retires. */
    nvmtl_native_event *signal_event;
    uint64_t            signal_value;

    /* Invoked on the retirement thread strictly in FIFO order, after outputs are drained and the signal event is
     * raised, and before the slot/BOs are recycled. */
    nvmtl_native_async_complete_fn on_complete;
    void               *user;
} nvmtl_native_async_submit_desc;

typedef struct {
    uint64_t submits;               /* command buffers enqueued */
    uint64_t completed;             /* retired with NVMTL_PM4_OK */
    uint64_t failed;                /* completed with an error status */
    uint64_t deferred;              /* enqueued behind an unsatisfied wait_event */
    uint64_t backpressure_waits;    /* submit calls that had to wait for a ring slot */
    uint64_t bytes_staged_in;
    uint64_t bytes_staged_out;
    uint64_t staged_copies;         /* number of host <-> VMID B staging copies actually performed */
    uint64_t dispatches;
    uint64_t set0_tables_written;
    uint64_t zero_copy_binds;
    uint64_t zero_copy_bindings;    /* P0: zero-copy binding count (is_native_backed = 1), same events as zero_copy_binds */
    uint64_t dispatches_indirect;   /* P1: dispatches encoded as PKT3_DISPATCH_INDIRECT */
    uint64_t dispatches_textures;   /* P2: dispatches using mixed Set-0 texture/sampler tables */
    uint64_t bo_allocs;
    uint64_t bo_pool_hits;
    uint64_t bo_frees;
    uint64_t vmid_refusals;
    uint64_t ib_dwords_total;
    uint64_t air_dispatches;        /* Stage 3 Phase 5C: dispatches encoded from an AIR layout */
    uint64_t dispatches_p2_lds;     /* P2: dispatches encoded with dynamic threadgroup LDS */
    uint64_t dispatches_p2_atomics; /* P2: dispatches encoded with gated buffer/TG atomics */
    uint64_t dispatches_p2_indirect_batched; /* P2: batched indirect dispatches (2+ indirect in one CB) */
    uint64_t p2_barriers_emitted;   /* P2: inter-dispatch CS_PARTIAL_FLUSH + ACQUIRE_MEM barriers inserted */
    uint64_t p2_rejects[NVMTL_NATIVE_P2_REJECT_REASON_COUNT]; /* P2: fail-closed reject counts */
    uint64_t dispatches_p3_uav;     /* P3: dispatches with strict 2D/2D-Array UAV storage textures */
    uint64_t p3_uav_coherency_flushes; /* P3: post-UAV-store CS_PARTIAL_FLUSH + ACQUIRE_MEM flushes emitted */
    uint64_t shaders_registered;    /* Wave 14E: distinct shader ISAs that allocated a BO + slot */
    uint64_t shader_reuse_hits;     /* Wave 14E: identical-ISA registrations served from the existing slot */
    uint64_t shaders_evicted;       /* Wave 16 W16-NM2: idle LRU shaders evicted to admit a new ISA */
} nvmtl_native_async_stats;

typedef struct nvmtl_native_async nvmtl_native_async;

/* Open the runtime. Allocates the 16 slot IB BOs and starts the retirement thread. `va_low`/`va_high` and
 * `high_low`/`high_high` are the kernel-reported GPUVM windows (0/0 = not reported). `timeout_ns` is the per
 * submission retirement timeout (0 -> 2 s). Returns 0 on success, -1 on a bad argument/allocation failure. */
int nvmtl_native_async_open(nvmtl_native_async **out, nvmtl_pm4_transport t, nvmtl_native_async_maps maps,
                            uint64_t va_low, uint64_t va_high, uint64_t high_low, uint64_t high_high,
                            uint64_t timeout_ns);

/* Join the retirement thread, retire/cancel anything left, free every BO (including pooled ones) and destroy the
 * runtime. Safe on NULL. */
void nvmtl_native_async_close(nvmtl_native_async *rt);

/* Upload one compiled shader's ISA into a VMID B BO and return its 256-byte-aligned GPU address. The BO lives
 * until close or until it is evicted as an idle LRU entry (never while referenced by an in-flight IB). Refuses an
 * ISA that is empty or whose last non-padding dword is not s_endpgm; trailing GFX11 s_code_end / s_nop 0
 * (0xBF9F0000) instruction-prefetch padding after s_endpgm is accepted and uploaded intact with the rest of the
 * ISA (never truncated; the G0/G2 reference clear shaders end in s_endpgm + 5x 0xBF9F0000).
 * Registration is content-addressed: an identical ISA (same dword length and exact bytes) returns the
 * already-registered aligned GPU VA without a new BO allocation or pool slot, even when the pool is full.
 * Returns 0 on success, -1 on refusal. */
int nvmtl_native_async_register_shader(nvmtl_native_async *rt, const uint32_t *isa, uint32_t isa_dwords,
                                       uint64_t *out_isa_gpu_va);

/* Enqueue and (when no wait dependency defers it) submit one command buffer without waiting for it. On success
 * returns NVMTL_PM4_OK and, when out_seqno is non-NULL, writes the transport seqno (0 when deferred). On a
 * validation/gate/encode refusal returns the refusal, submits nothing and consumes no slot. */
nvmtl_pm4_status nvmtl_native_async_submit(nvmtl_native_async *rt, const nvmtl_native_async_submit_desc *desc,
                                           uint64_t *out_seqno);

/* P3B: raw pre-encoded, pre-validated GFX11 MEC IB submission on the shared IP_COMPUTE async ring.
 * Used by NVMTL_BLIT_BACKEND=native so blit command buffers execute in strict FIFO order on the exact same
 * VMID B context and retirement thread as native compute command buffers. `ib_dwords` must already include the
 * proven 2-dword 0xFFFF1000 tail and pass nvmtl_pm4_gfx11_blit_validate_ib() before calling. `poison_va`/`poison_size`
 * are registered into the runtime poison table and scanned across the whole IB before enqueueing. On any refusal
 * nothing is submitted and no slot is consumed. */
nvmtl_pm4_status nvmtl_native_async_submit_raw_ib(nvmtl_native_async *rt,
                                                  const uint32_t *ib, size_t ib_dwords,
                                                  const uint64_t *poison_va, const uint64_t *poison_size,
                                                  uint32_t n_poison,
                                                  nvmtl_native_event *wait_event, uint64_t wait_value,
                                                  nvmtl_native_event *signal_event, uint64_t signal_value,
                                                  nvmtl_native_async_complete_fn on_complete, void *user,
                                                  uint64_t *out_seqno);

/* Item 166: raw pre-encoded GFX11 IB submission with an explicit IP type (NVMTL_PM4_IP_GFX for
 * native render, NVMTL_PM4_IP_COMPUTE for compute/blit). Same validation/poison/tail-NOP contract
 * as nvmtl_native_async_submit_raw_ib(), which remains a wrapper selecting NVMTL_PM4_IP_COMPUTE. */
nvmtl_pm4_status nvmtl_native_async_submit_raw_ib_ip(nvmtl_native_async *rt,
                                                     const uint32_t *ib, size_t ib_dwords,
                                                     const uint64_t *poison_va, const uint64_t *poison_size,
                                                     uint32_t n_poison,
                                                     nvmtl_native_event *wait_event, uint64_t wait_value,
                                                     nvmtl_native_event *signal_event, uint64_t signal_value,
                                                     nvmtl_native_async_complete_fn on_complete, void *user,
                                                     nvmtl_pm4_ip_type ip,
                                                     uint64_t *out_seqno);

/* Wave 17 W17-NM1 (Item 269): atomically enqueue two raw pre-encoded IBs on the shared ring in strict FIFO
 * order (used for the mixed Render G2 (IP_GFX) -> native MEC blit (IP_COMPUTE) CB split). Both IBs, their
 * poison tables and both ring slots are validated/reserved under the runtime lock BEFORE either is submitted
 * to hardware: on any refusal nothing is submitted, no slot is consumed, and no callback runs. The second
 * slot is deferred until `chain_event` reaches `chain_value`; the caller signals that internal event from the
 * first slot's retirement callback (retirement thread), so the blit can never run before the render retires.
 * `chain_event` must be a live event below `chain_value` at enqueue time. */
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
                                                        uint64_t *out_seqno_second);

/* Non-blocking: submit any deferred slots whose wait is satisfied and retire whatever has completed with a
 * zero-timeout WAITSEQ query. Writes the number retired this call to *out_completed (optional). Returns the
 * number retired, or -1 on a bad argument. */
int nvmtl_native_async_poll(nvmtl_native_async *rt, uint32_t *out_completed);

/* Wait until every active slot has completed, or timeout_ns elapses (NVMTL_NATIVE_ASYNC_WAIT_FOREVER allowed).
 * Returns 0 when all completed, NVMTL_NATIVE_ASYNC_ERR_TIMEOUT on timeout, NVMTL_NATIVE_ASYNC_ERR_ARG on a bad
 * argument. */
int nvmtl_native_async_wait(nvmtl_native_async *rt, uint64_t timeout_ns);

/* Wait for every active slot to retire, complete and recycle. Same return convention as wait. */
int nvmtl_native_async_drain_all(nvmtl_native_async *rt, uint64_t timeout_ns);

void nvmtl_native_async_stats_get(nvmtl_native_async *rt, nvmtl_native_async_stats *out);

/* Number of active (in-flight, deferred or completing) ring slots. */
uint32_t nvmtl_native_async_inflight(nvmtl_native_async *rt);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_ASYNC_H */
