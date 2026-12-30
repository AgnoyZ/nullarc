/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_phx_transport.h - Direct PhxBringup ('N48N') kernel transport
 * adapter for the standalone native Metal device/scheduler layer
 * (Item 194 / P9-4).
 *
 * Pure C11, zero RADV, zero Vulkan, zero Mesa runtime. This module binds the
 * `nvmtl_native_transport_ops` vtable (nvmtl_native_device.h) directly onto the
 * PhxBringup IOKit user-client ABI (src/phxbringup/PhxNativeABI.h, ABI v1.12,
 * kext build 36):
 *
 *   bo_alloc             -> BOCREATE (3) + GEMVA MAP (5) [+ map_memory]
 *   bo_free              -> unmap + GEMVA UNMAP (5) + BOFREE (4), or
 *                           SURF_SHARE RELEASE (23) for imported shared BOs
 *   bo_import_iosurface  -> SURF_SHARE IMPORT (23) + GEMVA MAP (5, R|W only)
 *   submit_ib            -> SUBMIT (7) on the GFX or COMPUTE queue context
 *   query_fence          -> atomic acquire load of the mapped 64-bit EOP slot,
 *                           or WAITSEQ (8) ticket fallback
 *   wait_fence           -> bounded polling + WAITSEQ (8) progress check
 *   query_device_caps    -> QUERYINFO (1) snapshot translated via
 *                           nvmtl_phxbringup_desc_to_caps()
 *   reset_or_quarantine  -> latches a local fail-closed quarantine; no further
 *                           IOKit method calls are issued afterwards
 *
 * All IOKit entry points go through the injectable `nvmtl_phx_iokit_ops`
 * vtable. The macOS system implementation
 * (`nvmtl_phx_iokit_ops_system()`) is compiled only under `#ifdef __APPLE__`
 * and is gated behind an explicit opt-in flag AND an explicit
 * `allow_system_iokit` config bit, so unit tests never touch the real
 * PhxBringup service or the live GPU. Tests inject a stateful offline kernel
 * ABI simulator instead.
 *
 * The exact PhxNativeABI.h wire structs and selector constants are included
 * directly and locked with compile-time `_Static_assert` / `static_assert`
 * checks on sizeof() and offsetof() against the mirrored nvmtl_phxn_* types in
 * nvmtl_native_device.h.
 */
#ifndef NVMTL_NATIVE_PHX_TRANSPORT_H
#define NVMTL_NATIVE_PHX_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_device.h"

/* The PhxNativeABI.h header uses C++ `static_assert`; map it for C11. */
#if !defined(__cplusplus)
#ifndef static_assert
#define static_assert _Static_assert
#endif
#endif
#include "../phxbringup/PhxNativeABI.h"

typedef struct nvmtl_strict_bootstrap_diag_t {
    int32_t status; int32_t kern_return; uint32_t stage; uint32_t open_path;
    uint32_t observed_abi_version; uint32_t observed_abi_minor;
    uint32_t observed_kext_build; uint32_t observed_max_ibs; uint32_t observed_vmid;
    uint32_t observed_flags; uint32_t observed_wave32; uint32_t wave32_interlock;
    uint32_t mismatch_mask;
} nvmtl_strict_bootstrap_diag_t;

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Wire constants / golden ABI lock -------------------------------------------------------------------------- */

#define NVMTL_PHX_ABI_VERSION            PHXN_ABI_VERSION          /* 1 */
#define NVMTL_PHX_ABI_MINOR              PHXN_ABI_MINOR            /* 12 */
#define NVMTL_PHX_KEXT_BUILD             NVMTL_PHXN_KEXT_BUILD     /* 36 */
#define NVMTL_PHX_UC_TYPE                PHXN_UC_TYPE              /* 'N48N' */
#define NVMTL_PHX_MAX_IBS                PHXN_MAX_IBS              /* 64 */
#define NVMTL_PHX_MAX_BOS                PHXN_MAX_BOS              /* 4096 */
#define NVMTL_PHX_MAX_CTX                PHXN_MAX_CTX              /* 64 */
#define NVMTL_PHX_MAX_FENCE_SLOTS        PHXN_FENCE_SLOTS          /* 16 */
#define NVMTL_PHX_VMID                   PHXN_VMID                 /* 8 */
#define NVMTL_PHX_WAIT_CAP_NS            PHXN_WAIT_CAP_NS          /* 2 s */
#define NVMTL_PHX_SEQ_LAST               PHXN_SEQ_LAST

