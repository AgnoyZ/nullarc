/* SPDX-License-Identifier: MIT */
/*
 * phx_ctx_recovery.c — Pure C11 per-context GPU hang isolation & self-healing
 * recovery state machine.
 *
 * Freestanding-compatible: relies only on <stdint.h>, <stddef.h>, <stdbool.h>
 * (no libc string/malloc dependencies, no floating point, no internal locks).
 * Safe for direct inclusion in PhxBringup (XNU kernel) and NVMTLDriver
 * (macOS userspace).
 */

#include "phx_ctx_recovery.h"

/* ---- Local freestanding helpers (zero libc dependency) -------------------------------------- */

static void ctx_zero_bytes(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) {
        p[i] = 0u;
    }
}

static bool ctx_str_eq(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Return basename after last '/', or original string if no slash. */
static const char *ctx_basename(const char *path)
{
    if (!path) return "";
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/') base = p + 1;
    }
    return base;
}

static uint32_t sat_inc_u32(uint32_t v)
{
    return (v == UINT32_MAX) ? UINT32_MAX : (v + 1u);
}

static uint32_t sat_mul_u32(uint32_t a, uint32_t b)
{
    if (a == 0u || b == 0u) return 0u;
    if (a > UINT32_MAX / b) return UINT32_MAX;
    return a * b;
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b)
{
    if (a > UINT64_MAX - b) return UINT64_MAX;
    return a + b;
}

/* ---- Internal lookup & sliding-window helpers ----------------------------------------------- */

static phx_ctx_entry_t *find_entry_mut(phx_ctx_recovery_t *rec, uint32_t ctx_id)
{
    if (!rec || ctx_id == 0u) return NULL;
    for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        if (rec->entries[i].state != PHX_CTX_STATE_FREE &&
            rec->entries[i].ctx_id == ctx_id) {
            return &rec->entries[i];
        }
    }
    return NULL;
}

static const phx_ctx_entry_t *find_entry_const(const phx_ctx_recovery_t *rec, uint32_t ctx_id)
{
    if (!rec || ctx_id == 0u) return NULL;
    for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        if (rec->entries[i].state != PHX_CTX_STATE_FREE &&
            rec->entries[i].ctx_id == ctx_id) {
            return &rec->entries[i];
        }
    }
    return NULL;
}

static void ring_push_ts(uint64_t *ring, uint32_t cap,
                         uint32_t *head, uint32_t *count,
                         uint64_t ts_ns)
{
    ring[*head] = ts_ns;
    *head = (*head + 1u) % cap;
    if (*count < cap) {
        (*count)++;
    }
}

/* Count timestamps in ring whose age (now_ns - ts) <= window_ns.
 * Handles non-monotonic/backwards clock safely: if ts > now_ns, treat as inside
 * current window without unsigned underflow. */
static uint32_t ring_count_in_window(const uint64_t *ring, uint32_t cap,
                                     uint32_t head, uint32_t count,
                                     uint64_t now_ns, uint64_t window_ns)
{
    uint32_t n = 0u;
    if (count > cap) count = cap;
    for (uint32_t i = 0u; i < count; i++) {
        const uint32_t idx = (head + cap - 1u - i) % cap;
        const uint64_t ts = ring[idx];
        if (window_ns == 0u) {
            n++;
        } else if (ts > now_ns) {
            n++;
        } else if (now_ns - ts <= window_ns) {
            n++;
        }
    }
    return n;
}

static uint32_t effective_hang_threshold(const phx_ctx_recovery_config_t *cfg,
                                         phx_ctx_role_t role)
{
    uint32_t base = cfg->app_ban_hang_threshold;
    if (base == 0u) base = 1u;
    if (role == PHX_CTX_ROLE_SYSTEM) {
        uint32_t mult = cfg->system_ban_multiplier;
        if (mult < 1u) mult = 1u;
        return sat_mul_u32(base, mult);
    }
    return base;
}

static uint32_t effective_fault_threshold(const phx_ctx_recovery_config_t *cfg,
                                          phx_ctx_role_t role)
{
    uint32_t base = cfg->app_ban_fault_threshold;
    if (base == 0u) base = 1u;
    if (role == PHX_CTX_ROLE_SYSTEM) {
        uint32_t mult = cfg->system_ban_multiplier;
        if (mult < 1u) mult = 1u;
        return sat_mul_u32(base, mult);
    }
    return base;
}

static void refresh_entry_windows(const phx_ctx_recovery_t *rec,
                                  phx_ctx_entry_t *e,
                                  uint64_t now_ns)
{
    e->window_hangs = ring_count_in_window(e->hang_ts,
                                           PHX_CTX_RECOVERY_MAX_FAULT_EVENTS,
                                           e->hang_ts_head,
                                           e->hang_ts_count,
                                           now_ns,
                                           rec->cfg.hang_window_ns);
    e->window_page_faults = ring_count_in_window(e->fault_ts,
                                                 PHX_CTX_RECOVERY_MAX_FAULT_EVENTS,
                                                 e->fault_ts_head,
                                                 e->fault_ts_count,
                                                 now_ns,
                                                 rec->cfg.hang_window_ns);
}

