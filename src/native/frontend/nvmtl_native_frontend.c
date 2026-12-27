/*
 * NullArc - Item 338 (stage 3I) native Metal frontend adapter implementation.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Pure C11 glue between the real strict Objective-C captures (2I compute / 2L
 * render) and the stage 3H native integration ABI. See nvmtl_native_frontend.h.
 */
#include "nvmtl_native_frontend.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FE_DEFAULT_MAX_CMDBUFS 256u
#define FE_MAX_CMDBUFS_LIMIT   1024u
#define FE_MAX_QUEUE_SLOTS     64u
#define FE_MAX_PLAN_ACTIONS    256u
#define FE_MAX_NOTES           4096u
#define FE_NONE_INDEX          0xFFFFFFFFu

typedef enum {
    FE_RES_KIND_BUFFER = 1,
    FE_RES_KIND_TEXTURE = 2
} fe_res_kind_t;

typedef struct {
    uint8_t active;
    uint8_t token_valid;
    uint8_t reserved[2];
    uint32_t generation;
    uint32_t slot_index;
    uint64_t token;
    nvmtl_native_queue_kind kind;
    nvmtl_n3d_queue_handle_t q3d;
    nvmtl_native_frontend_queue_handle_t handle;
} fe_queue_slot_t;

typedef struct {
    uint8_t active;
    uint8_t handle_valid;
    uint8_t pending;
    uint8_t terminal;
    uint8_t ephemeral;
    uint8_t plan_action_queued;
    uint8_t plan_destroyed;
    uint8_t reserved[1];
    uint32_t generation;
    uint32_t slot_index;
    uint64_t objc_token;
    nvmtl_native_frontend_cmdbuf_handle_t handle;
    nvmtl_native_frontend_queue_handle_t fe_queue;
    nvmtl_n3d_queue_handle_t q3d;
    nvmtl_n3d_cmdbuf_handle_t cb3d;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_digest;
    nvmtl_n3d_plan_handle_t plan;
    nvmtl_native_queue_kind queue_kind;
    nvmtl_n3d_status_t terminal_status;
    nvmtl_n3d_cmdbuf_state_t state;
    nullarc_native_submission_state sync_state;
    nullarc_native_reason sync_reason;
    uint32_t timed_out_before_resolution;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t resource_count;
    nvmtl_n3d_resource_handle_t resources[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
} fe_cmdbuf_slot_t;

typedef struct {
    nvmtl_n3d_plan_handle_t plan;
    uint8_t claimed;
    uint8_t done;
} fe_plan_action_t;

typedef enum {
    FE_NOTE_TERMINAL = 1,
    FE_NOTE_SYNC = 2,
    FE_NOTE_RECLAIM = 3,
    FE_NOTE_QUEUE_PROGRESS = 4,
    FE_NOTE_3F = 5
} fe_note_kind_t;

typedef struct {
    uint8_t queued;
    uint8_t delivering;
    uint8_t kind;
    uint8_t reserved;
    union {
        nvmtl_native_frontend_terminal_event_t terminal;
        nullarc_native_completion_event sync;
        nullarc_native_res_reclaim_event reclaim;
        nullarc_native_queue_progress qp;
        nvmtl_native_completion_t f3;
    } u;
} fe_note_t;

struct nvmtl_native_frontend {
    uint32_t abi_version;
    uint32_t reserved;
    nullarc_native_integration *integ;
    pthread_mutex_t lock;
    uint8_t lock_ready;
    uint8_t destroying;
    uint8_t note_delivering;
    uint8_t reserved2[1];

    nvmtl_native_frontend_config_t user;
    nvmtl_native_queue_kind default_queue_kind;

    fe_queue_slot_t *queues;
    uint32_t queue_cap;
    fe_cmdbuf_slot_t *cmdbufs;
    uint32_t cmdbuf_cap;
    fe_plan_action_t *actions;
    uint32_t action_cap;
    fe_note_t *notes;
    uint32_t note_cap;
    uint32_t max_cmdbufs_used;

    void *terminal_listener_ctx;
    nvmtl_native_frontend_terminal_listener_fn terminal_listener;
    fe_cmdbuf_slot_t *committing;

    nvmtl_native_frontend_stats_t stats;
};

static _Thread_local int tls_fe_lock_depth;
static _Thread_local struct nvmtl_native_frontend *tls_fe_dispatch;

_Static_assert((int)NVMTL_NATIVE_FRONTEND_OK == 0, "frontend OK");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_INVALID == (int)NVMTL_N3D_ERR_INVALID,
               "invalid status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_NOMEM == (int)NVMTL_N3D_ERR_NOMEM,
               "nomem status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_BUSY == (int)NVMTL_N3D_ERR_BUSY,
               "busy status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_STATE == (int)NVMTL_N3D_ERR_STATE,
               "state status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_STALE == (int)NVMTL_N3D_ERR_STALE,
               "stale status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST == (int)NVMTL_N3D_ERR_DEVICE_LOST,
               "device lost status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_TRANSPORT == (int)NVMTL_N3D_ERR_TRANSPORT,
               "transport status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED == (int)NVMTL_N3D_ERR_UNSUPPORTED,
               "unsupported status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_TIMEOUT == (int)NVMTL_N3D_ERR_TIMEOUT,
               "timeout status parity");
_Static_assert((int)NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW == (int)NVMTL_N3D_ERR_OVERFLOW,
               "overflow status parity");

static int fe_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (err && err_len > 0u) {
        va_list ap;
        va_start(ap, fmt);
        (void)vsnprintf(err, err_len, fmt, ap);
        va_end(ap);
    }
    return (int)NVMTL_NATIVE_FRONTEND_ERR_REJECTED;
}

static void fe_lock(struct nvmtl_native_frontend *fe)
{
    int reentrant = (tls_fe_dispatch == fe);
    (void)pthread_mutex_lock(&fe->lock);
    if (reentrant) fe->stats.observer_reentry_calls++;
    tls_fe_lock_depth++;
}

static void fe_unlock(struct nvmtl_native_frontend *fe)
{
    if (tls_fe_lock_depth > 0) tls_fe_lock_depth--;
    (void)pthread_mutex_unlock(&fe->lock);
}

static uint32_t fe_gen_init(uint32_t gen)
{
    return gen ? gen : 1u;
}

static uint32_t fe_gen_bump(uint32_t gen)
{
    uint32_t next = fe_gen_init(gen) + 1u;
    return next ? next : 1u;
}

static nvmtl_native_frontend_handle_t fe_handle_make(uint32_t generation, uint32_t slot_index)
{
    if (generation == 0u || slot_index == UINT32_MAX) return NVMTL_NATIVE_FRONTEND_HANDLE_NONE;
    return ((uint64_t)generation << 32) | (uint64_t)(slot_index + 1u);
}

static nvmtl_native_frontend_queue_handle_t fe_queue_lookup_locked(
    struct nvmtl_native_frontend *fe, nvmtl_native_frontend_queue_handle_t handle,
    fe_queue_slot_t **out_slot)
{
    if (out_slot) *out_slot = NULL;
    if (!fe || !fe->queues || !nvmtl_native_frontend_handle_is_valid(handle)) return 0u;
    uint32_t gen = (uint32_t)(handle >> 32);
    uint32_t low = (uint32_t)(handle & 0xFFFFFFFFu);
    if (low == 0u) return 0u;
    uint32_t idx = low - 1u;
    if (idx >= fe->queue_cap) return 0u;
    fe_queue_slot_t *q = &fe->queues[idx];
    if (!q->active || q->handle != handle || q->generation != gen) return 0u;
    if (out_slot) *out_slot = q;
    return handle;
}

static fe_cmdbuf_slot_t *fe_cmdbuf_lookup_locked(
    struct nvmtl_native_frontend *fe, nvmtl_native_frontend_cmdbuf_handle_t handle)
{
    if (!fe || !fe->cmdbufs || !nvmtl_native_frontend_handle_is_valid(handle)) return NULL;
    uint32_t gen = (uint32_t)(handle >> 32);
    uint32_t low = (uint32_t)(handle & 0xFFFFFFFFu);
    if (low == 0u) return NULL;
    uint32_t idx = low - 1u;
    if (idx >= fe->cmdbuf_cap) return NULL;
    fe_cmdbuf_slot_t *e = &fe->cmdbufs[idx];
    if (!e->active || !e->handle_valid || e->handle != handle || e->generation != gen)
        return NULL;
    return e;
}

static fe_cmdbuf_slot_t *fe_cmdbuf_find_terminal_locked(
    struct nvmtl_native_frontend *fe, nvmtl_n3d_cmdbuf_handle_t cb3d,
    const nvmtl_n3d_submission_id_t *id)
{
    if (!fe || !fe->cmdbufs) return NULL;
    /* A synchronous terminal notification (transport refusal / 0-seq provider
     * rejection) happens while commit holds the adapter lock and has not yet
     * stored the returned submission id. */
    if (fe->committing && fe->committing->active && !fe->committing->terminal &&
        (id == NULL || id->seq == 0u || fe->committing->cb3d == cb3d))
        return fe->committing;
    if (id && id->queue_id != 0u && id->seq != 0u) {
        for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
            fe_cmdbuf_slot_t *e = &fe->cmdbufs[i];
            if (e->active && e->terminal && e->queue_id == id->queue_id &&
                e->seq == id->seq)
                return e;
        }
        for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
            fe_cmdbuf_slot_t *e = &fe->cmdbufs[i];
            if (e->active && e->queue_id == id->queue_id &&
                e->seq == id->seq)
                return e;
        }
    }
    if (cb3d != NVMTL_N3D_HANDLE_NONE) {
        for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
            fe_cmdbuf_slot_t *e = &fe->cmdbufs[i];
            if (e->active && e->cb3d == cb3d && (e->pending || !e->terminal)) return e;
        }
        for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
            fe_cmdbuf_slot_t *e = &fe->cmdbufs[i];
            if (e->active && e->cb3d == cb3d) return e;
        }
    }
    return NULL;
}

