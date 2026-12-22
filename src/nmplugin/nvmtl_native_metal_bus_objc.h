/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_metal_bus_objc.h - Item 191 (P9-1): Objective-C-safe bridge for
 * the unified opt-in Native Metal execution bus.
 *
 * NVMTLObjects.h already includes nvmtl_native_driver.h, whose headers define
 * enumerators that collide with the standalone native subsystem headers pulled
 * in by nvmtl_native_metal_bus.h. This header therefore stays self-contained
 * (plain C types only) so NVMTLDevice.m / NVMTLObjects.m can call the opt-in
 * bus lifecycle, diagnostics, telemetry and fail-closed routing gates without
 * importing any bus internals. All functions are implemented in
 * nvmtl_native_metal_bus.c and compile identically in pure C11 offline tests.
 *
 * Strictly default-OFF and fail-closed:
 *   - nvmtl_native_bus_objc_device_init() parses NVMTL_BACKEND once per device
 *     lifetime. When unset/empty/radv, is_enabled() stays 0 and no allocation
 *     or bus handle creation happens.
 *   - A bus handle is created only after an explicit call to
 *     nvmtl_native_bus_objc_configure_transport_raw() with a complete
 *     nvmtl_native_transport_ops vtable (see nvmtl_native_metal_bus.c). No
 *     live IOKit/GPU transport is ever constructed by this bridge.
 *   - Unsupported operations fall back (PASSTHROUGH) unless
 *     NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED is set, in which case they fail
 *     closed (REJECT). Invalid operations, and any routing while a device is
 *     quarantined, always reject.
 */
#ifndef NVMTL_NATIVE_METAL_BUS_OBJC_H
#define NVMTL_NATIVE_METAL_BUS_OBJC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_NATIVE_BUS_OBJC_CACHE_DIR_MAX 1024u

/* Numeric mirrors of nvmtl_native_bus_status; static_asserted in the .c. */
typedef enum {
    NVMTL_NATIVE_BUS_OBJC_STATUS_OK = 0,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED = 1,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID = 2,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_NOMEM = 3,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_CORE = 4,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_RESIDENCY = 5,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_UNSUPPORTED = 6,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_CAPACITY = 7,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_PENDING = 8,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_QUARANTINED = 9,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_TIMEOUT = 10,
    NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_STATE = 11
} nvmtl_native_bus_objc_status;

typedef enum {
    NVMTL_NATIVE_BUS_OBJC_VERDICT_NATIVE_OK = 0,
    NVMTL_NATIVE_BUS_OBJC_VERDICT_FALLBACK_UNSUPPORTED,
    NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID,
    NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_QUARANTINED
} nvmtl_native_bus_objc_verdict;

/* Numeric mirrors of nvmtl_native_route_reason; static_asserted in the .c. */
typedef enum {
    NVMTL_NATIVE_BUS_OBJC_REASON_NONE = 0,
    NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED = 1,
    NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP = 2,
    NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_FORMAT = 3,
    NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_TILING = 4,
    NVMTL_NATIVE_BUS_OBJC_REASON_STRICT_FAIL_CLOSED = 5,
    NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG = 6,
    NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE = 7,
    NVMTL_NATIVE_BUS_OBJC_REASON_MISALIGNED = 8,
    NVMTL_NATIVE_BUS_OBJC_REASON_OVERLAP = 9,
    NVMTL_NATIVE_BUS_OBJC_REASON_RESIDENCY_MISSING = 10,
    NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED = 11,
    NVMTL_NATIVE_BUS_OBJC_REASON_IB_CAPACITY = 12,
    NVMTL_NATIVE_BUS_OBJC_REASON_PM4_MALFORMED = 13,
    NVMTL_NATIVE_BUS_OBJC_REASON_QUARANTINED = 14,
    NVMTL_NATIVE_BUS_OBJC_REASON_CORE_ERROR = 15,
    NVMTL_NATIVE_BUS_OBJC_REASON_MP_REJECTED = 16,
    NVMTL_NATIVE_BUS_OBJC_REASON_PRESENT_STATE = 17,
    NVMTL_NATIVE_BUS_OBJC_REASON_QUERY_ERROR = 18,
    NVMTL_NATIVE_BUS_OBJC_REASON_ICB_ERROR = 19,
    NVMTL_NATIVE_BUS_OBJC_REASON_ARGBUF_ERROR = 20,
    NVMTL_NATIVE_BUS_OBJC_REASON_FUNCCONST_ERROR = 21,
    NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY = 22,
    NVMTL_NATIVE_BUS_OBJC_REASON_STATE = 23,
    NVMTL_NATIVE_BUS_OBJC_REASON_TIMEOUT = 24
} nvmtl_native_bus_objc_reason;