static bool maybe_unban_entry(phx_ctx_recovery_t *rec,
                              phx_ctx_entry_t *e,
                              uint64_t now_ns)
{
    if (e->state != PHX_CTX_STATE_BANNED) return false;
    if (!rec->cfg.allow_cooldown_unban) return false;
    if (e->cooldown_until_ns == 0u || now_ns < e->cooldown_until_ns) return false;

    /* Cooldown expired: cleanly restore to HEALTHY and clear sliding-window history
     * so the first submission after unban starts fresh. Lifetime counters remain
     * intact for telemetry. */
    e->state = PHX_CTX_STATE_HEALTHY;
    e->banned_at_ns = 0u;
    e->cooldown_until_ns = 0u;
    e->consecutive_hangs = 0u;
    e->hang_ts_head = 0u;
    e->hang_ts_count = 0u;
    e->fault_ts_head = 0u;
    e->fault_ts_count = 0u;
    e->window_hangs = 0u;
    e->window_page_faults = 0u;
    if (rec->stats.banned_contexts > 0u) {
        rec->stats.banned_contexts--;
    }
    rec->stats.ctx_unbans = sat_inc_u32(rec->stats.ctx_unbans);
    return true;
}

static void transition_to_banned(phx_ctx_recovery_t *rec,
                                 phx_ctx_entry_t *e,
                                 uint64_t now_ns)
{
    /* Hard invariant: PHX_CTX_ROLE_COMPOSITOR (WindowServer) is NEVER banned. */
    if (e->role == PHX_CTX_ROLE_COMPOSITOR) {
        e->compositor_graces = sat_inc_u32(e->compositor_graces);
        rec->stats.compositor_graces = sat_inc_u32(rec->stats.compositor_graces);
        if (e->state == PHX_CTX_STATE_HEALTHY) {
            e->state = PHX_CTX_STATE_WARNED;
        }
        return;
    }

    if (e->state != PHX_CTX_STATE_BANNED) {
        e->state = PHX_CTX_STATE_BANNED;
        e->ban_count = sat_inc_u32(e->ban_count);
        rec->stats.banned_contexts = sat_inc_u32(rec->stats.banned_contexts);
        rec->stats.ctx_bans = sat_inc_u32(rec->stats.ctx_bans);
    }
    e->banned_at_ns = now_ns;
    if (rec->cfg.allow_cooldown_unban && rec->cfg.ban_cooldown_ns > 0u) {
        e->cooldown_until_ns = sat_add_u64(now_ns, rec->cfg.ban_cooldown_ns);
    } else {
        e->cooldown_until_ns = 0u;
    }
}

/* Record a soft-reset storm sample and evaluate Stage 4 fail-closed trigger. */
static bool record_storm_and_check_fail_closed(phx_ctx_recovery_t *rec,
                                               uint32_t ctx_id,
                                               int32_t pid,
                                               uint64_t now_ns)
{
    const uint32_t cap = PHX_CTX_RECOVERY_MAX_STORM_EVENTS;
    rec->storm_ring[rec->storm_head].ts_ns = now_ns;
    rec->storm_ring[rec->storm_head].ctx_id = ctx_id;
    rec->storm_ring[rec->storm_head].pid = pid;
    rec->storm_head = (rec->storm_head + 1u) % cap;
    if (rec->storm_count < cap) {
        rec->storm_count++;
    }

    const uint32_t limit = rec->cfg.storm_soft_reset_limit;
    if (limit == 0u) return false;

    uint32_t in_window = 0u;
    uint32_t distinct_ctxs[PHX_CTX_RECOVERY_MAX_STORM_EVENTS];
    uint32_t distinct_count = 0u;

    for (uint32_t i = 0u; i < rec->storm_count; i++) {
        const uint32_t idx = (rec->storm_head + cap - 1u - i) % cap;
        const phx_storm_event_t *ev = &rec->storm_ring[idx];
        bool recent = false;
        if (rec->cfg.storm_window_ns == 0u || ev->ts_ns > now_ns) {
            recent = true;
        } else if (now_ns - ev->ts_ns <= rec->cfg.storm_window_ns) {
            recent = true;
        }
        if (!recent) continue;

        in_window++;
        /* Track distinct guilty contexts (non-zero ctx_id, or fallback to unique negative sentinel). */
        uint32_t key = ev->ctx_id;
        bool seen = false;
        for (uint32_t k = 0u; k < distinct_count; k++) {
            if (distinct_ctxs[k] == key) {
                seen = true;
                break;
            }
        }
        if (!seen && distinct_count < cap) {
            distinct_ctxs[distinct_count++] = key;
        }
    }

    uint32_t min_distinct = rec->cfg.storm_distinct_ctx_min;
    if (min_distinct < 1u) min_distinct = 1u;

    if (in_window >= limit && distinct_count >= min_distinct) {
        if (!rec->fail_closed) {
            rec->fail_closed = true;
            rec->gfxoff_forced_off = true;
            rec->native_optin_forced_off = true;
            rec->last_fail_closed_ns = now_ns;
            rec->stats.fail_closed_trips = sat_inc_u32(rec->stats.fail_closed_trips);
            rec->stats.fail_closed_active = true;
            rec->stats.gfxoff_forced_off = true;
            rec->stats.native_optin_forced_off = true;
            rec->stats.last_fail_closed_ns = now_ns;
        }
        return true;
    }
    return rec->fail_closed;
}