static void fe_cmdbuf_slot_free_locked(struct nvmtl_native_frontend *fe, fe_cmdbuf_slot_t *e)
{
    uint32_t next = fe_gen_bump(e->generation);
    memset(e, 0, sizeof(*e));
    e->generation = next;
    (void)fe;
}

static int fe_note_push_locked(struct nvmtl_native_frontend *fe, fe_note_kind_t kind)
{
    if (!fe->notes) return -1;
    for (uint32_t i = 0u; i < fe->note_cap; i++) {
        fe_note_t *n = &fe->notes[i];
        if (!n->queued && !n->delivering) {
            memset(n, 0, sizeof(*n));
            n->queued = 1u;
            n->kind = (uint8_t)kind;
            return (int)i;
        }
    }
    fe->stats.notes_overflow++;
    return -1;
}

static int fe_action_push_locked(struct nvmtl_native_frontend *fe, nvmtl_n3d_plan_handle_t plan)
{
    if (!fe->actions || plan == NVMTL_N3D_HANDLE_NONE) return -1;
    for (uint32_t i = 0u; i < fe->action_cap; i++) {
        if (!fe->actions[i].claimed && !fe->actions[i].done && fe->actions[i].plan == 0u) {
            fe->actions[i].plan = plan;
            return 0;
        }
    }
    fe->stats.plan_destroy_errors++;
    return -1;
}

/* ---- Internal integration observers (queue only; never invoke user code) ---- */

static void fe_obs_terminal(void *ctx, nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                            const nvmtl_n3d_submission_id_t *id,
                            nvmtl_native_queue_kind queue_kind,
                            nvmtl_n3d_status_t status)
{
    struct nvmtl_native_frontend *fe = (struct nvmtl_native_frontend *)ctx;
    if (!fe) return;
    fe_lock(fe);
    fe_cmdbuf_slot_t *e = fe_cmdbuf_find_terminal_locked(fe, cmdbuf, id);
    if (!e) {
        fe_unlock(fe);
        return;
    }
    if (e->terminal) {
        fe->stats.duplicate_terminal_events++;
        fe_unlock(fe);
        return;
    }
    e->terminal = 1u;
    e->pending = 0u;
    e->terminal_status = status;
    e->state = (status == NVMTL_N3D_OK) ? NVMTL_N3D_CMDBUF_STATE_COMPLETED
                                        : NVMTL_N3D_CMDBUF_STATE_ERROR;
    if (id) {
        if (id->queue_id != 0u) e->queue_id = id->queue_id;
        if (id->seq != 0u) e->seq = id->seq;
    }
    e->queue_kind = queue_kind;
    int ni = fe_note_push_locked(fe, FE_NOTE_TERMINAL);
    if (ni >= 0) {
        nvmtl_native_frontend_terminal_event_t *ev = &fe->notes[ni].u.terminal;
        ev->abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
        ev->struct_size = (uint32_t)sizeof(*ev);
        ev->cmdbuf = e->handle;
        ev->objc_token = e->objc_token;
        ev->queue = e->fe_queue;
        ev->queue_id = e->queue_id;
        ev->seq = e->seq;
        ev->backend_seqno = e->backend_seqno;
        ev->plan_digest = e->plan_digest;
        ev->plan = e->plan;
        ev->queue_kind = queue_kind;
        ev->status = status;
        ev->sync_state = e->sync_state;
        ev->sync_reason = e->sync_reason;
        ev->timed_out_before_resolution = e->timed_out_before_resolution;
        ev->pass_count = e->pass_count;
        ev->op_count = e->op_count;
        ev->compute_passes = e->compute_passes;
        ev->render_passes = e->render_passes;
        ev->resource_count = e->resource_count;
        for (uint32_t i = 0u; i < e->resource_count &&
                                 i < NVMTL_NATIVE_FRONTEND_MAX_RESOURCES; i++)
            ev->resources[i] = e->resources[i];
    }
    fe->stats.terminal_events++;
    if (e->plan != NVMTL_N3D_HANDLE_NONE && !e->plan_action_queued) {
        e->plan_action_queued = 1u;
        (void)fe_action_push_locked(fe, e->plan);
    }
    fe_unlock(fe);
}

static void fe_obs_sync(void *ctx, const nullarc_native_completion_event *event)
{
    struct nvmtl_native_frontend *fe = (struct nvmtl_native_frontend *)ctx;
    if (!fe || !event) return;
    fe_lock(fe);
    if (fe->cmdbufs) {
        for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
            fe_cmdbuf_slot_t *e = &fe->cmdbufs[i];
            if (!e->active) continue;
            int match = (e->queue_id == event->queue_id && e->seq == event->seq);
            if (fe->committing && e == fe->committing && !e->terminal) match = 1;
            if (match) {
                e->sync_state = event->state;
                e->sync_reason = event->reason;
                e->timed_out_before_resolution = event->timed_out_before_resolution ? 1u : 0u;
                if (event->backend_seqno != 0u) e->backend_seqno = event->backend_seqno;
            }
        }
    }
    int ni = fe_note_push_locked(fe, FE_NOTE_SYNC);
    if (ni >= 0) fe->notes[ni].u.sync = *event;
    fe_unlock(fe);
}

static void fe_obs_reclaim(void *ctx, const nullarc_native_res_reclaim_event *event)
{
    struct nvmtl_native_frontend *fe = (struct nvmtl_native_frontend *)ctx;
    if (!fe || !event) return;
    fe_lock(fe);
    int ni = fe_note_push_locked(fe, FE_NOTE_RECLAIM);
    if (ni >= 0) fe->notes[ni].u.reclaim = *event;
    fe_unlock(fe);
}

static void fe_obs_qp(void *ctx, const nullarc_native_queue_progress *progress)
{
    struct nvmtl_native_frontend *fe = (struct nvmtl_native_frontend *)ctx;
    if (!fe || !progress) return;
    fe_lock(fe);
    int ni = fe_note_push_locked(fe, FE_NOTE_QUEUE_PROGRESS);
    if (ni >= 0) fe->notes[ni].u.qp = *progress;
    fe_unlock(fe);
}

static void fe_obs_3f(void *ctx, const nvmtl_native_completion_t *completion)
{
    struct nvmtl_native_frontend *fe = (struct nvmtl_native_frontend *)ctx;
    if (!fe || !completion) return;
    fe_lock(fe);
    int ni = fe_note_push_locked(fe, FE_NOTE_3F);
    if (ni >= 0) fe->notes[ni].u.f3 = *completion;
    fe_unlock(fe);
}

/* ---- Notification drain (always outside adapter locks) ---- */

static void fe_dispatch_note(struct nvmtl_native_frontend *fe, const fe_note_t *n)
{
    if (tls_fe_lock_depth != 0) fe->stats.notifications_while_locked++;
    struct nvmtl_native_frontend *prev = tls_fe_dispatch;
    tls_fe_dispatch = fe;
    switch ((fe_note_kind_t)n->kind) {
    case FE_NOTE_TERMINAL:
        if (fe->user.on_terminal) fe->user.on_terminal(fe->user.observer_ctx, &n->u.terminal);
        if (fe->terminal_listener) fe->terminal_listener(fe->terminal_listener_ctx, &n->u.terminal);
        break;
    case FE_NOTE_SYNC:
        if (fe->user.on_sync_completion)
            fe->user.on_sync_completion(fe->user.observer_ctx, &n->u.sync);
        break;
    case FE_NOTE_RECLAIM:
        if (fe->user.on_resource_reclaimed)
            fe->user.on_resource_reclaimed(fe->user.observer_ctx, &n->u.reclaim);
        break;
    case FE_NOTE_QUEUE_PROGRESS:
        if (fe->user.on_queue_progress)
            fe->user.on_queue_progress(fe->user.observer_ctx, &n->u.qp);
        break;
    case FE_NOTE_3F:
        if (fe->user.on_3f_completion)
            fe->user.on_3f_completion(fe->user.observer_ctx, &n->u.f3);
        break;
    default:
        break;
    }
    tls_fe_dispatch = prev;
}

static void fe_drain(struct nvmtl_native_frontend *fe)
{
    if (!fe) return;
    for (;;) {
        nvmtl_n3d_plan_handle_t action_plan = NVMTL_N3D_HANDLE_NONE;
        fe_lock(fe);
        if (fe->actions) {
            for (uint32_t i = 0u; i < fe->action_cap; i++) {
                fe_plan_action_t *a = &fe->actions[i];
                if (!a->claimed && !a->done && a->plan != NVMTL_N3D_HANDLE_NONE) {
                    a->claimed = 1u;
                    action_plan = a->plan;
                    break;
                }
            }
        }
        fe_unlock(fe);
        if (action_plan != NVMTL_N3D_HANDLE_NONE) {
            int rc = (fe->integ && !fe->destroying)
                         ? nullarc_native_integration_plan_destroy(fe->integ, action_plan)
                         : (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
            fe_lock(fe);
            fe->stats.plan_destroys++;
            if (rc != NULLARC_NATIVE_INTEG_OK) fe->stats.plan_destroy_errors++;
            if (fe->actions) {
                for (uint32_t i = 0u; i < fe->action_cap; i++) {
                    if (fe->actions[i].plan == action_plan && fe->actions[i].claimed) {
                        fe->actions[i].done = 1u;
                        break;
                    }
                }
            }
            if (fe->cmdbufs) {
                for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
                    fe_cmdbuf_slot_t *e = &fe->cmdbufs[i];
                    if (e->active && e->plan == action_plan) {
                        e->plan_destroyed = 1u;
                        if (e->terminal && !e->handle_valid) {
                            /* Reclaim the internal terminal-only slot. */
                            fe_cmdbuf_slot_free_locked(fe, e);
                        }
                    }
                }
            }
            fe_unlock(fe);
            continue;
        }

        fe_note_t note_copy;
        int have_note = 0;
        fe_lock(fe);
        if (!fe->note_delivering && fe->notes) {
            for (uint32_t i = 0u; i < fe->note_cap; i++) {
                fe_note_t *n = &fe->notes[i];
                if (n->queued && !n->delivering) {
                    note_copy = *n;
                    n->queued = 0u;
                    n->delivering = 1u;
                    fe->note_delivering = 1u;
                    have_note = 1;
                    break;
                }
            }
        }
        fe_unlock(fe);
        if (!have_note) break;
        fe_dispatch_note(fe, &note_copy);
        fe_lock(fe);
        fe->note_delivering = 0u;
        fe->stats.notifications_dispatched++;
        if (fe->notes) {
            for (uint32_t i = 0u; i < fe->note_cap; i++) {
                if (!fe->notes[i].queued && fe->notes[i].delivering) {
                    memset(&fe->notes[i], 0, sizeof(fe->notes[i]));
                    break;
                }
            }
        }
        fe_unlock(fe);
    }
}