#define NVMTL_PHX_HELLO_KNOWN_CAPS       (PHXN_HELLO_F_SURFSHARE | PHXN_HELLO_F_LIVEDIAG | \
                                          PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB)
#define NVMTL_PHX_INFO_KNOWN_FLAGS       (PHXN_INFO_HUNG | PHXN_INFO_S1B_POSITIVE | PHXN_INFO_NATIVE_BOOT | \
                                          PHXN_INFO_SURFSHARE | PHXN_INFO_VCN | PHXN_INFO_VCN_GPUVMB)

/* Compile-time golden ABI lock: selector numbers and wire-struct parity with src/phxbringup/PhxNativeABI.h and
 * the mirrored nvmtl_phxn_* definitions in nvmtl_native_device.h (the RADV winsys consumes the same header). */
NVMTL_NATIVE_ABI_ASSERT(PHXN_UC_TYPE == NVMTL_PHXN_UC_TYPE, "N48N user-client type drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_ABI_VERSION == NVMTL_PHXN_ABI_VERSION, "N48N ABI version drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_ABI_MINOR == NVMTL_PHXN_ABI_MINOR, "N48N ABI minor drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_MAX_IBS == NVMTL_PHXN_MAX_IBS, "N48N max IB drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_MAX_BOS == NVMTL_PHXN_MAX_BOS, "N48N max BO drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_FENCE_SLOTS == NVMTL_PHXN_FENCE_SLOTS, "N48N fence slot drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_VMID == NVMTL_PHXN_VMID, "N48N VMID drift");
NVMTL_NATIVE_ABI_ASSERT(NVMTL_PHXN_KEXT_BUILD == 36u, "kKextBuild must remain 36");

NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_HELLO == NVMTL_PHXN_SEL_HELLO, "selector HELLO drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_QUERYINFO == NVMTL_PHXN_SEL_QUERYINFO, "selector QUERYINFO drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_BOCREATE == NVMTL_PHXN_SEL_BOCREATE, "selector BOCREATE drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_BOFREE == NVMTL_PHXN_SEL_BOFREE, "selector BOFREE drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_GEMVA == NVMTL_PHXN_SEL_GEMVA, "selector GEMVA drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_CTX == NVMTL_PHXN_SEL_CTX, "selector CTX drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_SUBMIT == NVMTL_PHXN_SEL_SUBMIT, "selector SUBMIT drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_WAITSEQ == NVMTL_PHXN_SEL_WAITSEQ, "selector WAITSEQ drift");
NVMTL_NATIVE_ABI_ASSERT(PHXN_SEL_SURF_SHARE == NVMTL_PHXN_SEL_SURF_SHARE, "selector SURF_SHARE drift");

/* Exact wire struct sizes and critical field offsets (ABI v1.12, build 36). */
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_gem_create_in) == 32u, "phxn_gem_create_in must be 32 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_gem_va) == 64u, "phxn_gem_va must be 64 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_ctx) == 16u, "phxn_ctx must be 16 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_cs_ib) == 32u, "phxn_cs_ib must be 32 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_cs_in) == 32u, "phxn_cs_in must be 32 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_info) == 192u, "phxn_info must be 192 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_surf_share) == 96u, "phxn_surf_share must be 96 B");

NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_gem_create_in) == sizeof(nvmtl_phxn_gem_create_in), "gem_create mirror");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_gem_va) == sizeof(nvmtl_phxn_gem_va), "gem_va mirror");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_ctx) == sizeof(nvmtl_phxn_ctx), "ctx mirror");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_cs_ib) == sizeof(nvmtl_phxn_cs_ib), "cs_ib mirror");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_cs_in) == sizeof(nvmtl_phxn_cs_in), "cs_in mirror");
NVMTL_NATIVE_ABI_ASSERT(sizeof(struct phxn_info) == sizeof(nvmtl_phxn_info), "info mirror");

NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, abi_version) == offsetof(nvmtl_phxn_info, abi_version), "info.abi");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, kext_build) == offsetof(nvmtl_phxn_info, kext_build), "info.build");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, flags) == offsetof(nvmtl_phxn_info, flags), "info.flags");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, vmid) == offsetof(nvmtl_phxn_info, vmid), "info.vmid");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, ring_size_dw) == offsetof(nvmtl_phxn_info, ring_size_dw), "info.ring");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, max_ibs) == offsetof(nvmtl_phxn_info, max_ibs), "info.max_ibs");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, vram_vis_total) == offsetof(nvmtl_phxn_info, vram_vis_total), "info.vram");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, gtt_cap) == offsetof(nvmtl_phxn_info, gtt_cap), "info.gtt");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, va_low_first) == offsetof(nvmtl_phxn_info, va_low_first), "info.va_low");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, va_high_first) == offsetof(nvmtl_phxn_info, va_high_first), "info.va_high");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, max_bos) == offsetof(nvmtl_phxn_info, max_bos), "info.max_bos");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, fence_slots) == offsetof(nvmtl_phxn_info, fence_slots), "info.fence_slots");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_info, reserved) == offsetof(nvmtl_phxn_info, reserved), "info.reserved");

NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_gem_va, handle) == 0u, "gem_va.handle offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_gem_va, operation) == 8u, "gem_va.operation offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_gem_va, flags) == 12u, "gem_va.flags offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_gem_va, va_address) == 16u, "gem_va.va_address offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_gem_va, map_size) == 32u, "gem_va.map_size offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_in, ctx_id) == 4u, "cs_in.ctx_id offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_in, num_ibs) == 8u, "cs_in.num_ibs offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_in, flags) == 12u, "cs_in.flags offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_in, fence_handle) == 16u, "cs_in.fence_handle offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_in, fence_offset) == 20u, "cs_in.fence_offset offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_in, reserved) == 24u, "cs_in.reserved offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_ib, va_start) == 8u, "cs_ib.va_start offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_ib, ib_bytes) == 16u, "cs_ib.ib_bytes offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_ib, ip_type) == 20u, "cs_ib.ip_type offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_ib, ip_instance) == 24u, "cs_ib.ip_instance offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_cs_ib, ring) == 28u, "cs_ib.ring offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, version) == 0u, "surf_share.version offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, op) == 4u, "surf_share.op offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, surfaceID) == 8u, "surf_share.surfaceID offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, plane) == 12u, "surf_share.plane offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, length) == 40u, "surf_share.length offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, cookie) == 48u, "surf_share.cookie offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, seq) == 56u, "surf_share.seq offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, bo_handle) == 64u, "surf_share.bo_handle offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, status) == 68u, "surf_share.status offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, state) == 72u, "surf_share.state offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, flags) == 76u, "surf_share.flags offset");
NVMTL_NATIVE_ABI_ASSERT(offsetof(struct phxn_surf_share, reserved) == 80u, "surf_share.reserved offset");

/* ---- IOReturn / kern_return_t wire codes (spelled without IOKit headers so pure-C callers can classify) -------- */

