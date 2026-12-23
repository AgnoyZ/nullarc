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
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../common/phx_ctx_recovery.h"
#include "nvmtl_cmd_refusal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_RESILIENCE_COMP_RECOVERY_WINDOW_NS  (30ull * PHX_CTX_NS_PER_SEC)
#define NVMTL_RESILIENCE_COMP_MAX_RECOVERIES      6u
#define NVMTL_RESILIENCE_NATIVE_FAIL_WINDOW_NS    (30ull * PHX_CTX_NS_PER_SEC)
#define NVMTL_RESILIENCE_NATIVE_FAIL_THRESHOLD    2u
#define NVMTL_HANG_DIAG_DRAW_MAX                  64u
#define NVMTL_HANG_DIAG_PROC_MAX                  24u   /* Item 265: sanitized process name (no path) */
#define NVMTL_HANG_DIAG_SURF_MAX                  4u    /* Item 265: bound IOSurface IDs (numeric only) */

typedef enum nvmtl_loss_action {
    NVMTL_LOSS_DISABLE_BACKEND = 0,   /* Latch g_state = -1 (guilty/banned app or exhausted budget) */
    NVMTL_LOSS_COMPOSITOR_RECOVER = 1 /* Keep g_state = 1 for WindowServer innocent reset recovery */
} nvmtl_loss_action_t;

typedef enum nvmtl_diag_queue_kind {
    NVMTL_DIAG_QUEUE_UNKNOWN = 0,
    NVMTL_DIAG_QUEUE_GFX     = 1,
    NVMTL_DIAG_QUEUE_COMPUTE = 2,
    NVMTL_DIAG_QUEUE_BLIT    = 3,
    NVMTL_DIAG_QUEUE_SDMA    = 4,
    NVMTL_DIAG_QUEUE_PRESENT = 5
} nvmtl_diag_queue_kind_t;

/* Bounded, privacy-safe snapshot of a GPU hang or slow-submit witness miss.
 * Never carries filesystem paths, usernames, or private app content. */
typedef struct nvmtl_hang_diag_info {
    uint64_t                submit_duration_ms;   /* Elapsed wait/submit duration in ms */
    uint64_t                budget_ms;            /* Configured wait budget in ms */
    uint32_t                expected_witness_seq; /* Expected keep-witness sequence (0 if none) */
    uint32_t                observed_witness_seq; /* Observed keep-witness slot value */
    nvmtl_diag_queue_kind_t queue_kind;           /* Ring / queue category */
    nvmtl_refusal           refusal_reason;       /* Sticky or one-shot refusal reason code */
    int32_t                 vk_result;            /* Underlying VkResult (0 if N/A) */
    uint32_t                draw_count;           /* Draws/dispatches recorded in the stalled CB */
    uint32_t                skipped_draws;        /* Draws/dispatches skipped in the stalled CB */
    char                    last_draw_summary[NVMTL_HANG_DIAG_DRAW_MAX]; /* Bounded sanitized tag */
    /* Item 265 P1 attribution: WHOSE command buffer failed, WHICH pipeline it last bound and WHICH IOSurface
     * IDs it touched. All fixed-size, privacy-safe (process name sanitized, numeric surface ids only). */
    int32_t                 pid;                  /* failing process pid */
    char                    proc_name[NVMTL_HANG_DIAG_PROC_MAX]; /* process name (sanitized by the formatter) */
    uint32_t                pipe_kind;            /* 0 none, 1 graphics, 2 compute */
    uint64_t                pipe_hash;            /* pipeline shape identity (nvk_pipeline.shape_identity) */
    uint32_t                shader_count;         /* shader modules in the last bound pipeline (best effort) */
    uint32_t                surface_count;        /* bound IOSurface IDs recorded (<= NVMTL_HANG_DIAG_SURF_MAX) */
    uint32_t                surface_ids[NVMTL_HANG_DIAG_SURF_MAX];
} nvmtl_hang_diag_info_t;