typedef enum {
    NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT = 0,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_EVENT,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_HEAP,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_PRESENT,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_ICB,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_QUERY,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_ARGBUF,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_FUNCCONST,
    NVMTL_NATIVE_BUS_OBJC_ENTRY_COUNT
} nvmtl_native_bus_objc_entry;

typedef enum {
    NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH = 0, /* disabled or unsupported fallback: existing path untouched */
    NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK = 1,   /* opt-in bus active and accepted the operation */
    NVMTL_NATIVE_BUS_OBJC_GATE_REJECT = 2       /* fail closed: invalid, unsupported under strict, or quarantined */
} nvmtl_native_bus_objc_gate;

/* Where the production bridge obtains its PhxBringup ('N48N') transport. */
typedef enum {
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE = 0,
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED = 1,          /* nvmtl_ss_connection() when RADV adopted one; else owned system transport */
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_EXPLICIT_BORROWED = 2,
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_MOCK_IOKIT = 3,             /* offline injected nvmtl_phx_iokit_ops, borrowed connection */
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_SYSTEM = 4,           /* owned connection via system IOKit (requires allow_system_iokit) */
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT = 5,       /* offline injected nvmtl_phx_iokit_ops, owned connection + contexts */
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED = 6,           /* Wave 11 / W11-NM2: submit-capable shared VMID-B connection (g_native_phxn) */
    NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED_MOCK_IOKIT = 7 /* offline injected nvmtl_phx_iokit_ops, shared-submit VMID-B + contexts */
} nvmtl_native_bus_objc_transport_source;

/* Session token: the ObjC command-buffer / heap / event / fence object pointer. Opaque to this header. */
typedef void *nvmtl_native_bus_objc_token;

typedef struct {
    int  verdict;      /* numeric mirror of nvmtl_native_route_verdict */
    int  reason;       /* numeric mirror of nvmtl_native_route_reason */
    int32_t detail;
    const char *operation; /* static string, never owned */
} nvmtl_native_bus_objc_decision;

typedef struct {
    int      parsed;
    int      enabled;
    int      transport_configured;
    int      bus_created;
    int      strict_fail_closed;
    int      shadow_diff;
    int      quarantined;
    int      transport_source;        /* nvmtl_native_bus_objc_transport_source */
    int      takeover_enabled;        /* NVMTL_NATIVE_BUS_TAKEOVER=1 */
    uint64_t routing_calls;
    uint64_t routing_native_ok;
    uint64_t routing_fallbacks;
    uint64_t routing_rejects;
    uint64_t transport_failures;
    uint64_t sessions_opened;
    uint64_t sessions_committed;
    uint64_t sessions_discarded;
    uint64_t bus_takeover_commits;
    uint64_t bus_takeover_fallbacks;
    uint64_t submits_fail_transport;
    char     cache_dir[NVMTL_NATIVE_BUS_OBJC_CACHE_DIR_MAX];
} nvmtl_native_bus_objc_diag;