/* ---- Public API ----------------------------------------------------------------------------- */

void phx_ctx_recovery_default_config(phx_ctx_recovery_config_t *cfg)
{
    if (!cfg) return;
    cfg->hang_window_ns          = PHX_CTX_DEFAULT_WINDOW_NS;
    cfg->ban_cooldown_ns         = PHX_CTX_DEFAULT_COOLDOWN_NS;
    cfg->storm_window_ns         = PHX_CTX_DEFAULT_STORM_WINDOW_NS;
    cfg->app_ban_hang_threshold  = PHX_CTX_DEFAULT_BAN_THRESHOLD;
    cfg->app_ban_fault_threshold = PHX_CTX_DEFAULT_PAGEFAULT_THRESHOLD;
    cfg->system_ban_multiplier   = PHX_CTX_DEFAULT_SYSTEM_BAN_MULT;
    cfg->storm_soft_reset_limit  = PHX_CTX_DEFAULT_STORM_RESETS;
    cfg->storm_distinct_ctx_min  = PHX_CTX_DEFAULT_STORM_DISTINCT_CTXS;
    cfg->allow_cooldown_unban    = true;
}

phx_ctx_rec_status_t phx_ctx_recovery_init(phx_ctx_recovery_t *rec,
                                           const phx_ctx_recovery_config_t *cfg)
{
    if (!rec) return PHX_CTX_REC_ERR_INVALID;
    ctx_zero_bytes(rec, sizeof(*rec));
    if (cfg) {
        rec->cfg = *cfg;
        if (rec->cfg.app_ban_hang_threshold == 0u) {
            rec->cfg.app_ban_hang_threshold = PHX_CTX_DEFAULT_BAN_THRESHOLD;
        }
        if (rec->cfg.app_ban_fault_threshold == 0u) {
            rec->cfg.app_ban_fault_threshold = PHX_CTX_DEFAULT_PAGEFAULT_THRESHOLD;
        }
        if (rec->cfg.system_ban_multiplier == 0u) {
            rec->cfg.system_ban_multiplier = 1u;
        }
        if (rec->cfg.storm_soft_reset_limit > PHX_CTX_RECOVERY_MAX_STORM_EVENTS) {
            rec->cfg.storm_soft_reset_limit = PHX_CTX_RECOVERY_MAX_STORM_EVENTS;
        }
        if (rec->cfg.storm_distinct_ctx_min == 0u) {
            rec->cfg.storm_distinct_ctx_min = 1u;
        }
    } else {
        phx_ctx_recovery_default_config(&rec->cfg);
    }
    rec->next_pid_gen = 1u;
    return PHX_CTX_REC_OK;
}

phx_ctx_role_t phx_ctx_recovery_classify_proc(const char *proc_name)
{
    const char *base = ctx_basename(proc_name);
    if (!base || base[0] == '\0') {
        return PHX_CTX_ROLE_APP;
    }

    if (ctx_str_eq(base, "WindowServer")) {
        return PHX_CTX_ROLE_COMPOSITOR;
    }

    if (ctx_str_eq(base, "loginwindow") ||
        ctx_str_eq(base, "CoreDisplay") ||
        ctx_str_eq(base, "Dock") ||
        ctx_str_eq(base, "SystemUIServer") ||
        ctx_str_eq(base, "ControlCenter") ||
        ctx_str_eq(base, "NotificationCenter") ||
        ctx_str_eq(base, "kernel_task")) {
        return PHX_CTX_ROLE_SYSTEM;
    }

    if (ctx_str_eq(base, "VTDecoderXPCService") ||
        ctx_str_eq(base, "VTEncoderXPCService") ||
        ctx_str_eq(base, "MTLCompilerService") ||
        ctx_str_eq(base, "python3") ||
        ctx_str_eq(base, "python") ||
        ctx_str_eq(base, "llama-cli") ||
        ctx_str_eq(base, "llama-server") ||
        ctx_str_eq(base, "ollama") ||
        ctx_str_eq(base, "com.apple.WebKit.GPU") ||
        ctx_str_eq(base, "WebContent")) {
        return PHX_CTX_ROLE_COMPUTE_MEDIA;
    }

    return PHX_CTX_ROLE_APP;
}