typedef struct nvmtl_ctx_resilience {
    phx_ctx_role_t role;
    bool           initialized;
    bool           backend_latched_down;
    bool           native_fallback_forced;
    bool           device_lost_latched;   /* Item 265: VK_ERROR_DEVICE_LOST / kernel fail-closed latched */

    uint32_t       device_lost_events;
    uint32_t       verified_reset_recoveries;

    uint32_t       compositor_recoveries;
    uint32_t       compositor_synth_cbs;
    uint32_t       backend_disables;
    uint32_t       native_transport_fails;
    uint32_t       post_disable_refusals;
    uint32_t       slow_submits;
    uint64_t       slowest_submit_ms;

    nvmtl_refusal  latch_reason;
    bool           has_last_hang_diag;
    nvmtl_hang_diag_info_t last_hang_diag;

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
    if (!ring || cap == 0u) return 0u;
    if (count > cap) count = cap;
    head %= cap;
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
    if (!ring || cap == 0u || !head || !count) return;
    const uint32_t slot = (*head) % cap;
    ring[slot] = now_ns;
    *head = (slot + 1u) % cap;
    if (*count < cap) (*count)++;
}

static inline const char *nvmtl_diag_queue_kind_name(nvmtl_diag_queue_kind_t kind)
{
    switch (kind) {
    case NVMTL_DIAG_QUEUE_GFX:     return "gfx";
    case NVMTL_DIAG_QUEUE_COMPUTE: return "compute";
    case NVMTL_DIAG_QUEUE_BLIT:    return "blit";
    case NVMTL_DIAG_QUEUE_SDMA:    return "sdma";
    case NVMTL_DIAG_QUEUE_PRESENT: return "present";
    default:                       return "unknown";
    }
}

/* Copy a short technical draw/pass tag into `dst`, stripping path separators and non-printable bytes
 * so filesystem paths or private app strings can never leak into hang diagnostics. */
static inline void nvmtl_hang_diag_sanitize_tag(const char *src, char *dst, size_t dst_cap)
{
    if (!dst || dst_cap == 0u) return;
    if (!src || !*src) {
        snprintf(dst, dst_cap, "none");
        return;
    }
    /* If the caller accidentally passed a path-like string, keep only the short safe token after
     * scrubbing path separators/colons/whitespace/control characters. */
    size_t w = 0u;
    bool saw_path = false;
    for (size_t i = 0u; src[i] != '\0' && w + 1u < dst_cap; i++) {
        const unsigned char ch = (unsigned char)src[i];
        if (ch == '/' || ch == '\\') {
            saw_path = true;
            break;
        }
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
            ch == '.' || ch == '=' || ch == ':') {
            dst[w++] = (char)ch;
        } else if (ch == ' ' || ch == '\t') {
            if (w > 0u && dst[w - 1u] != '_') dst[w++] = '_';
        }
    }
    if (saw_path || w == 0u) {
        snprintf(dst, dst_cap, "%s", saw_path ? "redacted" : "none");
        return;
    }
    dst[w] = '\0';
}

/* Format a bounded, privacy-safe single-line structured GPU hang diagnostic summary.
 * Always NUL-terminates `out` (when out != NULL && out_cap > 0) and returns the number of
 * bytes written (excluding NUL), clamped to out_cap - 1. */
static inline size_t nvmtl_hang_diag_format(const nvmtl_hang_diag_info_t *info,
                                            char *out, size_t out_cap)
{
    if (!out || out_cap == 0u) return 0u;
    if (!info) {
        const int n = snprintf(out, out_cap, "hang_diag: reason=NONE");
        if (n < 0) { out[0] = '\0'; return 0u; }
        return ((size_t)n >= out_cap) ? (out_cap - 1u) : (size_t)n;
    }

    char draw_tag[NVMTL_HANG_DIAG_DRAW_MAX];
    nvmtl_hang_diag_sanitize_tag(info->last_draw_summary, draw_tag, sizeof draw_tag);
    char proc_tag[NVMTL_HANG_DIAG_PROC_MAX];
    nvmtl_hang_diag_sanitize_tag(info->proc_name, proc_tag, sizeof proc_tag);
    const char *pipe = info->pipe_kind == 1u ? "graphics" : info->pipe_kind == 2u ? "compute" : "none";
    uint32_t ns = info->surface_count;
    if (ns > NVMTL_HANG_DIAG_SURF_MAX) ns = NVMTL_HANG_DIAG_SURF_MAX;

    const int n = snprintf(
        out, out_cap,
        "hang_diag: queue=%s dur_ms=%llu budget_ms=%llu witness_exp=%u witness_obs=%u "
        "reason=%s vk=%d draws=%u skipped=%u last=%s proc=%s pid=%d pipe=%s hash=0x%llx shaders=%u surf=%u:%u,%u,%u,%u",
        nvmtl_diag_queue_kind_name(info->queue_kind),
        (unsigned long long)info->submit_duration_ms,
        (unsigned long long)info->budget_ms,
        info->expected_witness_seq,
        info->observed_witness_seq,
        nvmtl_refusal_code_name(info->refusal_reason),
        (int)info->vk_result,
        info->draw_count,
        info->skipped_draws,
        draw_tag,
        proc_tag,
        (int)info->pid,
        pipe,
        (unsigned long long)info->pipe_hash,
        info->shader_count,
        ns,
        ns > 0u ? info->surface_ids[0] : 0u,
        ns > 1u ? info->surface_ids[1] : 0u,
        ns > 2u ? info->surface_ids[2] : 0u,
        ns > 3u ? info->surface_ids[3] : 0u);
    if (n < 0) {
        out[0] = '\0';
        return 0u;
    }
    return ((size_t)n >= out_cap) ? (out_cap - 1u) : (size_t)n;
}