#define NVMTL_PHX_IO_SUCCESS            (0)
#define NVMTL_PHX_IO_ERROR              ((int)(int32_t)0xE00002BCu)
#define NVMTL_PHX_IO_NO_MEMORY          ((int)(int32_t)0xE00002BDu)
#define NVMTL_PHX_IO_NO_RESOURCES       ((int)(int32_t)0xE00002BEu)
#define NVMTL_PHX_IO_NO_DEVICE          ((int)(int32_t)0xE00002C0u)
#define NVMTL_PHX_IO_NOT_PRIVILEGED     ((int)(int32_t)0xE00002C1u)
#define NVMTL_PHX_IO_BAD_ARGUMENT       ((int)(int32_t)0xE00002C2u)
#define NVMTL_PHX_IO_UNSUPPORTED        ((int)(int32_t)0xE00002C7u)
#define NVMTL_PHX_IO_NOT_OPEN           ((int)(int32_t)0xE00002CDu)
#define NVMTL_PHX_IO_BUSY               ((int)(int32_t)0xE00002D5u)
#define NVMTL_PHX_IO_TIMEOUT            ((int)(int32_t)0xE00002D6u)
#define NVMTL_PHX_IO_NOT_READY          ((int)(int32_t)0xE00002D8u)
#define NVMTL_PHX_IO_ABORTED            ((int)(int32_t)0xE00002EBu)
#define NVMTL_PHX_IO_NOT_FOUND          ((int)(int32_t)0xE00002F0u)

#define NVMTL_PHX_KR_INVALID_ARGUMENT   (4)
#define NVMTL_PHX_KR_RESOURCE_SHORTAGE  (6)
#define NVMTL_PHX_KR_ABORTED            (14)
#define NVMTL_PHX_KR_NOT_SUPPORTED      (46)

/* phx::Status wire values carried in struct phxn_surf_share.status (src/phxbringup/core/phx_err.h). */
#define NVMTL_PHX_STATUS_OK             (0u)
#define NVMTL_PHX_STATUS_NO_MEMORY      (1u)
#define NVMTL_PHX_STATUS_NO_RESOURCES   (2u)
#define NVMTL_PHX_STATUS_BAD_ARGUMENT   (3u)
#define NVMTL_PHX_STATUS_NOT_FOUND      (4u)
#define NVMTL_PHX_STATUS_STALE_HANDLE   (5u)
#define NVMTL_PHX_STATUS_BUSY           (6u)
#define NVMTL_PHX_STATUS_UNSUPPORTED    (7u)
#define NVMTL_PHX_STATUS_FAULTED        (8u)
#define NVMTL_PHX_STATUS_NOT_READY      (9u)
#define NVMTL_PHX_STATUS_TIMEOUT        (10u)

/* ---- Injectable low-level IOKit ops ---------------------------------------------------------------------------- */

/* Mirrors IOConnectCallMethod's scalar + struct in/out arguments. `scalar_out_capacity` /
 * `struct_out_capacity` are supplied by the caller; the implementation writes the actual returned counts/sizes
 * through `scalar_out_count` / `struct_out_size`. Returns 0 (KERN_SUCCESS / kIOReturnSuccess) or an IOKit/kern
 * error code (negative for kIOReturn*, positive for KERN_*). */
typedef struct nvmtl_phx_call {
    const uint64_t *scalar_in;
    uint32_t        scalar_in_count;
    const void     *struct_in;
    size_t          struct_in_size;
    uint64_t       *scalar_out;
    uint32_t        scalar_out_capacity;
    uint32_t       *scalar_out_count; /* out: actual count */
    void           *struct_out;
    size_t          struct_out_capacity;
    size_t         *struct_out_size;  /* out: actual size */
} nvmtl_phx_call;