typedef struct {
    uint64_t bus_cmdbufs_created;
    uint64_t bus_cmdbufs_committed;
    uint64_t bus_blit_ops;
    uint64_t bus_compute_ops;
    uint64_t bus_render_ops;
    uint64_t bus_present_ops;
    uint64_t bus_icb_execs;
    uint64_t bus_query_samples;
    uint64_t bus_argbuf_residency_checks;
    uint64_t bus_funcconst_specializations;
    uint64_t bus_fallbacks;
    uint64_t bus_quarantine_rejects;
    uint64_t bus_invalid_rejects;
    uint64_t bus_present_retired;
    uint64_t bus_mp_submits;
    uint64_t bus_render_ext_ops;
    uint64_t bus_events_signaled;
    uint64_t bus_events_waited;
    uint64_t bus_fences_updated;
    uint64_t bus_fences_waited;
    uint64_t bus_resources_registered;
    uint64_t bus_resources_unregistered;
    uint64_t bus_pipelines_released;
    /* Wave 10 / W10-NM2: unified-bus TAKEOVER commit and per-op blit counters. */
    uint64_t bus_takeover_commits;
    uint64_t bus_takeover_fallbacks;
    uint64_t bus_blit_b2t_ops;
    uint64_t bus_blit_t2b_ops;
    uint64_t bus_blit_t2t_ops;
    uint64_t bus_blit_mipmap_ops;
    uint64_t bus_blit_sync_ops;
    /* Wave 11 / W11-NM2: transport source + transport submit failure telemetry. */
    int      transport_source;
    uint64_t submits_fail_transport;
} nvmtl_native_bus_objc_telemetry;

/* Device / queue-level opt-in bus lifecycle. device_init parses env once and
 * tracks live device references; device_dealloc tears down the bus and resets
 * state when the final device reference is released. */
void nvmtl_native_bus_objc_device_init(void);
void nvmtl_native_bus_objc_device_dealloc(void);

/* Configure the transport explicitly (raw bytes of nvmtl_native_transport_ops,
 * whose size is reported by nvmtl_native_bus_objc_transport_ops_size()).
 * Returns ERR_DISABLED when NVMTL_BACKEND is not opt-in, ERR_INVALID for a
 * NULL/size-mismatched/incomplete vtable. Never creates a live transport. */
size_t nvmtl_native_bus_objc_transport_ops_size(void);
nvmtl_native_bus_objc_status nvmtl_native_bus_objc_configure_transport_raw(
    const void *transport_ops, size_t transport_ops_size);

/* Read-only queries (lock-free fast path when disabled). */
int  nvmtl_native_bus_objc_is_enabled(void);
int  nvmtl_native_bus_objc_bus_is_active(void);
int  nvmtl_native_bus_objc_is_quarantined(void);
void nvmtl_native_bus_objc_get_diag(nvmtl_native_bus_objc_diag *out_diag);
void nvmtl_native_bus_objc_get_telemetry(nvmtl_native_bus_objc_telemetry *out_telemetry);

const char *nvmtl_native_bus_objc_entry_name(int entry);