/* ---- Status mapping ---- */

const char *nvmtl_native_frontend_status_str(nvmtl_native_frontend_status_t status)
{
    switch (status) {
    case NVMTL_NATIVE_FRONTEND_OK: return "OK";
    case NVMTL_NATIVE_FRONTEND_ERR_INVALID: return "INVALID";
    case NVMTL_NATIVE_FRONTEND_ERR_NOMEM: return "NOMEM";
    case NVMTL_NATIVE_FRONTEND_ERR_BUSY: return "BUSY";
    case NVMTL_NATIVE_FRONTEND_ERR_STATE: return "STATE";
    case NVMTL_NATIVE_FRONTEND_ERR_STALE: return "STALE";
    case NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST: return "DEVICE_LOST";
    case NVMTL_NATIVE_FRONTEND_ERR_TRANSPORT: return "TRANSPORT";
    case NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED: return "UNSUPPORTED";
    case NVMTL_NATIVE_FRONTEND_ERR_TIMEOUT: return "TIMEOUT";
    case NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW: return "OVERFLOW";
    case NVMTL_NATIVE_FRONTEND_ERR_REJECTED: return "REJECTED";
    case NVMTL_NATIVE_FRONTEND_ERR_MISSING_BACKEND: return "MISSING_BACKEND";
    case NVMTL_NATIVE_FRONTEND_ERR_REENTRANT: return "REENTRANT";
    case NVMTL_NATIVE_FRONTEND_ERR_CAPACITY: return "CAPACITY";
    default: return "UNKNOWN";
    }
}

nvmtl_native_frontend_status_t nvmtl_native_frontend_status_from_n3d(nvmtl_n3d_status_t status)
{
    switch (status) {
    case NVMTL_N3D_OK: return NVMTL_NATIVE_FRONTEND_OK;
    case NVMTL_N3D_ERR_INVALID: return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    case NVMTL_N3D_ERR_NOMEM: return NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
    case NVMTL_N3D_ERR_BUSY: return NVMTL_NATIVE_FRONTEND_ERR_BUSY;
    case NVMTL_N3D_ERR_STATE: return NVMTL_NATIVE_FRONTEND_ERR_STATE;
    case NVMTL_N3D_ERR_STALE: return NVMTL_NATIVE_FRONTEND_ERR_STALE;
    case NVMTL_N3D_ERR_DEVICE_LOST: return NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST;
    case NVMTL_N3D_ERR_TRANSPORT: return NVMTL_NATIVE_FRONTEND_ERR_TRANSPORT;
    case NVMTL_N3D_ERR_UNSUPPORTED: return NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED;
    case NVMTL_N3D_ERR_TIMEOUT: return NVMTL_NATIVE_FRONTEND_ERR_TIMEOUT;
    case NVMTL_N3D_ERR_OVERFLOW: return NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW;
    default: return (status < 0) ? NVMTL_NATIVE_FRONTEND_ERR_REJECTED
                                : NVMTL_NATIVE_FRONTEND_ERR_STATE;
    }
}

nvmtl_n3d_status_t nvmtl_native_frontend_status_to_n3d(nvmtl_native_frontend_status_t status)
{
    switch (status) {
    case NVMTL_NATIVE_FRONTEND_OK: return NVMTL_N3D_OK;
    case NVMTL_NATIVE_FRONTEND_ERR_INVALID: return NVMTL_N3D_ERR_INVALID;
    case NVMTL_NATIVE_FRONTEND_ERR_NOMEM: return NVMTL_N3D_ERR_NOMEM;
    case NVMTL_NATIVE_FRONTEND_ERR_BUSY: return NVMTL_N3D_ERR_BUSY;
    case NVMTL_NATIVE_FRONTEND_ERR_STATE: return NVMTL_N3D_ERR_STATE;
    case NVMTL_NATIVE_FRONTEND_ERR_STALE: return NVMTL_N3D_ERR_STALE;
    case NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST: return NVMTL_N3D_ERR_DEVICE_LOST;
    case NVMTL_NATIVE_FRONTEND_ERR_TRANSPORT: return NVMTL_N3D_ERR_TRANSPORT;
    case NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED: return NVMTL_N3D_ERR_UNSUPPORTED;
    case NVMTL_NATIVE_FRONTEND_ERR_TIMEOUT: return NVMTL_N3D_ERR_TIMEOUT;
    case NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW: return NVMTL_N3D_ERR_OVERFLOW;
    case NVMTL_NATIVE_FRONTEND_ERR_REJECTED: return NVMTL_N3D_ERR_TRANSPORT;
    case NVMTL_NATIVE_FRONTEND_ERR_MISSING_BACKEND: return NVMTL_N3D_ERR_UNSUPPORTED;
    case NVMTL_NATIVE_FRONTEND_ERR_REENTRANT: return NVMTL_N3D_ERR_TRANSPORT;
    case NVMTL_NATIVE_FRONTEND_ERR_CAPACITY: return NVMTL_N3D_ERR_OVERFLOW;
    default: return NVMTL_N3D_ERR_INVALID;
    }
}

static nvmtl_native_frontend_status_t fe_map_rc(int rc)
{
    switch (rc) {
    case 0: return NVMTL_NATIVE_FRONTEND_OK;
    case (int)NVMTL_N3D_ERR_INVALID: return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    case (int)NVMTL_N3D_ERR_NOMEM: return NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
    case (int)NVMTL_N3D_ERR_BUSY: return NVMTL_NATIVE_FRONTEND_ERR_BUSY;
    case (int)NVMTL_N3D_ERR_STATE: return NVMTL_NATIVE_FRONTEND_ERR_STATE;
    case (int)NVMTL_N3D_ERR_STALE: return NVMTL_NATIVE_FRONTEND_ERR_STALE;
    case (int)NVMTL_N3D_ERR_DEVICE_LOST: return NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST;
    case (int)NVMTL_N3D_ERR_TRANSPORT: return NVMTL_NATIVE_FRONTEND_ERR_TRANSPORT;
    case (int)NVMTL_N3D_ERR_UNSUPPORTED: return NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED;
    case (int)NVMTL_N3D_ERR_TIMEOUT: return NVMTL_NATIVE_FRONTEND_ERR_TIMEOUT;
    case (int)NVMTL_N3D_ERR_OVERFLOW: return NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW;
    case (int)NULLARC_NATIVE_INTEG_ERR_ARG: return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    case (int)NULLARC_NATIVE_INTEG_ERR_STATE: return NVMTL_NATIVE_FRONTEND_ERR_STATE;
    case (int)NULLARC_NATIVE_INTEG_ERR_NOMEM: return NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
    case (int)NULLARC_NATIVE_INTEG_ERR_BUSY: return NVMTL_NATIVE_FRONTEND_ERR_BUSY;
    case (int)NULLARC_NATIVE_INTEG_ERR_CAPACITY: return NVMTL_NATIVE_FRONTEND_ERR_CAPACITY;
    case (int)NULLARC_NATIVE_INTEG_ERR_REENTRANT: return NVMTL_NATIVE_FRONTEND_ERR_REENTRANT;
    case (int)NULLARC_NATIVE_INTEG_ERR_FATAL: return NVMTL_NATIVE_FRONTEND_ERR_REJECTED;
    case (int)NULLARC_NATIVE_INTEG_ERR_STALE: return NVMTL_NATIVE_FRONTEND_ERR_STALE;
    default:
        return (rc < 0) ? NVMTL_NATIVE_FRONTEND_ERR_REJECTED : NVMTL_NATIVE_FRONTEND_ERR_STATE;
    }
}