typedef struct nvmtl_phx_iokit_ops {
    /* Optional: open the user client on an existing accelerator service port. */
    int      (*open_service_port)(void *ctx, uint64_t service_port, uint32_t uc_type,
                                  uint64_t *out_conn);
    /* Open a connection to the PhxBringup ('N48N') user client. Returns 0 on success and writes a nonzero
     * opaque connection token to *out_conn. */
    int      (*open_service)(void *ctx, uint32_t uc_type, uint64_t *out_conn);
    void     (*close_service)(void *ctx, uint64_t conn);
    /* Execute one IOConnectCallMethod-equivalent selector call. */
    int      (*call_method)(void *ctx, uint64_t conn, uint32_t selector, nvmtl_phx_call *call);
    /* Map BO `memory_type` into the caller's address space (IOConnectMapMemory64). */
    int      (*map_memory)(void *ctx, uint64_t conn, uint32_t memory_type, void **out_ptr, uint64_t *out_size);
    void     (*unmap_memory)(void *ctx, uint64_t conn, uint32_t memory_type, void *ptr);
    /* Monotonic nanosecond clock used to bound fence waits. */
    uint64_t (*monotonic_time_ns)(void *ctx);
    /* Optional pacing hook between fence polls; NULL uses a short nanosleep on Apple platforms. */
    void     (*sleep_ns)(void *ctx, uint64_t ns);
    void     *ctx;
} nvmtl_phx_iokit_ops;

/* macOS system IOKit implementation. Compiled under #ifdef __APPLE__; on other platforms it is a fail-closed
 * stub. It performs zero IOKit calls unless BOTH `nvmtl_phx_iokit_system_set_enabled(1)` has been called AND
 * the transport config explicitly sets `allow_system_iokit = 1`. Unit tests never enable or call it. */
const nvmtl_phx_iokit_ops *nvmtl_phx_iokit_ops_system(void);
/* 1 when `ops` is the system IOKit table (matched by entry-point identity). */
int  nvmtl_phx_iokit_ops_is_system(const nvmtl_phx_iokit_ops *ops);
void nvmtl_phx_iokit_system_set_enabled(int enabled);
int  nvmtl_phx_iokit_system_is_enabled(void);

/* ---- Golden selector table & runtime ABI validator ------------------------------------------------------------- */

/* Per-selector shape contract mirrored from IOAccelPhxNativeClient::externalMethod()/do*() (build 36). */
typedef struct nvmtl_phx_selector_spec {
    uint32_t    selector;
    const char *name;
    uint32_t    scalar_in;
    uint32_t    scalar_out;
    uint32_t    struct_in_min; /* exact for fixed structs; minimum for variable-length SUBMIT */
    uint32_t    struct_in_max; /* == struct_in_min except SUBMIT (32 + 64*32 = 2080) */
    uint32_t    struct_out;    /* exact; 0 = none */
} nvmtl_phx_selector_spec;

/* Returns the fixed table of selectors used by this adapter (9 entries). */
const nvmtl_phx_selector_spec *nvmtl_phx_selector_table(size_t *out_count);

/* Decoded HELLO reply. */
typedef struct nvmtl_phx_handshake {
    uint32_t abi_version;
    uint32_t abi_minor;
    uint32_t kext_build;
    uint32_t max_ibs;
    uint32_t vmid;
    uint32_t hello_flags; /* granted capability bits (PHXN_HELLO_F_*) */
} nvmtl_phx_handshake;

/* Decode the 4 scalar outputs of PHXN_SEL_HELLO and validate the golden identity (ABI 1.12, build 36,
 * max_ibs 64, vmid 8). Fail-closed on any drift. */
nvmtl_native_status nvmtl_phx_parse_hello(const uint64_t hello_out[4], nvmtl_phx_handshake *out_hs);
nvmtl_native_status nvmtl_phx_verify_handshake(const nvmtl_phx_handshake *hs);

/* Validate a GPUVM VA placement: canonical 48-bit, nonzero, aligned to `align` (>= 4 KiB power of two),
 * within [window_first, window_last] inclusive with no overflow. */
nvmtl_native_status nvmtl_phx_validate_gpu_va(uint64_t va, uint64_t size, uint64_t align,
                                              uint64_t window_first, uint64_t window_last);

