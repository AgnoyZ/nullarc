/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_ctx_resilience.h — Pure C11 per-process resilience & compositor recovery policy (Phase 2).
 *
 * Solves the audited binary `g_state = -1` permanent lockout in NVMTLDriver:
 *   - Classifies the host process via phx_ctx_recovery_classify_proc(proc_name) (WindowServer ->
 *     PHX_CTX_ROLE_COMPOSITOR, system daemons -> SYSTEM, ML/WebGPU/media -> COMPUTE_MEDIA, else APP).
 *   - When WindowServer (or an innocent compositor process) encounters a transient kernel soft reset
 *     or VK_ERROR_DEVICE_LOST / fence timeout, allows bounded in-place recovery (keeping the backend
 *     alive up to a sliding-window burst budget, and falling back to synthetic error-returning
 *     command buffers rather than returning nil to CoreDisplay).
 *   - When a non-compositor app hits a device loss / kernel context ban, latches the backend down
 *     cleanly so future command buffers surface MTLCommandBufferStatusError + DeviceRemoved without
 *     crashing the host app or starving WindowServer.
 *   - Tracks opt-in native compute/blit transport failures and trips automatic fallback to RADV when
 *     >= 2 transport failures occur in 30 s (or if kernel fail-closed is observed).
 *
 * Pure C11, zero Vulkan/Metal/IOKit dependencies so offline ASan/UBSan tests exercise the exact code.
 */
#ifndef NVMTL_CTX_RESILIENCE_H
#define NVMTL_CTX_RESILIENCE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../common/phx_ctx_recovery.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_RESILIENCE_COMP_RECOVERY_WINDOW_NS  (30ull * PHX_CTX_NS_PER_SEC)
#define NVMTL_RESILIENCE_COMP_MAX_RECOVERIES      6u
#define NVMTL_RESILIENCE_NATIVE_FAIL_WINDOW_NS    (30ull * PHX_CTX_NS_PER_SEC)
#define NVMTL_RESILIENCE_NATIVE_FAIL_THRESHOLD    2u

typedef enum nvmtl_loss_action {
    NVMTL_LOSS_DISABLE_BACKEND = 0,   /* Latch g_state = -1 (guilty/banned app or exhausted budget) */
    NVMTL_LOSS_COMPOSITOR_RECOVER = 1 /* Keep g_state = 1 for WindowServer innocent reset recovery */
} nvmtl_loss_action_t;

typedef struct nvmtl_ctx_resilience {
    phx_ctx_role_t role;
    bool           initialized;
    bool           backend_latched_down;
    bool           native_fallback_forced;

    uint32_t       compositor_recoveries;
    uint32_t       compositor_synth_cbs;
    uint32_t       backend_disables;
    uint32_t       native_transport_fails;

    uint64_t       comp_fail_ts[NVMTL_RESILIENCE_COMP_MAX_RECOVERIES];
    uint32_t       comp_fail_head;
    uint32_t       comp_fail_count;

    uint64_t       native_fail_ts[8];
    uint32_t       native_fail_head;
    uint32_t       native_fail_count;
} nvmtl_ctx_resilience_t;

static inline void nvmtl_ctx_resilience_init(nvmtl_ctx_resilience_t *r, const char *proc_name)
{
    if (!r) return;
    memset(r, 0, sizeof *r);
    r->role = phx_ctx_recovery_classify_proc(proc_name);
    r->initialized = true;
}

static inline uint32_t nvmtl_resil_count_window(const uint64_t *ring, uint32_t cap,
                                                uint32_t head, uint32_t count,
                                                uint64_t now_ns, uint64_t window_ns)
{
    uint32_t n = 0u;
    if (count > cap) count = cap;
    for (uint32_t i = 0u; i < count; i++) {
        const uint32_t idx = (head + cap - 1u - i) % cap;
        const uint64_t ts = ring[idx];
        if (window_ns == 0u || ts > now_ns || (now_ns - ts) <= window_ns) n++;
    }
    return n;
}