phx_ctx_rec_status_t phx_ctx_recovery_register(phx_ctx_recovery_t *rec,
                                               uint32_t ctx_id,
                                               int32_t pid,
                                               phx_ctx_role_t role,
                                               uint64_t now_ns)
{
    if (!rec || ctx_id == 0u || pid < 0) return PHX_CTX_REC_ERR_INVALID;
    if (role != PHX_CTX_ROLE_APP &&
        role != PHX_CTX_ROLE_COMPUTE_MEDIA &&
        role != PHX_CTX_ROLE_SYSTEM &&
        role != PHX_CTX_ROLE_COMPOSITOR) {
        return PHX_CTX_REC_ERR_INVALID;
    }

    phx_ctx_entry_t *free_slot = NULL;
    for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        if (rec->entries[i].state != PHX_CTX_STATE_FREE) {
            if (rec->entries[i].ctx_id == ctx_id) {
                return PHX_CTX_REC_ERR_EXISTS;
            }
        } else if (!free_slot) {
            free_slot = &rec->entries[i];
        }
    }

    if (!free_slot) {
        rec->stats.table_exhaustions = sat_inc_u32(rec->stats.table_exhaustions);
        return PHX_CTX_REC_ERR_FULL;
    }

    ctx_zero_bytes(free_slot, sizeof(*free_slot));
    free_slot->ctx_id = ctx_id;
    free_slot->pid = pid;
    free_slot->pid_gen = rec->next_pid_gen++;
    if (rec->next_pid_gen == 0u) rec->next_pid_gen = 1u;
    free_slot->role = role;
    free_slot->state = PHX_CTX_STATE_HEALTHY;
    free_slot->created_ns = now_ns;

    rec->stats.active_contexts = sat_inc_u32(rec->stats.active_contexts);
    if (rec->stats.active_contexts > rec->stats.peak_contexts) {
        rec->stats.peak_contexts = rec->stats.active_contexts;
    }
    return PHX_CTX_REC_OK;
}

phx_ctx_rec_status_t phx_ctx_recovery_unregister(phx_ctx_recovery_t *rec,
                                                 uint32_t ctx_id)
{
    if (!rec || ctx_id == 0u) return PHX_CTX_REC_ERR_INVALID;
    phx_ctx_entry_t *e = find_entry_mut(rec, ctx_id);
    if (!e) return PHX_CTX_REC_ERR_NOTFOUND;

    if (e->state == PHX_CTX_STATE_BANNED && rec->stats.banned_contexts > 0u) {
        rec->stats.banned_contexts--;
    }
    if (rec->stats.active_contexts > 0u) {
        rec->stats.active_contexts--;
    }
    ctx_zero_bytes(e, sizeof(*e));
    e->state = PHX_CTX_STATE_FREE;
    return PHX_CTX_REC_OK;
}

uint32_t phx_ctx_recovery_purge_pid(phx_ctx_recovery_t *rec, int32_t pid)
{
    if (!rec || pid <= 0) return 0u;
    uint32_t removed = 0u;
    for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        phx_ctx_entry_t *e = &rec->entries[i];
        if (e->state != PHX_CTX_STATE_FREE && e->pid == pid) {
            if (e->state == PHX_CTX_STATE_BANNED && rec->stats.banned_contexts > 0u) {
                rec->stats.banned_contexts--;
            }
            if (rec->stats.active_contexts > 0u) {
                rec->stats.active_contexts--;
            }
            ctx_zero_bytes(e, sizeof(*e));
            e->state = PHX_CTX_STATE_FREE;
            removed++;
        }
    }
    return removed;
}

phx_ctx_rec_status_t phx_ctx_recovery_bind_vmid(phx_ctx_recovery_t *rec,
                                                uint32_t ctx_id,
                                                uint32_t vmid)
{
    if (!rec || ctx_id == 0u) return PHX_CTX_REC_ERR_INVALID;
    phx_ctx_entry_t *e = find_entry_mut(rec, ctx_id);
    if (!e) return PHX_CTX_REC_ERR_NOTFOUND;
    e->vmid = vmid;
    return PHX_CTX_REC_OK;
}

phx_submit_verdict_t phx_ctx_recovery_check_submit(phx_ctx_recovery_t *rec,
                                                   uint32_t ctx_id,
                                                   uint64_t now_ns)
{
    if (!rec) return PHX_SUBMIT_ALLOW;

    phx_ctx_entry_t *e = find_entry_mut(rec, ctx_id);

    /* Fail-closed valve: protect display by allowing COMPOSITOR (WindowServer)
     * in degraded mode while refusing all non-compositor submissions. */
    if (rec->fail_closed) {
        if (e && e->role == PHX_CTX_ROLE_COMPOSITOR) {
            return PHX_SUBMIT_ALLOW_DEGRADED;
        }
        if (e) {
            e->rejected_submits = sat_inc_u32(e->rejected_submits);
        }
        rec->stats.fast_rejected_submits = sat_inc_u32(rec->stats.fast_rejected_submits);
        return PHX_SUBMIT_REJECT_FAIL_CLOSED;
    }

    if (!e) {
        return PHX_SUBMIT_ALLOW;
    }

    /* Compositor is never banned, regardless of state. */
    if (e->role == PHX_CTX_ROLE_COMPOSITOR) {
        return PHX_SUBMIT_ALLOW;
    }

    if (e->state == PHX_CTX_STATE_BANNED) {
        if (maybe_unban_entry(rec, e, now_ns)) {
            return PHX_SUBMIT_ALLOW;
        }
        e->rejected_submits = sat_inc_u32(e->rejected_submits);
        rec->stats.fast_rejected_submits = sat_inc_u32(rec->stats.fast_rejected_submits);
        return PHX_SUBMIT_REJECT_BANNED;
    }

    return PHX_SUBMIT_ALLOW;
}