/* Runtime ABI validation report. */
typedef struct nvmtl_phx_abi_report {
    uint32_t expected_abi_version;
    uint32_t expected_abi_minor;
    uint32_t expected_kext_build;
    uint32_t expected_max_ibs;
    uint32_t expected_vmid;
    uint32_t observed_abi_version;
    uint32_t observed_abi_minor;
    uint32_t observed_kext_build;
    uint32_t observed_max_ibs;
    uint32_t observed_vmid;
    uint32_t surfshare_granted;
    uint32_t selector_table_ok;  /* 1 = all 9 selector shapes match the golden table */
    uint32_t struct_layouts_ok;  /* 1 = sizeof/offsetof checks pass at runtime */
    uint32_t handshake_ok;       /* 1 = live handshake matches ABI 1.12 / build 36 */
    uint64_t abi_fingerprint;    /* deterministic FNV-1a fold of selector table + struct sizes */
} nvmtl_phx_abi_report;

/* ---- Transport lifecycle --------------------------------------------------------------------------------------- */

typedef struct {
    nvmtl_phx_iokit_ops iokit;               /* required: injectable low-level ops */
    int      allow_system_iokit;             /* must be 1 to accept nvmtl_phx_iokit_ops_system() */
    uint64_t preferred_service_port;         /* optional NMXAccel port for sandbox-safe N48N proxy open */
    nvmtl_strict_bootstrap_diag_t *bootstrap_diag; /* optional failure details, caller-owned */
    uint32_t cu_count;                       /* 0 -> 12 (GFX1103 / Phoenix 780M) */
    uint32_t supports_wave64;                /* 0 -> 1 */
} nvmtl_phx_transport_config;

typedef struct nvmtl_phx_transport nvmtl_phx_transport;

typedef struct {
    uint64_t iokit_calls_ok;
    uint64_t iokit_calls_err;
    uint64_t bo_alloc_calls;
    uint64_t bo_free_calls;
    uint64_t iosurface_import_calls;
    uint64_t gfx_submits;
    uint64_t compute_submits;
    uint64_t fence_waits;
    uint64_t fence_timeouts;
    uint64_t quarantine_trips;
    uint64_t abi_mismatch_rejects;
    uint64_t bo_shared_releases;
    uint64_t post_quarantine_rejects;
} nvmtl_phx_transport_stats;

/* Zeroes cfg and installs `iokit` (system opt-in remains 0). */
void nvmtl_phx_transport_config_init(nvmtl_phx_transport_config *cfg, nvmtl_phx_iokit_ops iokit);

/* Opens the connection, performs HELLO + QUERYINFO + two CTX allocations, and validates the ABI identity.
 * Fail-closed: any drift (build != 36, minor != 12, truncated QUERYINFO, bad VA window) leaves nothing open
 * and returns a negative status. */
nvmtl_native_status nvmtl_phx_transport_create(const nvmtl_phx_transport_config *cfg,
                                               nvmtl_phx_transport **out_tr);

/* Creates a borrowed-connection transport over an injectable iokit vtable whose open_service returns an
 * already-open PhxBringup ('N48N') io_connect_t. Performs HELLO (with SURFSHARE) + QUERYINFO ABI 1.12 /
 * build 36 validation, skips CTX allocation, and never closes the borrowed connection on destroy (only
 * releases BOs imported/allocated through this transport). If va_low_base_override == 0, places BOs in
 * the upper half of [va_low_first, va_low_last] to stay disjoint from the owner's low-window allocator. */
nvmtl_native_status nvmtl_phx_transport_create_borrowed_with_ops(const nvmtl_phx_transport_config *cfg,
                                                                 uint64_t va_low_base_override,
                                                                 nvmtl_phx_transport **out_tr);

/* System-IOKit convenience wrapper for borrowing an already-open PhxBringup ('N48N') connection owned by
 * the native driver. Gated behind BOTH allow_system_iokit == 1 AND nvmtl_phx_iokit_system_is_enabled(). */
nvmtl_native_status nvmtl_phx_transport_create_borrowed(uint64_t borrowed_conn,
                                                        uint64_t va_low_base_override,
                                                        int allow_system_iokit,
                                                        nvmtl_phx_transport **out_tr);