static inline void nvmtl_resil_push_ts(uint64_t *ring, uint32_t cap,
                                       uint32_t *head, uint32_t *count, uint64_t now_ns)
{
    ring[*head] = now_ns;
    *head = (*head + 1u) % cap;
    if (*count < cap) (*count)++;
}

/* Decide whether a submit/wait failure should permanently latch `g_state = -1` or allow bounded
 * compositor recovery. `kernel_ctx_banned` should be true only if the kernel explicitly reported
 * this context banned (never true for WindowServer under phx_ctx_recovery). `is_transient_reset`
 * is true for VK_ERROR_DEVICE_LOST / fence timeout / witness reset events where an innocent peer
 * was swept by another client's soft reset. */
static inline nvmtl_loss_action_t nvmtl_ctx_resilience_on_vk_failure(
    nvmtl_ctx_resilience_t *r, uint64_t now_ns, bool is_transient_reset, bool kernel_ctx_banned)
{
    if (!r) return NVMTL_LOSS_DISABLE_BACKEND;
    if (r->role == PHX_CTX_ROLE_COMPOSITOR && is_transient_reset && !kernel_ctx_banned) {
        const uint32_t recent = nvmtl_resil_count_window(
            r->comp_fail_ts, NVMTL_RESILIENCE_COMP_MAX_RECOVERIES,
            r->comp_fail_head, r->comp_fail_count,
            now_ns, NVMTL_RESILIENCE_COMP_RECOVERY_WINDOW_NS);
        if (recent < NVMTL_RESILIENCE_COMP_MAX_RECOVERIES) {
            nvmtl_resil_push_ts(r->comp_fail_ts, NVMTL_RESILIENCE_COMP_MAX_RECOVERIES,
                                &r->comp_fail_head, &r->comp_fail_count, now_ns);
            r->compositor_recoveries++;
            return NVMTL_LOSS_COMPOSITOR_RECOVER;
        }
    }
    r->backend_latched_down = true;
    r->backend_disables++;
    return NVMTL_LOSS_DISABLE_BACKEND;
}

/* On a healthy submit/wait completion, clear compositor recovery burst state. */
static inline void nvmtl_ctx_resilience_on_vk_success(nvmtl_ctx_resilience_t *r)
{
    if (!r) return;
    r->comp_fail_head = 0u;
    r->comp_fail_count = 0u;
}

/* True when WindowServer must receive a synthetic error-returning command buffer instead of nil
 * if nvmtl_vk_cmd_begin() fails (prevents CoreDisplay from aborting the desktop session). */
static inline bool nvmtl_ctx_resilience_use_synthetic_error_cb(nvmtl_ctx_resilience_t *r)
{
    if (!r || r->role != PHX_CTX_ROLE_COMPOSITOR) return false;
    r->compositor_synth_cbs++;
    return true;
}

/* Record an opt-in native compute/blit transport failure. Returns true if the process should now
 * fail closed from native opt-in back to RADV (>= 2 transport failures in 30 s, or kernel
 * fail-closed active). */
static inline bool nvmtl_ctx_resilience_note_native_failure(
    nvmtl_ctx_resilience_t *r, uint64_t now_ns, bool kernel_fail_closed)
{
    if (!r) return true;
    r->native_transport_fails++;
    nvmtl_resil_push_ts(r->native_fail_ts, 8u, &r->native_fail_head, &r->native_fail_count, now_ns);
    const uint32_t recent = nvmtl_resil_count_window(
        r->native_fail_ts, 8u, r->native_fail_head, r->native_fail_count,
        now_ns, NVMTL_RESILIENCE_NATIVE_FAIL_WINDOW_NS);
    if (kernel_fail_closed || recent >= NVMTL_RESILIENCE_NATIVE_FAIL_THRESHOLD) {
        r->native_fallback_forced = true;
    }
    return r->native_fallback_forced;
}

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_CTX_RESILIENCE_H */