/* Record a slow submit duration (ms) for diagnostics without altering backend health. */
static inline void nvmtl_ctx_resilience_note_slow_submit(nvmtl_ctx_resilience_t *r, uint64_t duration_ms)
{
    if (!r) return;
    r->slow_submits++;
    if (duration_ms > r->slowest_submit_ms) r->slowest_submit_ms = duration_ms;
}

/* Decide whether a submit/wait failure should permanently latch `g_state = -1` or allow bounded
 * compositor recovery. `kernel_ctx_banned` should be true only if the kernel explicitly reported
 * this context banned (never true for WindowServer under phx_ctx_recovery). `is_transient_reset`
 * is true for VK_ERROR_DEVICE_LOST / fence timeout / witness reset events where an innocent peer
 * was swept by another client's soft reset.
 *
 * Idempotent once `backend_latched_down` is true: repeat calls keep the backend disabled and never
 * resurrect a disabled context or overwrite the initial refusal latch reason. */
static inline nvmtl_loss_action_t nvmtl_ctx_resilience_on_vk_failure(
    nvmtl_ctx_resilience_t *r, uint64_t now_ns, bool is_transient_reset, bool kernel_ctx_banned)
{
    if (!r) return NVMTL_LOSS_DISABLE_BACKEND;
    if (r->backend_latched_down || r->device_lost_latched) {
        r->post_disable_refusals++;
        return NVMTL_LOSS_DISABLE_BACKEND;
    }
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
    if (r->latch_reason == NVMTL_REFUSE_NONE) {
        r->latch_reason = kernel_ctx_banned ? NVMTL_REFUSE_CTX_BANNED : NVMTL_REFUSE_BACKEND_DOWN;
    }
    return NVMTL_LOSS_DISABLE_BACKEND;
}

/* Item 265 P0: a VK_ERROR_DEVICE_LOST (or a kernel fail-closed / device-lost answer) is NOT an innocent soft-reset
 * transient. Latch the backend down for EVERY role -- WindowServer included -- so the compositor fails its command
 * buffer cleanly once instead of burning the 6 x 25 s grace loop against hardware the kernel already declared lost.
 * Idempotent: later calls keep the first latch reason and never resurrect the backend. */
static inline nvmtl_loss_action_t nvmtl_ctx_resilience_on_device_lost(nvmtl_ctx_resilience_t *r, uint64_t now_ns,
                                                                        nvmtl_refusal reason)
{
    (void)now_ns;
    if (!r) return NVMTL_LOSS_DISABLE_BACKEND;
    r->device_lost_events++;
    if (r->backend_latched_down) return NVMTL_LOSS_DISABLE_BACKEND;
    r->device_lost_latched = true;
    r->backend_latched_down = true;
    r->backend_disables++;
    r->latch_reason = (reason != NVMTL_REFUSE_NONE) ? reason : NVMTL_REFUSE_DEVICE_LOST;
    return NVMTL_LOSS_DISABLE_BACKEND;
}

/* Item 265 P0: the bounded compositor grace exists ONLY for a verified reset recovery (the kernel's post-reset
 * liveness probe passed, so the queue is alive again; a lost generation's wait now answers kIOReturnAborted ->
 * VK_ERROR_DEVICE_LOST instead of a false VK_SUCCESS). Returns COMPOSITOR_RECOVER for an innocent compositor inside
 * the 6-per-30 s budget and DISABLE_BACKEND otherwise (non-compositor, banned context, exhausted budget, or a
 * device already latched lost). */