/* Creates a submit-capable shared-connection transport (Wave 11 / W11-NM2) over an injectable iokit vtable
 * whose open_service returns an already-open PhxBringup ('N48N') VMID-B connection (e.g. g_native_phxn).
 * Performs HELLO (with SURFSHARE) + QUERYINFO ABI 1.12 / build 36 validation, allocates two dedicated
 * hardware contexts (GFX + COMPUTE) on that shared connection, enables submit_ib onto the same GPUVM page
 * table as _nativeBuf BOs, and frees only its own BOs and two contexts on destroy without closing the
 * shared connection. When va_low_base_override == 0, places BOs in the upper quarter of
 * [va_low_first, va_low_last] (3/4 span) so they stay disjoint from both the owner's low allocator
 * (va_low_first) and borrowed IOSurface mappings (1/2 span). */
nvmtl_native_status nvmtl_phx_transport_create_shared_submit_with_ops(const nvmtl_phx_transport_config *cfg,
                                                                      uint64_t va_low_base_override,
                                                                      nvmtl_phx_transport **out_tr);

/* System-IOKit convenience wrapper for attaching a submit-capable unified-bus transport to the process's
 * already-open PhxBringup ('N48N') VMID-B connection (g_native_phxn). Gated behind BOTH
 * allow_system_iokit == 1 AND nvmtl_phx_iokit_system_is_enabled(). */
nvmtl_native_status nvmtl_phx_transport_create_shared_submit(uint64_t shared_conn,
                                                             uint64_t va_low_base_override,
                                                             int allow_system_iokit,
                                                             nvmtl_phx_transport **out_tr);

/* Releases all still-live BOs (when not quarantined), frees any contexts owned by this transport, closes
 * the connection only when owned, and frees the transport. Safe on NULL. */
void nvmtl_phx_transport_destroy(nvmtl_phx_transport *tr);

/* Returns the 8-callback nvmtl_native_transport_ops bound to `tr`. */
nvmtl_native_transport_ops nvmtl_phx_transport_ops(nvmtl_phx_transport *tr);

/* Copies the validated PhxBringup descriptor (ops zeroed; caller binds nvmtl_phx_transport_ops()). */
nvmtl_native_status nvmtl_phx_transport_desc(const nvmtl_phx_transport *tr,
                                             nvmtl_phxbringup_transport_desc *out_desc);

/* Re-issues PHXN_SEL_QUERYINFO on the live connection and validates the 192-byte snapshot. */
nvmtl_native_status nvmtl_phx_transport_query_info(nvmtl_phx_transport *tr, nvmtl_phxn_info *out_info);

/* Runs the runtime ABI validator: selector table integrity, struct sizes/offsets, alignment, and (when `tr` is
 * non-NULL) the live kKextBuild=36 handshake. With tr == NULL only the static golden checks are evaluated
 * (handshake_ok = 0). */
nvmtl_native_status nvmtl_phx_transport_verify_abi(nvmtl_phx_transport *tr,
                                                   nvmtl_phx_abi_report *out_report);

/* Registers the out-of-band selector-23 share cookie for (surface_id, plane=0) so bo_import_iosurface() can
 * import it. The cookie is opaque and validated by the kernel; a missing registration fails closed. */
nvmtl_native_status nvmtl_phx_transport_register_surface_cookie(nvmtl_phx_transport *tr,
                                                                uint32_t surface_id, uint32_t plane,
                                                                uint64_t cookie);

/* Removes a previously registered selector-23 share cookie for (surface_id, plane). Safe if absent. */
nvmtl_native_status nvmtl_phx_transport_unregister_surface_cookie(nvmtl_phx_transport *tr,
                                                                  uint32_t surface_id, uint32_t plane);

void nvmtl_phx_transport_get_stats(const nvmtl_phx_transport *tr, nvmtl_phx_transport_stats *out_stats);
int  nvmtl_phx_transport_is_quarantined(const nvmtl_phx_transport *tr);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_PHX_TRANSPORT_H */