phx_ctx_rec_status_t phx_ctx_recovery_note_healthy(phx_ctx_recovery_t *rec,
                                                   uint32_t ctx_id,
                                                   uint64_t now_ns)
{
    if (!rec || ctx_id == 0u) return PHX_CTX_REC_ERR_INVALID;
    phx_ctx_entry_t *e = find_entry_mut(rec, ctx_id);
    if (!e) return PHX_CTX_REC_ERR_NOTFOUND;

    e->consecutive_hangs = 0u;
    e->last_healthy_ns = now_ns;
    refresh_entry_windows(rec, e, now_ns);
    if (e->state == PHX_CTX_STATE_WARNED &&
        e->window_hangs == 0u &&
        e->window_page_faults == 0u) {
        e->state = PHX_CTX_STATE_HEALTHY;
    }
    return PHX_CTX_REC_OK;
}

phx_ctx_rec_status_t phx_ctx_recovery_on_event(phx_ctx_recovery_t *rec,
                                               uint32_t ctx_id,
                                               uint32_t vmid,
                                               phx_hang_event_kind_t event_kind,
                                               uint64_t now_ns,
                                               phx_recovery_decision_t *out_decision)
{
    if (!rec || !out_decision) return PHX_CTX_REC_ERR_INVALID;
    ctx_zero_bytes(out_decision, sizeof(*out_decision));
    out_decision->action = PHX_RECOVERY_NONE;
    out_decision->guilty_ctx_id = ctx_id;
    out_decision->guilty_vmid = vmid;
    out_decision->preserve_display = true;

    phx_ctx_entry_t *e = find_entry_mut(rec, ctx_id);
    if (e) {
        if (vmid != 0u) e->vmid = vmid;
        out_decision->guilty_pid = e->pid;
        out_decision->guilty_vmid = e->vmid;
        rec->stats.last_guilty_ctx_id = e->ctx_id;
        rec->stats.last_guilty_pid = e->pid;
        rec->stats.last_guilty_vmid = e->vmid;
    } else if (ctx_id != 0u) {
        rec->stats.last_guilty_ctx_id = ctx_id;
        rec->stats.last_guilty_vmid = vmid;
    }

    switch (event_kind) {
    case PHX_HANG_EVENT_TIMEOUT: {
        rec->stats.total_hang_events = sat_inc_u32(rec->stats.total_hang_events);
        rec->stats.queue_reset_attempts = sat_inc_u32(rec->stats.queue_reset_attempts);

        if (!e) {
            out_decision->action = rec->fail_closed
                ? PHX_RECOVERY_FAIL_CLOSED
                : PHX_RECOVERY_QUEUE_RESET;
            out_decision->disable_gfxoff = rec->gfxoff_forced_off;
            out_decision->disable_native_optin = rec->native_optin_forced_off;
            return PHX_CTX_REC_OK;
        }

        /* Expire an old cooldown first if needed. */
        (void)maybe_unban_entry(rec, e, now_ns);

        e->hang_count = sat_inc_u32(e->hang_count);
        e->consecutive_hangs = sat_inc_u32(e->consecutive_hangs);
        e->queue_resets = sat_inc_u32(e->queue_resets);
        e->last_hang_ns = now_ns;
        ring_push_ts(e->hang_ts, PHX_CTX_RECOVERY_MAX_FAULT_EVENTS,
                     &e->hang_ts_head, &e->hang_ts_count, now_ns);
        refresh_entry_windows(rec, e, now_ns);

        const uint32_t thresh = effective_hang_threshold(&rec->cfg, e->role);
        if (e->window_hangs >= thresh) {
            if (e->role == PHX_CTX_ROLE_COMPOSITOR) {
                transition_to_banned(rec, e, now_ns); /* records grace, keeps unbanned */
                out_decision->compositor_protected = true;
                out_decision->action = rec->fail_closed
                    ? PHX_RECOVERY_FAIL_CLOSED
                    : PHX_RECOVERY_QUEUE_RESET;
            } else {
                transition_to_banned(rec, e, now_ns);
                out_decision->context_banned = true;
                out_decision->cooldown_until_ns = e->cooldown_until_ns;
                out_decision->action = rec->fail_closed
                    ? PHX_RECOVERY_FAIL_CLOSED
                    : PHX_RECOVERY_CTX_BAN;
            }
        } else {
            if (e->state == PHX_CTX_STATE_HEALTHY) {
                e->state = PHX_CTX_STATE_WARNED;
            }
            out_decision->action = rec->fail_closed
                ? PHX_RECOVERY_FAIL_CLOSED
                : PHX_RECOVERY_QUEUE_RESET;
        }

        out_decision->ctx_state_after = e->state;
        out_decision->window_hangs = e->window_hangs;
        out_decision->window_page_faults = e->window_page_faults;
        out_decision->disable_gfxoff = rec->gfxoff_forced_off;
        out_decision->disable_native_optin = rec->native_optin_forced_off;
        return PHX_CTX_REC_OK;
    }

    case PHX_HANG_EVENT_QUEUE_RESET_OK: {
        rec->stats.queue_reset_successes = sat_inc_u32(rec->stats.queue_reset_successes);
        if (!e) {
            out_decision->action = PHX_RECOVERY_NONE;
            return PHX_CTX_REC_OK;
        }
        refresh_entry_windows(rec, e, now_ns);
        const uint32_t thresh = effective_hang_threshold(&rec->cfg, e->role);
        if (e->state == PHX_CTX_STATE_BANNED) {
            out_decision->context_banned = true;
            out_decision->cooldown_until_ns = e->cooldown_until_ns;
            out_decision->action = PHX_RECOVERY_CTX_BAN;
        } else if (e->window_hangs >= thresh) {
            if (e->role == PHX_CTX_ROLE_COMPOSITOR) {
                transition_to_banned(rec, e, now_ns);
                out_decision->compositor_protected = true;
                out_decision->action = PHX_RECOVERY_NONE;
            } else {
                transition_to_banned(rec, e, now_ns);
                out_decision->context_banned = true;
                out_decision->cooldown_until_ns = e->cooldown_until_ns;
                out_decision->action = PHX_RECOVERY_CTX_BAN;
            }
        } else {
            out_decision->action = PHX_RECOVERY_NONE;
        }
        out_decision->ctx_state_after = e->state;
        out_decision->window_hangs = e->window_hangs;
        out_decision->window_page_faults = e->window_page_faults;
        return PHX_CTX_REC_OK;
    }

    case PHX_HANG_EVENT_QUEUE_RESET_FAIL: {
        rec->stats.queue_reset_failures = sat_inc_u32(rec->stats.queue_reset_failures);
        rec->stats.soft_resets = sat_inc_u32(rec->stats.soft_resets);

        int32_t guilty_pid = e ? e->pid : 0;
        if (e) {
            e->soft_resets = sat_inc_u32(e->soft_resets);
            refresh_entry_windows(rec, e, now_ns);
            const uint32_t thresh = effective_hang_threshold(&rec->cfg, e->role);
            if (e->window_hangs >= thresh) {
                if (e->role == PHX_CTX_ROLE_COMPOSITOR) {
                    transition_to_banned(rec, e, now_ns);
                    out_decision->compositor_protected = true;
                } else {
                    transition_to_banned(rec, e, now_ns);
                    out_decision->context_banned = true;
                    out_decision->cooldown_until_ns = e->cooldown_until_ns;
                }
            }
            out_decision->ctx_state_after = e->state;
            out_decision->window_hangs = e->window_hangs;
            out_decision->window_page_faults = e->window_page_faults;
        }

        const bool tripped = record_storm_and_check_fail_closed(rec, ctx_id, guilty_pid, now_ns);
        if (tripped) {
            out_decision->action = PHX_RECOVERY_FAIL_CLOSED;
            out_decision->disable_gfxoff = true;
            out_decision->disable_native_optin = true;
            out_decision->preserve_display = true;
        } else {
            out_decision->action = PHX_RECOVERY_SOFT_RESET;
        }
        return PHX_CTX_REC_OK;
    }

    case PHX_HANG_EVENT_SOFT_RESET_DONE: {
        rec->stats.soft_resets = sat_inc_u32(rec->stats.soft_resets);
        int32_t guilty_pid = e ? e->pid : 0;
        if (e) {
            e->soft_resets = sat_inc_u32(e->soft_resets);
            refresh_entry_windows(rec, e, now_ns);
            out_decision->ctx_state_after = e->state;
            out_decision->context_banned = (e->state == PHX_CTX_STATE_BANNED);
            out_decision->cooldown_until_ns = e->cooldown_until_ns;
            out_decision->window_hangs = e->window_hangs;
            out_decision->window_page_faults = e->window_page_faults;
        }
        const bool tripped = record_storm_and_check_fail_closed(rec, ctx_id, guilty_pid, now_ns);
        if (tripped) {
            out_decision->action = PHX_RECOVERY_FAIL_CLOSED;
            out_decision->disable_gfxoff = true;
            out_decision->disable_native_optin = true;
            out_decision->preserve_display = true;
        } else {
            out_decision->action = PHX_RECOVERY_NONE;
        }
        return PHX_CTX_REC_OK;
    }

    case PHX_HANG_EVENT_PAGE_FAULT: {
        rec->stats.total_page_faults = sat_inc_u32(rec->stats.total_page_faults);
        if (!e) {
            out_decision->action = rec->fail_closed
                ? PHX_RECOVERY_FAIL_CLOSED
                : PHX_RECOVERY_QUEUE_RESET;
            out_decision->disable_gfxoff = rec->gfxoff_forced_off;
            out_decision->disable_native_optin = rec->native_optin_forced_off;
            return PHX_CTX_REC_OK;
        }

        (void)maybe_unban_entry(rec, e, now_ns);

        e->page_fault_count = sat_inc_u32(e->page_fault_count);
        e->last_hang_ns = now_ns;
        ring_push_ts(e->fault_ts, PHX_CTX_RECOVERY_MAX_FAULT_EVENTS,
                     &e->fault_ts_head, &e->fault_ts_count, now_ns);
        refresh_entry_windows(rec, e, now_ns);

        const uint32_t fthresh = effective_fault_threshold(&rec->cfg, e->role);
        if (e->window_page_faults >= fthresh) {
            if (e->role == PHX_CTX_ROLE_COMPOSITOR) {
                transition_to_banned(rec, e, now_ns);
                out_decision->compositor_protected = true;
                out_decision->action = rec->fail_closed
                    ? PHX_RECOVERY_FAIL_CLOSED
                    : PHX_RECOVERY_QUEUE_RESET;
            } else {
                transition_to_banned(rec, e, now_ns);
                out_decision->context_banned = true;
                out_decision->cooldown_until_ns = e->cooldown_until_ns;
                out_decision->action = rec->fail_closed
                    ? PHX_RECOVERY_FAIL_CLOSED
                    : PHX_RECOVERY_CTX_BAN;
            }
        } else {
            if (e->state == PHX_CTX_STATE_HEALTHY) {
                e->state = PHX_CTX_STATE_WARNED;
            }
            out_decision->action = rec->fail_closed
                ? PHX_RECOVERY_FAIL_CLOSED
                : PHX_RECOVERY_QUEUE_RESET;
        }
        out_decision->ctx_state_after = e->state;
        out_decision->window_hangs = e->window_hangs;
        out_decision->window_page_faults = e->window_page_faults;
        out_decision->disable_gfxoff = rec->gfxoff_forced_off;
        out_decision->disable_native_optin = rec->native_optin_forced_off;
        return PHX_CTX_REC_OK;
    }
    }

    return PHX_CTX_REC_ERR_INVALID;
}