static inline nvmtl_loss_action_t nvmtl_ctx_resilience_on_verified_reset(nvmtl_ctx_resilience_t *r, uint64_t now_ns,
                                                                          bool kernel_ctx_banned)
{
    if (!r) return NVMTL_LOSS_DISABLE_BACKEND;
    if (r->device_lost_latched || r->backend_latched_down) {
        r->post_disable_refusals++;
        return NVMTL_LOSS_DISABLE_BACKEND;
    }
    if (r->role == PHX_CTX_ROLE_COMPOSITOR && !kernel_ctx_banned) {
        const uint32_t recent = nvmtl_resil_count_window(
            r->comp_fail_ts, NVMTL_RESILIENCE_COMP_MAX_RECOVERIES,
            r->comp_fail_head, r->comp_fail_count,
            now_ns, NVMTL_RESILIENCE_COMP_RECOVERY_WINDOW_NS);
        if (recent < NVMTL_RESILIENCE_COMP_MAX_RECOVERIES) {
            nvmtl_resil_push_ts(r->comp_fail_ts, NVMTL_RESILIENCE_COMP_MAX_RECOVERIES,
                                &r->comp_fail_head, &r->comp_fail_count, now_ns);
            r->compositor_recoveries++;
            r->verified_reset_recoveries++;
            return NVMTL_LOSS_COMPOSITOR_RECOVER;
        }
    }
    r->backend_latched_down = true;
    r->backend_disables++;
    if (r->latch_reason == NVMTL_REFUSE_NONE)
        r->latch_reason = kernel_ctx_banned ? NVMTL_REFUSE_CTX_BANNED : NVMTL_REFUSE_BACKEND_DOWN;
    return NVMTL_LOSS_DISABLE_BACKEND;
}

/* Record a hang diagnostic snapshot along with a VK/witness failure transition. Preserves the
 * first hang diagnostic once latched down so subsequent refused calls cannot overwrite root cause. */
static inline nvmtl_loss_action_t nvmtl_ctx_resilience_on_hang_diag(
    nvmtl_ctx_resilience_t *r, uint64_t now_ns, bool is_transient_reset, bool kernel_ctx_banned,
    const nvmtl_hang_diag_info_t *diag)
{
    if (!r) return NVMTL_LOSS_DISABLE_BACKEND;
    const bool already_down = r->backend_latched_down;
    if (diag && diag->submit_duration_ms > r->slowest_submit_ms) {
        r->slowest_submit_ms = diag->submit_duration_ms;
    }
    const nvmtl_loss_action_t action =
        nvmtl_ctx_resilience_on_vk_failure(r, now_ns, is_transient_reset, kernel_ctx_banned);
    if (diag && !already_down) {
        nvmtl_hang_diag_info_t copy = *diag;
        nvmtl_hang_diag_sanitize_tag(diag->last_draw_summary, copy.last_draw_summary,
                                     sizeof copy.last_draw_summary);
        if (action == NVMTL_LOSS_DISABLE_BACKEND && copy.refusal_reason != NVMTL_REFUSE_NONE) {
            r->latch_reason = copy.refusal_reason;
        }
        r->last_hang_diag = copy;
        r->has_last_hang_diag = true;
    }
    return action;
}

/* Idempotent post-refusal query for subsequent command-buffer / encoder creation attempts.
 * Returns NVMTL_REFUSE_NONE while healthy, or the latched sticky refusal reason once disabled. */
static inline nvmtl_refusal nvmtl_ctx_resilience_check_refusal(nvmtl_ctx_resilience_t *r)
{
    if (!r) return NVMTL_REFUSE_BACKEND_DOWN;
    if (!r->backend_latched_down) return NVMTL_REFUSE_NONE;
    r->post_disable_refusals++;
    return (r->latch_reason != NVMTL_REFUSE_NONE) ? r->latch_reason : NVMTL_REFUSE_BACKEND_DOWN;
}

/* On a healthy submit/wait completion, clear compositor recovery burst state.
 * A latched-down backend stays latched down (never silently re-enabled). */
static inline void nvmtl_ctx_resilience_on_vk_success(nvmtl_ctx_resilience_t *r)
{
    if (!r || r->backend_latched_down) return;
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