nvmtl_native_frontend_status_t
nvmtl_native_frontend_status_from_capture(uint32_t source_kind, int capture_status)
{
    if (capture_status == 0) return NVMTL_NATIVE_FRONTEND_OK;
    if (source_kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
        switch (capture_status) {
        case NVMTL_AIR_COMPUTE_ERR_ARG: return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
        case NVMTL_AIR_COMPUTE_ERR_NOMEM: return NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
        case NVMTL_AIR_COMPUTE_ERR_PIPELINE:
        case NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE:
        case NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP:
            return NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED;
        case NVMTL_AIR_COMPUTE_ERR_RESOURCE:
        case NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME:
        case NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME:
            return NVMTL_NATIVE_FRONTEND_ERR_STALE;
        case NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIMIT:
        case NVMTL_AIR_COMPUTE_ERR_DISPATCH_LIMIT:
        case NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL:
            return NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW;
        case NVMTL_AIR_COMPUTE_ERR_CAPTURE_EMPTY:
        case NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID:
            return NVMTL_NATIVE_FRONTEND_ERR_STATE;
        default:
            return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
        }
    }
    if (source_kind == NVMTL_NATIVE_PLAN_PASS_RENDER) {
        switch (capture_status) {
        case NVMTL_AIR_RENDER_ERR_ARG: return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
        case NVMTL_AIR_RENDER_ERR_NOMEM: return NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
        case NVMTL_AIR_RENDER_ERR_PIPELINE:
        case NVMTL_AIR_RENDER_ERR_NO_PIPELINE:
        case NVMTL_AIR_RENDER_ERR_PIPELINE_STAGE:
        case NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE:
        case NVMTL_AIR_RENDER_ERR_DRAW_PREP:
            return NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED;
        case NVMTL_AIR_RENDER_ERR_RESOURCE:
        case NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME:
        case NVMTL_AIR_RENDER_ERR_BIND_LIFETIME:
            return NVMTL_NATIVE_FRONTEND_ERR_STALE;
        case NVMTL_AIR_RENDER_ERR_RESOURCE_LIMIT:
        case NVMTL_AIR_RENDER_ERR_DRAW_LIMIT:
        case NVMTL_AIR_RENDER_ERR_CAPTURE_FULL:
            return NVMTL_NATIVE_FRONTEND_ERR_OVERFLOW;
        case NVMTL_AIR_RENDER_ERR_PASS_INVALID:
        case NVMTL_AIR_RENDER_ERR_PASS_STATE:
        case NVMTL_AIR_RENDER_ERR_ORDER:
        case NVMTL_AIR_RENDER_ERR_ENDED:
        case NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY:
        case NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID:
            return NVMTL_NATIVE_FRONTEND_ERR_STATE;
        default:
            return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
        }
    }
    return NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

/* ---- Capture resource extraction ---- */

typedef struct {
    uint64_t capture_id;
    uint32_t kind; /* fe_res_kind_t */
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t pixel_format;
    nvmtl_n3d_resource_handle_t wire;
    uint8_t created;
    uint8_t adapter_released;
    uint8_t reserved[2];
} fe_res_req_t;

typedef struct {
    uint64_t ids[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
    nvmtl_n3d_resource_handle_t wires[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
    uint32_t count;
} fe_source_map_t;

static int fe_res_add(fe_res_req_t *reqs, uint32_t *req_n, fe_source_map_t *maps,
                      uint32_t source_index, uint64_t id, uint32_t kind, uint64_t size,
                      uint32_t width, uint32_t height, uint32_t pitch, uint32_t pixel_format,
                      char *err, size_t err_len)
{
    if (id == 0u || size == 0u) {
        return fe_err(err, err_len, "capture resource id/size is invalid");
    }
    for (uint32_t i = 0u; i < *req_n; i++) {
        fe_res_req_t *r = &reqs[i];
        if (r->capture_id != id) continue;
        if (r->kind != kind || r->size != size || r->width != width ||
            r->height != height || r->pitch != pitch || r->pixel_format != pixel_format) {
            return fe_err(err, err_len,
                          "capture resource id 0x%llx has conflicting kind/extent",
                          (unsigned long long)id);
        }
        fe_source_map_t *m = &maps[source_index];
        for (uint32_t j = 0u; j < m->count; j++) if (m->ids[j] == id) return 0;
        if (m->count >= NVMTL_NATIVE_FRONTEND_MAX_RESOURCES)
            return (int)NVMTL_NATIVE_FRONTEND_ERR_CAPACITY;
        m->ids[m->count++] = id;
        return 0;
    }
    if (*req_n >= NVMTL_NATIVE_FRONTEND_MAX_RESOURCES)
        return (int)NVMTL_NATIVE_FRONTEND_ERR_CAPACITY;
    fe_res_req_t *r = &reqs[(*req_n)++];
    memset(r, 0, sizeof(*r));
    r->capture_id = id;
    r->kind = kind;
    r->size = size;
    r->width = width;
    r->height = height;
    r->pitch = pitch;
    r->pixel_format = pixel_format;
    fe_source_map_t *m = &maps[source_index];
    if (m->count >= NVMTL_NATIVE_FRONTEND_MAX_RESOURCES)
        return (int)NVMTL_NATIVE_FRONTEND_ERR_CAPACITY;
    m->ids[m->count++] = id;
    return 0;
}

static int fe_collect_compute(const nvmtl_air_compute_capture_t *cap,
                              fe_res_req_t *reqs, uint32_t *req_n,
                              fe_source_map_t *maps, uint32_t source_index,
                              char *err, size_t err_len)
{
    char cerr[256];
    cerr[0] = 0;
    int crc = nvmtl_air_compute_capture_validate(cap, cerr, sizeof cerr);
    if (crc != NVMTL_AIR_COMPUTE_OK) {
        char e[320];
        (void)snprintf(e, sizeof e, "compute capture validation failed (%s): %s",
                       nvmtl_air_compute_status_str(crc), cerr[0] ? cerr : "invalid");
        fe_err(err, err_len, "%s", e);
        return (int)nvmtl_native_frontend_status_from_capture(NVMTL_NATIVE_PLAN_PASS_COMPUTE,
                                                              crc);
    }
    uint32_t n = nvmtl_air_compute_capture_dispatch_count(cap);
    if (n == 0u) return fe_err(err, err_len, "compute capture has no dispatches");
    for (uint32_t i = 0u; i < n; i++) {
        nvmtl_air_compute_dispatch_record_t rec;
        memset(&rec, 0, sizeof rec);
        int rrc = nvmtl_air_compute_capture_dispatch_record(cap, i, &rec);
        if (rrc != NVMTL_AIR_COMPUTE_OK)
            return (int)nvmtl_native_frontend_status_from_capture(NVMTL_NATIVE_PLAN_PASS_COMPUTE,
                                                                  rrc);
        if (rec.buffer_count == 0u)
            return fe_err(err, err_len, "compute dispatch %u has no buffers", i);
        for (uint32_t b = 0u; b < rec.buffer_count; b++) {
            int rc = fe_res_add(reqs, req_n, maps, source_index,
                                rec.buffer_resource_id[b], FE_RES_KIND_BUFFER,
                                rec.buffer_length[b], 0u, 0u, 0u, 0u, err, err_len);
            if (rc != 0) return rc;
        }
    }
    return 0;
}

static int fe_collect_render(const nvmtl_air_render_capture_t *cap,
                             fe_res_req_t *reqs, uint32_t *req_n,
                             fe_source_map_t *maps, uint32_t source_index,
                             char *err, size_t err_len)
{
    char cerr[256];
    cerr[0] = 0;
    int crc = nvmtl_air_render_capture_validate(cap, cerr, sizeof cerr);
    if (crc != NVMTL_AIR_RENDER_OK) {
        char e[320];
        (void)snprintf(e, sizeof e, "render capture validation failed (%s): %s",
                       nvmtl_air_render_status_str(crc), cerr[0] ? cerr : "invalid");
        fe_err(err, err_len, "%s", e);
        return (int)nvmtl_native_frontend_status_from_capture(NVMTL_NATIVE_PLAN_PASS_RENDER, crc);
    }
    uint32_t n = nvmtl_air_render_capture_draw_count(cap);
    if (n == 0u) return fe_err(err, err_len, "render capture has no draws");
    uint64_t target_id = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        nvmtl_air_render_draw_record_t rec;
        memset(&rec, 0, sizeof rec);
        int rrc = nvmtl_air_render_capture_draw_record(cap, i, &rec);
        if (rrc != NVMTL_AIR_RENDER_OK)
            return (int)nvmtl_native_frontend_status_from_capture(NVMTL_NATIVE_PLAN_PASS_RENDER,
                                                                  rrc);
        if (i > 0u && rec.target_resource_id != target_id)
            return fe_err(err, err_len, "render capture has multiple target resources");
        target_id = rec.target_resource_id;
        uint64_t row_bytes = (uint64_t)rec.target_width * 4ull;
        uint64_t canonical_pitch = (row_bytes + 255ull) & ~255ull;
        uint64_t expected_total = canonical_pitch * (uint64_t)rec.target_height;
        if (expected_total == 0u || expected_total < rec.target_length)
            return fe_err(err, err_len,
                          "render target 3E extent is shorter than the capture extent");
        int rc = fe_res_add(reqs, req_n, maps, source_index,
                            rec.target_resource_id, FE_RES_KIND_TEXTURE,
                            rec.target_length, rec.target_width, rec.target_height,
                            rec.target_pitch, rec.target_format, err, err_len);
        if (rc != 0) return rc;
        if (rec.vertex_buffer_count > 0u) {
            if (rec.vertex_buffer_count != 1u)
                return fe_err(err, err_len, "render capture has multiple vertex buffers");
            rc = fe_res_add(reqs, req_n, maps, source_index,
                            rec.vertex_resource_id, FE_RES_KIND_BUFFER,
                            rec.vertex_length, 0u, 0u, 0u, 0u, err, err_len);
            if (rc != 0) return rc;
        }
        for (uint32_t f = 0u; f < rec.fragment_buffer_count; f++) {
            if (f >= NVMTL_AIR_NVSC_MAX_BUFFERS)
                return fe_err(err, err_len, "render fragment buffer index out of range");
            rc = fe_res_add(reqs, req_n, maps, source_index,
                            rec.fragment_resource_id[f], FE_RES_KIND_BUFFER,
                            rec.fragment_length[f], 0u, 0u, 0u, 0u, err, err_len);
            if (rc != 0) return rc;
        }
    }
    return 0;
}

static uint32_t fe_tex_format_from_capture(uint32_t capture_fmt)
{
    switch (capture_fmt) {
    case NVMTL_AIR_RENDER_FMT_BGRA8_UNORM:
    case NVMTL_AIR_RENDER_FMT_BGRA8_SRGB:
        return NULLARC_NATIVE_RES_FMT_BGRA8_UNORM;
    case NVMTL_AIR_RENDER_FMT_RGBA8_UNORM:
    case NVMTL_AIR_RENDER_FMT_RGBA8_SRGB:
        return NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    default:
        return 0u;
    }
}

static fe_res_req_t *fe_find_req(fe_res_req_t *reqs, uint32_t req_n, uint64_t capture_id)
{
    for (uint32_t i = 0u; i < req_n; i++)
        if (reqs[i].capture_id == capture_id) return &reqs[i];
    return NULL;
}

static int fe_release_created_locked(struct nvmtl_native_frontend *fe, fe_res_req_t *reqs,
                                     uint32_t req_n)
{
    int first_err = (int)NVMTL_NATIVE_FRONTEND_OK;
    for (uint32_t i = 0u; i < req_n; i++) {
        fe_res_req_t *r = &reqs[i];
        if (!r->created || r->adapter_released) continue;
        int rc = nullarc_native_integration_resource_release(fe->integ, r->wire);
        r->adapter_released = 1u;
        if (rc != NULLARC_NATIVE_INTEG_OK) {
            fe->stats.resource_release_errors++;
            if (first_err == (int)NVMTL_NATIVE_FRONTEND_OK) first_err = (int)fe_map_rc(rc);
        }
    }
    return first_err;
}

static int fe_create_resources_locked(struct nvmtl_native_frontend *fe, fe_res_req_t *reqs,
                                      uint32_t req_n, char *err, size_t err_len)
{
    for (uint32_t i = 0u; i < req_n; i++) {
        fe_res_req_t *r = &reqs[i];
        nvmtl_n3d_resource_handle_t wire = NVMTL_N3D_HANDLE_NONE;
        int rc;
        if (r->kind == FE_RES_KIND_BUFFER) {
            rc = nullarc_native_integration_buffer_create(fe->integ, r->size, 0u, 0u, &wire);
        } else {
            uint32_t fmt = fe_tex_format_from_capture(r->pixel_format);
            if (fmt == 0u) {
                rc = (int)NVMTL_NATIVE_FRONTEND_ERR_UNSUPPORTED;
                fe_err(err, err_len, "render target pixel format %u is not mapped by 3E",
                       r->pixel_format);
            } else {
                nullarc_native_res_texture_desc td;
                memset(&td, 0, sizeof td);
                td.width = r->width;
                td.height = r->height;
                td.pixel_format = fmt;
                rc = nullarc_native_integration_texture_create(fe->integ, &td, &wire);
            }
        }
        if (rc != NULLARC_NATIVE_INTEG_OK) {
            if (err && err_len && !err[0])
                (void)snprintf(err, err_len, "3E resource create failed (%d)", rc);
            (void)fe_release_created_locked(fe, reqs, i);
            return (int)fe_map_rc(rc);
        }
        if (!nvmtl_n3d_resource_handle_is_valid(wire)) {
            fe_err(err, err_len, "3E returned an invalid wire resource handle");
            (void)fe_release_created_locked(fe, reqs, i);
            return (int)NVMTL_NATIVE_FRONTEND_ERR_STATE;
        }
        r->wire = wire;
        r->created = 1u;
        fe->stats.resources_created++;
    }
    return 0;
}

/* ---- Lifecycle ---- */

void nvmtl_native_frontend_config_init(nvmtl_native_frontend_config_t *config)
{
    if (!config) return;
    memset(config, 0, sizeof(*config));
    config->abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
    config->struct_size = (uint32_t)sizeof(*config);
}

int nvmtl_native_frontend_create(const nvmtl_native_frontend_config_t *config,
                                 struct nvmtl_native_frontend **out,
                                 char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (out) *out = NULL;
    if (!out || !config) return fe_err(err, err_len, "frontend_create: null argument");
    if (config->abi_version != NVMTL_NATIVE_FRONTEND_ABI_VERSION ||
        config->struct_size != (uint32_t)sizeof(*config) ||
        config->reserved[0] != 0u || config->reserved[1] != 0u ||
        config->reserved[2] != 0u || config->reserved[3] != 0u)
        return fe_err(err, err_len, "frontend_create: invalid config ABI");
    if (!config->device || !config->transport_submit) {
        fe_err(err, err_len,
               "frontend_create: missing backend (device and injected transport hook are required)");
        return (int)NVMTL_NATIVE_FRONTEND_ERR_MISSING_BACKEND;
    }
    uint32_t cmdbuf_cap = config->max_cmdbufs ? config->max_cmdbufs : FE_DEFAULT_MAX_CMDBUFS;
    if (cmdbuf_cap == 0u || cmdbuf_cap > FE_MAX_CMDBUFS_LIMIT)
        return fe_err(err, err_len, "frontend_create: max_cmdbufs out of range");

    struct nvmtl_native_frontend *fe =
        (struct nvmtl_native_frontend *)calloc(1u, sizeof(*fe));
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
    fe->abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
    fe->user = *config;
    fe->default_queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    fe->queue_cap = FE_MAX_QUEUE_SLOTS;
    fe->cmdbuf_cap = cmdbuf_cap;
    fe->action_cap = FE_MAX_PLAN_ACTIONS;
    fe->note_cap = FE_MAX_NOTES;
    fe->queues = (fe_queue_slot_t *)calloc(fe->queue_cap, sizeof(*fe->queues));
    fe->cmdbufs = (fe_cmdbuf_slot_t *)calloc(fe->cmdbuf_cap, sizeof(*fe->cmdbufs));
    fe->actions = (fe_plan_action_t *)calloc(fe->action_cap, sizeof(*fe->actions));
    fe->notes = (fe_note_t *)calloc(fe->note_cap, sizeof(*fe->notes));
    pthread_mutexattr_t mattr;
    if (pthread_mutexattr_init(&mattr) != 0) {
        free(fe->queues); free(fe->cmdbufs); free(fe->actions); free(fe->notes); free(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STATE;
    }
    (void)pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
    int lrc = pthread_mutex_init(&fe->lock, &mattr);
    (void)pthread_mutexattr_destroy(&mattr);
    if (lrc != 0 || !fe->queues || !fe->cmdbufs || !fe->actions || !fe->notes) {
        if (lrc == 0) (void)pthread_mutex_destroy(&fe->lock);
        free(fe->queues); free(fe->cmdbufs); free(fe->actions); free(fe->notes); free(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
    }
    fe->lock_ready = 1u;

    nullarc_native_integration_config_t icfg;
    nullarc_native_integration_config_init(&icfg, config->device);
    icfg.max_resources = config->max_resources;
    icfg.max_leases = config->max_leases;
    icfg.max_usage_entries = config->max_usage_entries;
    icfg.max_resource_queues = config->max_resource_queues;
    icfg.max_plans = config->max_plans;
    icfg.max_queues = config->max_queues;
    icfg.max_sync_submissions = config->max_sync_submissions;
    icfg.max_sync_resources = config->max_sync_resources;
    icfg.max_sync_queues = config->max_sync_queues;
    icfg.transport_submit = config->transport_submit;
    icfg.transport_ctx = config->transport_ctx;
    icfg.observer_ctx = fe;
    icfg.on_resource_reclaimed = fe_obs_reclaim;
    icfg.on_sync_completion = fe_obs_sync;
    icfg.on_3d_terminal = fe_obs_terminal;
    icfg.on_queue_progress = fe_obs_qp;
    icfg.on_3f_completion = fe_obs_3f;
    char ierr[256];
    ierr[0] = 0;
    int irc = nullarc_native_integration_create(&icfg, &fe->integ, ierr, sizeof ierr);
    if (irc != NULLARC_NATIVE_INTEG_OK) {
        fe_err(err, err_len, "frontend_create: integration backend unavailable: %s",
               ierr[0] ? ierr : "unknown error");
        (void)pthread_mutex_destroy(&fe->lock);
        free(fe->queues); free(fe->cmdbufs); free(fe->actions); free(fe->notes); free(fe);
        return irc == (int)NULLARC_NATIVE_INTEG_ERR_NOMEM
                   ? (int)NVMTL_NATIVE_FRONTEND_ERR_NOMEM
                   : (int)NVMTL_NATIVE_FRONTEND_ERR_MISSING_BACKEND;
    }
    *out = fe;
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int nvmtl_native_frontend_destroy(struct nvmtl_native_frontend *fe)
{
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (fe->destroying) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_BUSY;
    }
    for (uint32_t i = 0u; i < fe->queue_cap; i++) {
        if (fe->queues[i].active) {
            fe_unlock(fe);
            return (int)NVMTL_NATIVE_FRONTEND_ERR_BUSY;
        }
    }
    for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
        if (fe->cmdbufs[i].active) {
            fe_unlock(fe);
            return (int)NVMTL_NATIVE_FRONTEND_ERR_BUSY;
        }
    }
    for (uint32_t i = 0u; i < fe->action_cap; i++) {
        if (fe->actions[i].plan != NVMTL_N3D_HANDLE_NONE && !fe->actions[i].done) {
            fe_unlock(fe);
            return (int)NVMTL_NATIVE_FRONTEND_ERR_BUSY;
        }
    }
    fe->destroying = 1u;
    nullarc_native_integration *integ = fe->integ;
    fe_unlock(fe);

    int irc = nullarc_native_integration_destroy(integ);
    if (irc != NULLARC_NATIVE_INTEG_OK) {
        fe_lock(fe);
        fe->destroying = 0u;
        fe_unlock(fe);
        (void)fe_drain(fe);
        return (int)fe_map_rc(irc);
    }
    fe_lock(fe);
    fe->integ = NULL;
    fe->destroying = 0u;
    fe_unlock(fe);

    free(fe->queues);
    free(fe->cmdbufs);
    free(fe->actions);
    free(fe->notes);
    if (fe->lock_ready) (void)pthread_mutex_destroy(&fe->lock);
    free(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

/* ---- Queue registry ---- */

int nvmtl_native_frontend_queue_register(struct nvmtl_native_frontend *fe,
                                         uint64_t objc_token,
                                         nvmtl_native_queue_kind kind,
                                         uint32_t max_in_flight,
                                         nvmtl_native_frontend_queue_handle_t *out)
{
    if (!fe || !out) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    *out = NVMTL_NATIVE_FRONTEND_HANDLE_NONE;
    if (kind != NVMTL_NATIVE_QUEUE_GFX && kind != NVMTL_NATIVE_QUEUE_COMPUTE)
        return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (!fe->integ || fe->destroying) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    if (objc_token != 0u) {
        for (uint32_t i = 0u; i < fe->queue_cap; i++) {
            fe_queue_slot_t *q = &fe->queues[i];
            if (q->active && q->token_valid && q->token == objc_token) {
                if (q->kind != kind) {
                    fe_unlock(fe);
                    return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
                }
                *out = q->handle;
                fe_unlock(fe);
                return (int)NVMTL_NATIVE_FRONTEND_OK;
            }
        }
    }
    fe_queue_slot_t *slot = NULL;
    for (uint32_t i = 0u; i < fe->queue_cap; i++) {
        if (!fe->queues[i].active) { slot = &fe->queues[i]; break; }
    }
    if (!slot) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_CAPACITY;
    }
    nvmtl_n3d_queue_handle_t q3d = NVMTL_N3D_HANDLE_NONE;
    char ierr[256];
    ierr[0] = 0;
    int rc = nullarc_native_integration_queue_create(fe->integ, kind, max_in_flight,
                                                     &q3d, ierr, sizeof ierr);
    if (rc != NULLARC_NATIVE_INTEG_OK) {
        fe->stats.commits_rejected++;
        fe_unlock(fe);
        return (int)fe_map_rc(rc);
    }
    uint32_t idx = (uint32_t)(slot - fe->queues);
    uint32_t gen = fe_gen_init(slot->generation);
    if (gen > 1u) fe->stats.reuses_generation_bumps++;
    memset(slot, 0, sizeof(*slot));
    slot->active = 1u;
    slot->token_valid = objc_token != 0u ? 1u : 0u;
    slot->token = objc_token;
    slot->generation = gen;
    slot->slot_index = idx;
    slot->kind = kind;
    slot->q3d = q3d;
    slot->handle = fe_handle_make(gen, idx);
    *out = slot->handle;
    fe_unlock(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int nvmtl_native_frontend_queue_lookup(struct nvmtl_native_frontend *fe,
                                       uint64_t objc_token,
                                       nvmtl_native_frontend_queue_handle_t *out)
{
    if (!fe || !out) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    *out = NVMTL_NATIVE_FRONTEND_HANDLE_NONE;
    fe_lock(fe);
    for (uint32_t i = 0u; i < fe->queue_cap; i++) {
        fe_queue_slot_t *q = &fe->queues[i];
        if (q->active && q->token_valid && q->token == objc_token) {
            *out = q->handle;
            fe_unlock(fe);
            return (int)NVMTL_NATIVE_FRONTEND_OK;
        }
    }
    fe->stats.stale_handles++;
    fe_unlock(fe);
    return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
}

int nvmtl_native_frontend_queue_detach_token(struct nvmtl_native_frontend *fe,
                                             uint64_t objc_token)
{
    if (!fe || objc_token == 0u) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    for (uint32_t i = 0u; i < fe->queue_cap; i++) {
        fe_queue_slot_t *q = &fe->queues[i];
        if (q->active && q->token_valid && q->token == objc_token) {
            q->token_valid = 0u;
            q->token = 0u;
            fe_unlock(fe);
            return (int)NVMTL_NATIVE_FRONTEND_OK;
        }
    }
    fe_unlock(fe);
    return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
}

int nvmtl_native_frontend_queue_destroy(struct nvmtl_native_frontend *fe,
                                        nvmtl_native_frontend_queue_handle_t queue)
{
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    fe_queue_slot_t *q = NULL;
    if (!fe_queue_lookup_locked(fe, queue, &q) || !fe->integ) {
        fe->stats.stale_handles++;
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    int rc = nullarc_native_integration_queue_destroy(fe->integ, q->q3d);
    if (rc != NULLARC_NATIVE_INTEG_OK) {
        fe_unlock(fe);
        fe_drain(fe);
        return (int)fe_map_rc(rc);
    }
    uint32_t next = fe_gen_bump(q->generation);
    memset(q, 0, sizeof(*q));
    q->generation = next;
    fe_unlock(fe);
    fe_drain(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int nvmtl_native_frontend_queue_info(struct nvmtl_native_frontend *fe,
                                     nvmtl_native_frontend_queue_handle_t queue,
                                     nvmtl_n3d_queue_info_t *out_info)
{
    if (!fe || !out_info) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    fe_queue_slot_t *q = NULL;
    if (!fe_queue_lookup_locked(fe, queue, &q) || !fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    int rc = nullarc_native_integration_queue_info(fe->integ, q->q3d, out_info);
    fe_unlock(fe);
    return (int)fe_map_rc(rc);
}

/* ---- Commit ---- */

static int fe_commit_locked(struct nvmtl_native_frontend *fe,
                            const nvmtl_native_frontend_commit_desc_t *desc,
                            nvmtl_native_frontend_commit_result_t *out,
                            char *err, size_t err_len)
{
    if (!fe->integ) {
        fe->stats.missing_backend_rejections++;
        return fe_err(err, err_len, "native frontend backend is not installed");
    }
    if (!desc || desc->abi_version != NVMTL_NATIVE_FRONTEND_ABI_VERSION ||
        desc->struct_size != (uint32_t)sizeof(*desc) || desc->flags != 0u ||
        desc->reserved[0] != 0u || desc->reserved[1] != 0u ||
        desc->reserved[2] != 0u || desc->reserved[3] != 0u)
        return fe_err(err, err_len, "commit: invalid descriptor ABI");
    if (!desc->sources || desc->source_count == 0u ||
        desc->source_count > NVMTL_NATIVE_FRONTEND_MAX_SOURCES)
        return fe_err(err, err_len, "commit: source count is invalid");
    fe_queue_slot_t *q = NULL;
    if (!fe_queue_lookup_locked(fe, desc->queue, &q))
        return fe_err(err, err_len, "commit: queue handle is stale");

    fe_res_req_t reqs[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
    uint32_t req_n = 0u;
    memset(reqs, 0, sizeof reqs);
    fe_source_map_t maps[NVMTL_NATIVE_FRONTEND_MAX_SOURCES];
    memset(maps, 0, sizeof maps);

    for (uint32_t s = 0u; s < desc->source_count; s++) {
        const nvmtl_native_frontend_source_t *src = &desc->sources[s];
        int rc;
        if (src->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
            if (!src->compute_capture)
                return fe_err(err, err_len, "commit: compute source %u has no capture", s);
            if (q->kind == NVMTL_NATIVE_QUEUE_COMPUTE &&
                desc->source_count > 1u)
                return fe_err(err, err_len,
                              "commit: multi-pass plan requires a graphics queue");
            rc = fe_collect_compute(src->compute_capture, reqs, &req_n, maps, s,
                                    err, err_len);
        } else if (src->kind == NVMTL_NATIVE_PLAN_PASS_RENDER) {
            if (!src->render_capture)
                return fe_err(err, err_len, "commit: render source %u has no capture", s);
            if (q->kind == NVMTL_NATIVE_QUEUE_COMPUTE) {
                fe->stats.commits_rejected++;
                return fe_err(err, err_len,
                              "commit: render source %u cannot use a compute queue", s);
            }
            rc = fe_collect_render(src->render_capture, reqs, &req_n, maps, s,
                                   err, err_len);
        } else {
            return fe_err(err, err_len, "commit: source %u has unknown kind %u", s, src->kind);
        }
        if (rc != 0) {
            fe->stats.commits_rejected++;
            return rc;
        }
        if (maps[s].count == 0u)
            return fe_err(err, err_len, "commit: source %u maps no resources", s);
    }
    if (req_n == 0u) return fe_err(err, err_len, "commit: no resources to map");

    int rc = fe_create_resources_locked(fe, reqs, req_n, err, err_len);
    if (rc != 0) {
        fe->stats.commits_rejected++;
        return rc;
    }

    for (uint32_t s = 0u; s < desc->source_count; s++) {
        for (uint32_t m = 0u; m < maps[s].count; m++) {
            fe_res_req_t *r = fe_find_req(reqs, req_n, maps[s].ids[m]);
            if (!r || !r->created) {
                (void)fe_release_created_locked(fe, reqs, req_n);
                fe->stats.commits_rejected++;
                return fe_err(err, err_len, "commit: resource map resolution failed");
            }
            maps[s].wires[m] = r->wire;
        }
    }

    nullarc_native_integration_source_t isrcs[NVMTL_NATIVE_FRONTEND_MAX_SOURCES];
    memset(isrcs, 0, sizeof isrcs);
    for (uint32_t s = 0u; s < desc->source_count; s++) {
        isrcs[s].kind = desc->sources[s].kind;
        isrcs[s].compute_capture = desc->sources[s].compute_capture;
        isrcs[s].render_capture = desc->sources[s].render_capture;
        isrcs[s].capture_resource_ids = maps[s].ids;
        isrcs[s].resource_handles = maps[s].wires;
        isrcs[s].map_count = maps[s].count;
    }

    nvmtl_n3d_plan_handle_t plan = NVMTL_N3D_HANDLE_NONE;
    rc = nullarc_native_integration_plan_create(fe->integ, isrcs, desc->source_count,
                                                &plan, err, err_len);
    if (rc != NULLARC_NATIVE_INTEG_OK || plan == NVMTL_N3D_HANDLE_NONE) {
        (void)fe_release_created_locked(fe, reqs, req_n);
        fe->stats.commits_rejected++;
        return rc != 0 ? (int)fe_map_rc(rc) : (int)NVMTL_NATIVE_FRONTEND_ERR_STATE;
    }

    nvmtl_n3d_cmdbuf_handle_t cb3d = NVMTL_N3D_HANDLE_NONE;
    fe_cmdbuf_slot_t *entry = NULL;
    nvmtl_native_frontend_cmdbuf_handle_t fe_cb = NVMTL_NATIVE_FRONTEND_HANDLE_NONE;
    uint64_t digest = 0u;
    nvmtl_native_queue_kind qkind = q->kind;

    rc = nullarc_native_integration_plan_digest(fe->integ, plan, &digest);
    if (rc == NULLARC_NATIVE_INTEG_OK)
        rc = nullarc_native_integration_plan_validate(fe->integ, plan, err, err_len);
    if (rc != NULLARC_NATIVE_INTEG_OK || digest == 0u) {
        (void)nullarc_native_integration_plan_destroy(fe->integ, plan);
        (void)fe_release_created_locked(fe, reqs, req_n);
        fe->stats.commits_rejected++;
        return rc != 0 ? (int)fe_map_rc(rc) : (int)NVMTL_NATIVE_FRONTEND_ERR_STATE;
    }
    nullarc_native_integration_plan_info_t pinfo;
    memset(&pinfo, 0, sizeof pinfo);
    if (nullarc_native_integration_plan_info(fe->integ, plan, &pinfo) != NULLARC_NATIVE_INTEG_OK ||
        pinfo.digest != digest || pinfo.pass_count == 0u || pinfo.op_count == 0u ||
        pinfo.resource_count == 0u) {
        (void)nullarc_native_integration_plan_destroy(fe->integ, plan);
        (void)fe_release_created_locked(fe, reqs, req_n);
        fe->stats.commits_rejected++;
        return fe_err(err, err_len, "commit: immutable plan summary is inconsistent");
    }

    nvmtl_n3d_resource_handle_t wires[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
    for (uint32_t i = 0u; i < req_n; i++) wires[i] = reqs[i].wire;

    char cerr[128];
    cerr[0] = 0;
    nvmtl_n3d_status_t d3rc = nvmtl_n3d_cmdbuf_create(q->q3d, 0u, &cb3d, cerr, sizeof cerr);
    if (d3rc != NVMTL_N3D_OK) goto fail_after_plan;
    d3rc = nvmtl_n3d_cmdbuf_begin(cb3d);
    if (d3rc != NVMTL_N3D_OK) goto fail_after_cb;
    {
        nvmtl_n3d_record_desc_t rdesc;
        memset(&rdesc, 0, sizeof rdesc);
        rdesc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        rdesc.struct_size = (uint32_t)sizeof(rdesc);
        rdesc.plan = plan;
        rdesc.payload = digest;
        rdesc.resources = wires;
        rdesc.resource_count = req_n;
        d3rc = nvmtl_n3d_cmdbuf_record(cb3d, &rdesc);
        if (d3rc != NVMTL_N3D_OK) goto fail_after_cb;
        d3rc = nvmtl_n3d_cmdbuf_end(cb3d);
        if (d3rc != NVMTL_N3D_OK) goto fail_after_cb;
    }

    /* 3D record retain + 3F plan lease now own the resources; drop the
     * adapter's own caller references before commit. */
    if (fe_release_created_locked(fe, reqs, req_n) != (int)NVMTL_NATIVE_FRONTEND_OK) {
        d3rc = NVMTL_N3D_ERR_STATE;
        goto fail_after_cb;
    }

    /* Allocate the logical frontend command-buffer handle before commit so an
     * immediate terminal notification (transport refusal) maps to it. */
    for (uint32_t i = 0u; i < fe->cmdbuf_cap; i++) {
        if (!fe->cmdbufs[i].active) { entry = &fe->cmdbufs[i]; break; }
    }
    if (!entry) {
        d3rc = NVMTL_N3D_ERR_OVERFLOW;
        goto fail_after_cb;
    }
    uint32_t eidx = (uint32_t)(entry - fe->cmdbufs);
    uint32_t egen = fe_gen_init(entry->generation);
    if (egen > 1u) fe->stats.reuses_generation_bumps++;
    memset(entry, 0, sizeof(*entry));
    entry->active = 1u;
    entry->handle_valid = 1u;
    entry->generation = egen;
    entry->slot_index = eidx;
    entry->objc_token = desc->objc_token;
    entry->handle = fe_handle_make(egen, eidx);
    entry->fe_queue = desc->queue;
    entry->q3d = q->q3d;
    entry->cb3d = cb3d;
    entry->plan = plan;
    entry->plan_digest = digest;
    entry->queue_kind = qkind;
    entry->pass_count = pinfo.pass_count;
    entry->op_count = pinfo.op_count;
    entry->compute_passes = pinfo.compute_passes;
    entry->render_passes = pinfo.render_passes;
    entry->resource_count = req_n;
    entry->sync_state = NULLARC_NATIVE_SUBMISSION_PENDING;
    entry->sync_reason = NULLARC_NATIVE_REASON_NONE;
    entry->state = NVMTL_N3D_CMDBUF_STATE_RECORDED;
    for (uint32_t i = 0u; i < req_n; i++) entry->resources[i] = wires[i];
    fe_cb = entry->handle;
    if (fe->max_cmdbufs_used < eidx + 1u) fe->max_cmdbufs_used = eidx + 1u;

    nvmtl_n3d_submission_id_t sid = { 0u, 0u };
    fe->committing = entry;
    int crc = nullarc_native_integration_cmdbuf_commit(fe->integ, cb3d, &sid);
    fe->committing = NULL;
    /* Destroying the 3D handle now is safe: a pending record keeps its
     * resources/plan and reports the original handle at terminal completion. */
    (void)nvmtl_n3d_cmdbuf_destroy(cb3d);

    if (entry->terminal) {
        /* Immediate terminal (for example a transport refusal or a 0-seq
         * provider rejection). The plan action and notifications drain after
         * the adapter lock is released. */
        entry->ephemeral = 1u;
        entry->handle_valid = 0u;
        if (entry->seq == 0u && sid.seq != 0u) entry->seq = sid.seq;
        entry->state = (entry->terminal_status == NVMTL_N3D_OK)
                           ? NVMTL_N3D_CMDBUF_STATE_COMPLETED
                           : NVMTL_N3D_CMDBUF_STATE_ERROR;
        if (out) {
            nvmtl_native_frontend_commit_result_t r;
            memset(&r, 0, sizeof r);
            r.abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
            r.struct_size = (uint32_t)sizeof r;
            r.cmdbuf = NVMTL_NATIVE_FRONTEND_HANDLE_NONE;
            r.queue = desc->queue;
            r.queue_id = entry->queue_id;
            r.seq = entry->seq;
            r.backend_seqno = entry->backend_seqno;
            r.plan_digest = digest;
            r.plan = plan;
            r.terminal_status = entry->terminal_status;
            r.accepted = 0u;
            r.pass_count = pinfo.pass_count;
            r.op_count = pinfo.op_count;
            r.compute_passes = pinfo.compute_passes;
            r.render_passes = pinfo.render_passes;
            r.resource_count = req_n;
            for (uint32_t i = 0u; i < req_n; i++) r.resources[i] = wires[i];
            *out = r;
        }
        fe->stats.commits_rejected++;
        int erc = (int)nvmtl_native_frontend_status_from_n3d(entry->terminal_status);
        if (erc == (int)NVMTL_NATIVE_FRONTEND_OK) erc = (int)NVMTL_NATIVE_FRONTEND_ERR_REJECTED;
        if (crc != 0 && erc == (int)NVMTL_NATIVE_FRONTEND_ERR_REJECTED)
            erc = (int)fe_map_rc(crc);
        fe_err(err, err_len, "commit: submission terminated immediately (%s)",
               nvmtl_native_frontend_status_str((nvmtl_native_frontend_status_t)erc));
        return erc;
    }

    if (crc != 0) {
        /* No pending 3D record: the 3D command buffer was destroyed above and
         * releases any retained refs; retire the plan and slot now. */
        (void)nullarc_native_integration_plan_destroy(fe->integ, plan);
        fe_cmdbuf_slot_free_locked(fe, entry);
        fe->stats.commits_rejected++;
        if (err && err_len && !err[0])
            (void)snprintf(err, err_len, "commit: 3D submission failed (%d)", crc);
        return (int)fe_map_rc(crc);
    }

    entry->pending = 1u;
    entry->state = NVMTL_N3D_CMDBUF_STATE_COMMITTED;
    entry->queue_id = sid.queue_id;
    entry->seq = sid.seq;
    entry->backend_seqno = sid.seq;
    {
        nullarc_native_integration_submission_info_t sinfo;
        memset(&sinfo, 0, sizeof sinfo);
        if (nullarc_native_integration_submission_info(fe->integ, sid.queue_id, sid.seq,
                                                       &sinfo) == NULLARC_NATIVE_INTEG_OK) {
            if (sinfo.backend_seqno != 0u) entry->backend_seqno = sinfo.backend_seqno;
            entry->sync_state = sinfo.sync_state;
        }
    }
    fe->stats.commits_accepted++;
    if (out) {
        nvmtl_native_frontend_commit_result_t r;
        memset(&r, 0, sizeof r);
        r.abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
        r.struct_size = (uint32_t)sizeof r;
        r.cmdbuf = fe_cb;
        r.queue = desc->queue;
        r.queue_id = entry->queue_id;
        r.seq = entry->seq;
        r.backend_seqno = entry->backend_seqno;
        r.plan_digest = digest;
        r.plan = plan;
        r.terminal_status = NVMTL_N3D_OK;
        r.accepted = 1u;
        r.pass_count = pinfo.pass_count;
        r.op_count = pinfo.op_count;
        r.compute_passes = pinfo.compute_passes;
        r.render_passes = pinfo.render_passes;
        r.resource_count = req_n;
        for (uint32_t i = 0u; i < req_n; i++) r.resources[i] = wires[i];
        *out = r;
    }
    return (int)NVMTL_NATIVE_FRONTEND_OK;

fail_after_cb:
    if (cb3d != NVMTL_N3D_HANDLE_NONE) (void)nvmtl_n3d_cmdbuf_destroy(cb3d);
    /* Destroying an uncommitted/sticky-error command buffer released 3D refs. */
fail_after_plan:
    if (plan != NVMTL_N3D_HANDLE_NONE)
        (void)nullarc_native_integration_plan_destroy(fe->integ, plan);
    {
        /* If adapter refs were not released yet, release them; if they were
         * already released after record, they stay released. */
        (void)fe_release_created_locked(fe, reqs, req_n);
    }
    fe->stats.commits_rejected++;
    if (err && err_len && !err[0])
        (void)snprintf(err, err_len, "commit: capture/plan record refused (%s)",
                       nvmtl_n3d_status_name(d3rc));
    return (int)nvmtl_native_frontend_status_from_n3d(d3rc);
}

int nvmtl_native_frontend_commit(struct nvmtl_native_frontend *fe,
                                 const nvmtl_native_frontend_commit_desc_t *desc,
                                 nvmtl_native_frontend_commit_result_t *out,
                                 char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (out) memset(out, 0, sizeof(*out));
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    int rc = fe_commit_locked(fe, desc, out, err, err_len);
    fe_unlock(fe);
    fe_drain(fe);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK && out && out->abi_version == 0u) {
        out->abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
        out->struct_size = (uint32_t)sizeof(*out);
        out->terminal_status = nvmtl_native_frontend_status_to_n3d(
            (nvmtl_native_frontend_status_t)rc);
        out->accepted = 0u;
    }
    return rc;
}

int nvmtl_native_frontend_cmdbuf_info(struct nvmtl_native_frontend *fe,
                                      nvmtl_native_frontend_cmdbuf_handle_t cmdbuf,
                                      nvmtl_native_frontend_cmdbuf_info_t *out_info)
{
    if (!fe || !out_info) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    memset(out_info, 0, sizeof(*out_info));
    fe_lock(fe);
    fe_cmdbuf_slot_t *e = fe_cmdbuf_lookup_locked(fe, cmdbuf);
    if (!e) {
        fe->stats.stale_handles++;
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    out_info->abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
    out_info->struct_size = (uint32_t)sizeof(*out_info);
    out_info->cmdbuf = e->handle;
    out_info->queue = e->fe_queue;
    out_info->objc_token = e->objc_token;
    out_info->queue_id = e->queue_id;
    out_info->seq = e->seq;
    out_info->backend_seqno = e->backend_seqno;
    out_info->plan_digest = e->plan_digest;
    out_info->plan = e->plan;
    out_info->terminal_status = e->terminal_status;
    out_info->state = (uint32_t)e->state;
    out_info->pending = e->pending ? 1u : 0u;
    out_info->terminal = e->terminal ? 1u : 0u;
    out_info->plan_destroyed = e->plan_destroyed ? 1u : 0u;
    out_info->pass_count = e->pass_count;
    out_info->op_count = e->op_count;
    out_info->compute_passes = e->compute_passes;
    out_info->render_passes = e->render_passes;
    out_info->resource_count = e->resource_count;
    for (uint32_t i = 0u; i < e->resource_count &&
                             i < NVMTL_NATIVE_FRONTEND_MAX_RESOURCES; i++)
        out_info->resources[i] = e->resources[i];
    fe_unlock(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int nvmtl_native_frontend_cmdbuf_destroy(struct nvmtl_native_frontend *fe,
                                         nvmtl_native_frontend_cmdbuf_handle_t cmdbuf)
{
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    fe_cmdbuf_slot_t *e = fe_cmdbuf_lookup_locked(fe, cmdbuf);
    if (!e) {
        fe->stats.stale_handles++;
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    e->handle_valid = 0u;
    if (!e->pending && e->terminal && e->plan_destroyed) {
        fe_cmdbuf_slot_free_locked(fe, e);
    }
    fe_unlock(fe);
    fe_drain(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int nvmtl_native_frontend_plan_validate(struct nvmtl_native_frontend *fe,
                                        nvmtl_native_frontend_cmdbuf_handle_t cmdbuf,
                                        char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    fe_cmdbuf_slot_t *e = fe_cmdbuf_lookup_locked(fe, cmdbuf);
    if (!e || !fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    if (e->plan == NVMTL_N3D_HANDLE_NONE || e->plan_destroyed) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STATE;
    }
    int rc = nullarc_native_integration_plan_validate(fe->integ, e->plan, err, err_len);
    uint64_t digest = 0u;
    if (rc == NULLARC_NATIVE_INTEG_OK &&
        (nullarc_native_integration_plan_digest(fe->integ, e->plan, &digest) !=
             NULLARC_NATIVE_INTEG_OK ||
         digest != e->plan_digest))
        rc = (int)NVMTL_NATIVE_FRONTEND_ERR_STATE;
    fe_unlock(fe);
    return (int)fe_map_rc(rc);
}

/* ---- Outer event injection ---- */

#define FE_EVENT_WRAP_BEGIN(fe) \
    do { \
        if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID; \
        fe_lock(fe); \
        if (!fe->integ) { \
            fe_unlock(fe); \
            return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE; \
        } \
    } while (0)

#define FE_EVENT_WRAP_END(fe, rc_expr) \
    do { \
        int _rc = (rc_expr); \
        fe_unlock(fe); \
        fe_drain(fe); \
        return _rc; \
    } while (0)

int nvmtl_native_frontend_event_success(struct nvmtl_native_frontend *fe,
                                        uint64_t queue_id, uint64_t seq,
                                        uint64_t backend_seqno)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_event_success(fe->integ, queue_id, seq, backend_seqno);
    FE_EVENT_WRAP_END(fe, rc);
}

int nvmtl_native_frontend_event_failure(struct nvmtl_native_frontend *fe,
                                        uint64_t queue_id, uint64_t seq,
                                        uint64_t backend_seqno,
                                        nullarc_native_reason reason)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_event_failure(fe->integ, queue_id, seq,
                                                      backend_seqno, reason);
    FE_EVENT_WRAP_END(fe, rc);
}

int nvmtl_native_frontend_event_timeout(struct nvmtl_native_frontend *fe,
                                        uint64_t queue_id, uint64_t seq)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_event_timeout(fe->integ, queue_id, seq);
    FE_EVENT_WRAP_END(fe, rc);
}

int nvmtl_native_frontend_event_device_lost(struct nvmtl_native_frontend *fe)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_event_device_lost(fe->integ);
    FE_EVENT_WRAP_END(fe, rc);
}

int nvmtl_native_frontend_terminate_submission(struct nvmtl_native_frontend *fe,
                                               uint64_t queue_id, uint64_t seq,
                                               nullarc_native_reason reason)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_terminate_submission(fe->integ, queue_id, seq, reason);
    FE_EVENT_WRAP_END(fe, rc);
}

int nvmtl_native_frontend_terminate_queue(struct nvmtl_native_frontend *fe,
                                          uint64_t queue_id,
                                          nullarc_native_reason reason)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_terminate_queue(fe->integ, queue_id, reason);
    FE_EVENT_WRAP_END(fe, rc);
}

int nvmtl_native_frontend_terminate_all(struct nvmtl_native_frontend *fe,
                                        nullarc_native_reason reason)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_terminate_all(fe->integ, reason);
    FE_EVENT_WRAP_END(fe, rc);
}

int nvmtl_native_frontend_flush(struct nvmtl_native_frontend *fe)
{
    FE_EVENT_WRAP_BEGIN(fe);
    int rc = nullarc_native_integration_flush(fe->integ);
    FE_EVENT_WRAP_END(fe, rc);
}

/* ---- Queries / stats ---- */

int nvmtl_native_frontend_get_stats(struct nvmtl_native_frontend *fe,
                                    nvmtl_native_frontend_stats_t *out_stats)
{
    if (!fe || !out_stats) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    *out_stats = fe->stats;
    out_stats->max_cmdbuf_entries_used = fe->max_cmdbufs_used;
    fe_unlock(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int nvmtl_native_frontend_integration_stats(struct nvmtl_native_frontend *fe,
                                            nullarc_native_integration_stats_t *out_stats)
{
    if (!fe || !out_stats) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (!fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    int rc = nullarc_native_integration_get_stats(fe->integ, out_stats);
    fe_unlock(fe);
    return (int)fe_map_rc(rc);
}

int nvmtl_native_frontend_resource_stats(struct nvmtl_native_frontend *fe,
                                         nullarc_native_res_stats *out_stats)
{
    if (!fe || !out_stats) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (!fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    nullarc_native_integration_resource_stats(fe->integ, out_stats);
    fe_unlock(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int nvmtl_native_frontend_submission_info(struct nvmtl_native_frontend *fe,
                                          uint64_t queue_id, uint64_t seq,
                                          nullarc_native_integration_submission_info_t *out_info)
{
    if (!fe || !out_info) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (!fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    int rc = nullarc_native_integration_submission_info(fe->integ, queue_id, seq, out_info);
    fe_unlock(fe);
    return (int)fe_map_rc(rc);
}

int nvmtl_native_frontend_sync_stats(struct nvmtl_native_frontend *fe,
                                     nullarc_native_sync_stats *out_stats)
{
    if (!fe || !out_stats) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (!fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    int rc = nullarc_native_integration_sync_stats(fe->integ, out_stats);
    fe_unlock(fe);
    return (int)fe_map_rc(rc);
}

int nvmtl_native_frontend_sync_fence_info(struct nvmtl_native_frontend *fe,
                                          uint64_t queue_id, uint64_t seq,
                                          nullarc_native_fence_info *out_info)
{
    if (!fe || !out_info) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (!fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    int rc = nullarc_native_integration_sync_fence_info(fe->integ, queue_id, seq, out_info);
    fe_unlock(fe);
    return (int)fe_map_rc(rc);
}

int nvmtl_native_frontend_device_lost_status(struct nvmtl_native_frontend *fe,
                                             nvmtl_n3d_status_t *out_status)
{
    if (!fe || !out_status) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    if (!fe->integ) {
        fe_unlock(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    }
    int rc = nullarc_native_integration_device_lost_status(fe->integ, out_status);
    fe_unlock(fe);
    return (int)fe_map_rc(rc);
}

int nvmtl_native_frontend_set_terminal_listener(struct nvmtl_native_frontend *fe,
                                                void *ctx,
                                                nvmtl_native_frontend_terminal_listener_fn listener)
{
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    fe_lock(fe);
    fe->terminal_listener_ctx = ctx;
    fe->terminal_listener = listener;
    fe_unlock(fe);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}