phx_ctx_rec_status_t phx_ctx_recovery_classify_batch(phx_ctx_recovery_t *rec,
                                                     const phx_batch_submission_t *entries,
                                                     uint32_t count,
                                                     uint64_t hw_fence,
                                                     bool credit_innocent_drop,
                                                     phx_batch_classification_t *out_class)
{
    if (!out_class) return PHX_CTX_REC_ERR_INVALID;
    if (count > 0u && !entries) return PHX_CTX_REC_ERR_INVALID;
    if (count > PHX_CTX_RECOVERY_MAX_BATCH_ENTRIES) return PHX_CTX_REC_ERR_INVALID;

    ctx_zero_bytes(out_class, sizeof(*out_class));

    /* Pass 1: locate the oldest unfinished submission (minimum seq > hw_fence). */
    uint32_t guilty_idx = UINT32_MAX;
    uint64_t min_unfinished_seq = UINT64_MAX;
    for (uint32_t i = 0u; i < count; i++) {
        if (entries[i].seq > hw_fence) {
            if (guilty_idx == UINT32_MAX || entries[i].seq < min_unfinished_seq) {
                min_unfinished_seq = entries[i].seq;
                guilty_idx = i;
            }
        }
    }

    if (guilty_idx == UINT32_MAX) {
        out_class->completed_count = count;
        for (uint32_t i = 0u; i < count; i++) {
            out_class->blame[i] = PHX_BLAME_COMPLETED;
        }
        return PHX_CTX_REC_OK;
    }

    out_class->found_guilty = true;
    out_class->guilty_seq = entries[guilty_idx].seq;
    out_class->guilty_ctx_id = entries[guilty_idx].ctx_id;
    out_class->guilty_pid = entries[guilty_idx].pid;
    out_class->guilty_vmid = entries[guilty_idx].vmid;

    /* Pass 2: label every entry Completed, Guilty, or Innocent. */
    for (uint32_t i = 0u; i < count; i++) {
        const phx_batch_submission_t *sub = &entries[i];
        if (sub->seq <= hw_fence) {
            out_class->blame[i] = PHX_BLAME_COMPLETED;
            out_class->completed_count++;
            continue;
        }

        bool same_guilty = false;
        if (out_class->guilty_ctx_id != 0u) {
            same_guilty = (sub->ctx_id == out_class->guilty_ctx_id);
        } else if (out_class->guilty_vmid != 0u) {
            same_guilty = (sub->vmid == out_class->guilty_vmid);
        } else {
            same_guilty = (i == guilty_idx);
        }

        if (same_guilty) {
            out_class->blame[i] = PHX_BLAME_GUILTY;
            out_class->guilty_count++;
        } else {
            out_class->blame[i] = PHX_BLAME_INNOCENT;
            out_class->innocent_count++;
            if (rec) {
                rec->stats.innocent_context_saves = sat_inc_u32(rec->stats.innocent_context_saves);
                phx_ctx_entry_t *peer = find_entry_mut(rec, sub->ctx_id);
                if (peer) {
                    if (credit_innocent_drop) {
                        peer->innocent_drops = sat_inc_u32(peer->innocent_drops);
                    }
                    if (peer->role == PHX_CTX_ROLE_COMPOSITOR) {
                        out_class->compositor_innocent_count++;
                    }
                }
            }
        }
    }

    return PHX_CTX_REC_OK;
}

