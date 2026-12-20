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
    uint64_t routing_calls;
    uint64_t routing_native_ok;
    uint64_t routing_fallbacks;
    uint64_t routing_rejects;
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

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_METAL_BUS_OBJC_H */