/* Fail-closed routing gates. When disabled or unsupported (non-strict), these
 * return PASSTHROUGH without changing existing behavior. */
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_route(nvmtl_native_bus_objc_entry entry,
                                                        const char *operation,
                                                        int supported, int valid,
                                                        int reason_hint, int32_t detail,
                                                        nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_blit(int supported, int valid,
                                                           int reason_hint, int32_t detail,
                                                           nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_event(int supported, int valid,
                                                            int reason_hint, int32_t detail,
                                                            nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_fence(int supported, int valid,
                                                            int reason_hint, int32_t detail,
                                                            nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_heap(int supported, int valid,
                                                           int reason_hint, int32_t detail,
                                                           nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_present(int supported, int valid,
                                                              int reason_hint, int32_t detail,
                                                              nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_icb(int supported, int valid,
                                                          int reason_hint, int32_t detail,
                                                          nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_query(int supported, int valid,
                                                            int reason_hint, int32_t detail,
                                                            nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_argbuf(int supported, int valid,
                                                             int reason_hint, int32_t detail,
                                                             nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_funcconst(int supported, int valid,
                                                                int reason_hint, int32_t detail,
                                                                nvmtl_native_bus_objc_decision *out_decision);

/* ---- Production transport wiring (nvmtl_native_metal_bus_objc.c) ----------------------------------------------
 *
 * Wires a PhxBringup ('N48N') transport into the unified bus. Only does anything when NVMTL_BACKEND=native.
 * RADV_BORROWED borrows the connection RADV already adopted (nvmtl_ss_connection()) when non-zero; when RADV has
 * no adopted connection it opens a clean owned transport (contexts + connection closed on teardown) after the
 * explicit allow_system_iokit opt-in. EXPLICIT_BORROWED loans the caller's connection; OWNED_SYSTEM opens an owned
 * system transport. MOCK_IOKIT / OWNED_MOCK_IOKIT run the exact production lifecycle over an injected
 * nvmtl_phx_iokit_ops vtable (offline tests, zero IOKit). Genuine kernel/PxhBringup open or ABI failures fail
 * closed back to RADV with bus_created=0 and transport_failures incremented. Returns ERR_DISABLED when not opted
 * in, ERR_INVALID on bad arguments or transport failure, ERR_UNSUPPORTED when no permitted transport exists. */
nvmtl_native_bus_objc_status nvmtl_native_bus_objc_production_wire(
    nvmtl_native_bus_objc_transport_source source,
    uint64_t borrowed_conn,
    int allow_system_iokit,
    uint64_t va_low_base_override,
    const void *iokit_ops,
    size_t iokit_ops_size);

/* Device init + production wire in one call (NVMTLDevice init). Same gating as production_wire. */
nvmtl_native_bus_objc_status nvmtl_native_bus_objc_device_init_with_phx(
    nvmtl_native_bus_objc_transport_source source,
    uint64_t borrowed_conn,
    int allow_system_iokit,
    uint64_t va_low_base_override,
    const void *iokit_ops,
    size_t iokit_ops_size);

/* ---- Real ObjC-to-bus encode bridge (nvmtl_native_metal_bus.c) ------------------------------------------------
 *
 * Each call classifies the operation from the real Metal arguments and, when the opt-in bus is active and the
 * parameters are fully backed, records it into the per-command-buffer bus session keyed by `token` (the
 * NVMTLCommandBuffer / heap / event / fence object pointer). A session is opened lazily on the first recorded
 * operation and finished by nvmtl_native_bus_objc_session_finish().
 *
 * Verdicts:
 *   NATIVE_OK    recorded into the bus session (RADV stays authoritative unless takeover is enabled);
 *   PASSTHROUGH  not natively representable / unconfigured: the existing RADV path is untouched;
 *   REJECT       invalid or quarantined (or strict fail-closed): the caller fails closed.
 * All entry points return PASSTHROUGH without touching the bus when NVMTL_BACKEND is not opted in. */
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_copy(
    nvmtl_native_bus_objc_token token,
    uint64_t src_va, uint64_t src_size, uint64_t src_offset,
    uint64_t dst_va, uint64_t dst_size, uint64_t dst_offset,
    uint64_t size, nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_fill(
    nvmtl_native_bus_objc_token token,
    uint64_t dst_va, uint64_t dst_size, uint64_t offset, uint64_t length, uint8_t value,
    nvmtl_native_bus_objc_decision *out_decision);

/* ---- Wave 10 / W10-NM2: the remaining MTLBlitCommandEncoder bridge ops ----------------------------------------
 *
 * Plain-C mirrors of nvmtl_native_blit_texture / nvmtl_native_blit_format / nvmtl_native_blit_texture_type.
 * Objective-C never includes the bus subsystem headers (they collide with NVMTLObjects.h), so this struct is the
 * only description an ObjC encoder hands across. The .c validates every field and converts to the bus type. */
typedef enum {
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_INVALID = 0,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_R8_UNORM,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RG8_UNORM,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA8_UNORM,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA8_UNORM_SRGB,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BGRA8_UNORM,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BGRA8_UNORM_SRGB,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA16_FLOAT,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA32_FLOAT,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_R32_UINT,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_R32_FLOAT,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_D32_FLOAT,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BC1_RGBA_UNORM,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BC3_RGBA_UNORM,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_BC7_RGBA_UNORM,
    NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_COUNT
} nvmtl_native_bus_objc_blit_format;

typedef enum {
    NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_INVALID = 0,
    NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_2D = 1,
    NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_2D_ARRAY = 2,
    NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_CUBE = 3,
    NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_3D = 4,
    NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_2D_MS = 5
} nvmtl_native_bus_objc_blit_tex_type;

#define NVMTL_NATIVE_BUS_OBJC_BLIT_SW_MODE_LINEAR   0u
#define NVMTL_NATIVE_BUS_OBJC_BLIT_SW_MODE_64KB_Z_X 24u
#define NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_IOSURFACE    (1u << 0)

typedef struct {
    uint64_t gpu_va;          /* VMID-B native backing base VA (non-zero) */
    uint64_t size_bytes;      /* native backing bytes from gpu_va */
    uint32_t width;
    uint32_t height;
    uint32_t depth;           /* 1 for 2D / 2D_ARRAY */
    uint32_t array_length;
    uint32_t mip_levels;
    uint32_t sample_count;
    uint32_t sw_mode;         /* 0 linear / 24 64KiB Z-X tiled */
    uint32_t flags;           /* bit 0: IOSurface plane */
    uint32_t plane;           /* IOSurface plane index */
    uint32_t surface_id;      /* IOSurface identity (0 for non-IOSurface) */
    uint32_t bytes_per_row;
    uint32_t bytes_per_image;
    int      format;          /* nvmtl_native_bus_objc_blit_format */
    int      type;            /* nvmtl_native_bus_objc_blit_tex_type */
} nvmtl_native_bus_objc_blit_texture;

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_b2t(
    nvmtl_native_bus_objc_token token,
    uint64_t src_va, uint64_t src_size, uint64_t src_offset,
    uint64_t src_bytes_per_row, uint64_t src_bytes_per_image,
    const nvmtl_native_bus_objc_blit_texture *dst_tex,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth,
    nvmtl_native_bus_objc_decision *out_decision);

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_t2b(
    nvmtl_native_bus_objc_token token,
    const nvmtl_native_bus_objc_blit_texture *src_tex,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    uint32_t width, uint32_t height, uint32_t depth,
    uint64_t dst_va, uint64_t dst_size, uint64_t dst_offset,
    uint64_t dst_bytes_per_row, uint64_t dst_bytes_per_image,
    nvmtl_native_bus_objc_decision *out_decision);

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_t2t(
    nvmtl_native_bus_objc_token token,
    const nvmtl_native_bus_objc_blit_texture *src_tex,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    const nvmtl_native_bus_objc_blit_texture *dst_tex,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth,
    nvmtl_native_bus_objc_decision *out_decision);

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_gen_mipmaps(
    nvmtl_native_bus_objc_token token,
    const nvmtl_native_bus_objc_blit_texture *tex,
    uint32_t flags,
    nvmtl_native_bus_objc_decision *out_decision);

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_sync_resource(
    nvmtl_native_bus_objc_token token,
    uint64_t va, uint64_t size,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_heap_alloc(
    nvmtl_native_bus_objc_token heap_token, uint64_t heap_size, int heap_type, int queue_kind,
    uint64_t size, uint64_t align, nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_heap_free(
    nvmtl_native_bus_objc_token heap_token, uint64_t size,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_fence_update(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token fence_token, int queue_kind,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_fence_wait(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token fence_token, int queue_kind,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_event_signal(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token event_token, uint64_t value,
    int queue_kind, nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_event_wait(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token event_token, uint64_t value,
    int queue_kind, nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_event_host_signal(
    nvmtl_native_bus_objc_token event_token, uint64_t value,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_argbuf_set(
    nvmtl_native_bus_objc_token enc_token,
    uint64_t argbuf_va, uint64_t argbuf_size, uint64_t argbuf_offset, uint64_t encoded_length,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_argbuf_bind(
    nvmtl_native_bus_objc_token enc_token,
    uint64_t argbuf_va, uint64_t argbuf_size, uint64_t argbuf_offset,
    uint32_t arg_index, uint64_t buf_va, uint64_t buf_size, uint64_t buf_offset,
    uint32_t stride_bytes, nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_funcconst_specialize(
    const char *entry_name, uint32_t stage,
    const uint32_t *indices, const uint32_t *types, const uint32_t *sizes,
    const void *const *values, uint32_t count,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_present_record(
    nvmtl_native_bus_objc_token token,
    uint32_t surface_id, uint64_t gpu_va, uint64_t length,
    uint32_t width, uint32_t height, uint32_t bytes_per_row,
    int format, int tiling, uint64_t share_cookie, int depth_active,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_icb_range(
    nvmtl_native_bus_objc_token token, uint64_t total, uint64_t start, uint64_t count,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_query_sample(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token sample_token,
    uint64_t slot, uint64_t count, int queue_kind,
    nvmtl_native_bus_objc_decision *out_decision);
nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_query_resolve(
    nvmtl_native_bus_objc_token sample_token, uint64_t slot_count, uint64_t location, uint64_t length,
    nvmtl_native_bus_objc_decision *out_decision);

/* Finish (commit or discard) the bus session owned by `token`. Called from -[NVMTLCommandBuffer commit]/dealloc.
 * `submit` is honoured only when NVMTL_NATIVE_BUS_TAKEOVER=1 and the session is healthy; otherwise the session is
 * discarded so the RADV path stays authoritative and nothing is executed twice. Safe on unknown tokens. */
void nvmtl_native_bus_objc_session_finish(nvmtl_native_bus_objc_token token, int submit);

/* Completion callback fired exactly once, on the bus EOP-retirement thread (or with an error status at teardown
 * / timeout). `status` is a numeric nvmtl_native_bus_status (0 = OK). */
typedef void (*nvmtl_native_bus_objc_complete_fn)(void *user_ctx, int queue_kind,
                                                  uint64_t submit_seq, int status);

/* Wave 10 / W10-NM2: attempt a real bus TAKEOVER commit for `token`.
 * Returns:
 *    1  the single healthy bus session was ended and submitted to the transport; `complete` (when non-NULL)
 *       is invoked exactly once after EOP retirement (or with an error status on timeout/teardown).
 *    0  no takeover was taken (takeover disabled, no session, session contains an unsupported op, more than one
 *       queue session, capacity, transport/commit failure). The caller must run its untouched RADV path.
 *   -1  strict fail-closed refusal (NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED=1): the caller must fail the command
 *       buffer closed instead of silently falling back. */
int  nvmtl_native_bus_objc_session_takeover(nvmtl_native_bus_objc_token token,
                                            nvmtl_native_bus_objc_complete_fn complete,
                                            void *user_ctx);
/* Alias used by the NVMTLCommandBuffer commit path; identical contract to session_takeover. */
int  nvmtl_native_bus_objc_commit(nvmtl_native_bus_objc_token token,
                                  nvmtl_native_bus_objc_complete_fn complete,
                                  void *user_ctx);

/* Mark `token`'s bus session(s) incomplete because an unsupported/RADV-only operation was recorded on the same
 * command buffer (render/compute encoder, non-native resource, present fallback, ...). A later TAKEOVER commit
 * then falls back to the untouched RADV recording instead of dropping that operation. Safe on unknown tokens. */
void nvmtl_native_bus_objc_mark_unsupported(nvmtl_native_bus_objc_token token, const char *operation);

/* Format the Wave 10/11 takeover/blit/transport telemetry counters into one NUL-terminated stats line. Returns
 * the number of bytes written excluding the NUL, or 0 on bad arguments. Always NUL-terminates when cap > 0. */
size_t nvmtl_native_bus_objc_format_stats(const nvmtl_native_bus_objc_telemetry *tel,
                                          char *buf, size_t cap);
/* Wave 11 / W11-NM2: opt-in telemetry summary logging. Active when NVMTL_BACKEND=native and either
 * NVMTL_NATIVE_BUS_LOG=1 or NVMTL_NATIVE_BUS_TAKEOVER=1 (unless NVMTL_NATIVE_BUS_LOG=0). Strictly 0 when
 * default-OFF. nvmtl_native_bus_objc_log_summary() prints a single NVMTL_NATIVE_BUS_SUMMARY line to stderr
 * when enabled and returns 1 if a line was written, 0 otherwise. */
int  nvmtl_native_bus_objc_log_enabled(void);
int  nvmtl_native_bus_objc_log_summary(const char *tag);
/* Drop every session (device teardown). Safe while disabled. */
void nvmtl_native_bus_objc_sessions_reset(void);
/* 1 when NVMTL_NATIVE_BUS_TAKEOVER=1: the caller may skip its RADV path for NATIVE_OK operations. */
int  nvmtl_native_bus_objc_takeover_enabled(void);
/* Latch fail-closed quarantine on the configured bus (diagnostics / offline tests). Returns 0 on success. */
int  nvmtl_native_bus_objc_quarantine(int queue_kind, uint32_t reason_code);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_METAL_BUS_OBJC_H */