uint32_t phx_ctx_recovery_tick(phx_ctx_recovery_t *rec, uint64_t now_ns)
{
    if (!rec) return 0u;
    uint32_t unbanned = 0u;
    for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        phx_ctx_entry_t *e = &rec->entries[i];
        if (e->state == PHX_CTX_STATE_FREE) continue;
        if (maybe_unban_entry(rec, e, now_ns)) {
            unbanned++;
        } else if (e->state == PHX_CTX_STATE_WARNED) {
            refresh_entry_windows(rec, e, now_ns);
            if (e->window_hangs == 0u && e->window_page_faults == 0u) {
                e->state = PHX_CTX_STATE_HEALTHY;
            }
        }
    }
    return unbanned;
}

phx_ctx_rec_status_t phx_ctx_recovery_clear_fail_closed(phx_ctx_recovery_t *rec)
{
    if (!rec) return PHX_CTX_REC_ERR_INVALID;
    rec->fail_closed = false;
    rec->gfxoff_forced_off = false;
    rec->native_optin_forced_off = false;
    rec->storm_head = 0u;
    rec->storm_count = 0u;
    rec->stats.fail_closed_active = false;
    rec->stats.gfxoff_forced_off = false;
    rec->stats.native_optin_forced_off = false;
    return PHX_CTX_REC_OK;
}

phx_ctx_rec_status_t phx_ctx_recovery_get_entry(const phx_ctx_recovery_t *rec,
                                                uint32_t ctx_id,
                                                phx_ctx_entry_t *out_entry)
{
    if (!rec || !out_entry || ctx_id == 0u) return PHX_CTX_REC_ERR_INVALID;
    const phx_ctx_entry_t *e = find_entry_const(rec, ctx_id);
    if (!e) return PHX_CTX_REC_ERR_NOTFOUND;
    *out_entry = *e;
    return PHX_CTX_REC_OK;
}

phx_ctx_rec_status_t phx_ctx_recovery_get_stats(const phx_ctx_recovery_t *rec,
                                                phx_ctx_recovery_stats_t *out_stats)
{
    if (!rec || !out_stats) return PHX_CTX_REC_ERR_INVALID;
    *out_stats = rec->stats;
    return PHX_CTX_REC_OK;
}

const char *phx_ctx_role_name(phx_ctx_role_t role)
{
    switch (role) {
    case PHX_CTX_ROLE_APP:           return "app";
    case PHX_CTX_ROLE_COMPUTE_MEDIA: return "compute_media";
    case PHX_CTX_ROLE_SYSTEM:        return "system";
    case PHX_CTX_ROLE_COMPOSITOR:    return "compositor";
    }
    return "unknown";
}

const char *phx_recovery_action_name(phx_recovery_action_t action)
{
    switch (action) {
    case PHX_RECOVERY_NONE:        return "none";
    case PHX_RECOVERY_QUEUE_RESET: return "queue_reset";
    case PHX_RECOVERY_SOFT_RESET:  return "soft_reset";
    case PHX_RECOVERY_CTX_BAN:     return "ctx_ban";
    case PHX_RECOVERY_FAIL_CLOSED: return "fail_closed";
    }
    return "unknown";
}

const char *phx_submit_verdict_name(phx_submit_verdict_t verdict)
{
    switch (verdict) {
    case PHX_SUBMIT_ALLOW:              return "allow";
    case PHX_SUBMIT_REJECT_BANNED:      return "reject_banned";
    case PHX_SUBMIT_REJECT_FAIL_CLOSED: return "reject_fail_closed";
    case PHX_SUBMIT_ALLOW_DEGRADED:     return "allow_degraded";
    }
    return "unknown";
}

const char *phx_ctx_state_name(phx_ctx_state_t state)
{
    switch (state) {
    case PHX_CTX_STATE_FREE:    return "free";
    case PHX_CTX_STATE_HEALTHY: return "healthy";
    case PHX_CTX_STATE_WARNED:  return "warned";
    case PHX_CTX_STATE_BANNED:  return "banned";
    }
    return "unknown";
}
