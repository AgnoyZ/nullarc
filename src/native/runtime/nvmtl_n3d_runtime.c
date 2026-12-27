/*
 * NullArc native 3D runtime core (Item 331, stage 3D).
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * Copyright (c) 2026 NullArc Contributors
 *
 * Implementation of the Device -> Queue -> CommandBuffer object core, queue
 * submission sequencing, completion ordering and error propagation. See
 * nvmtl_n3d_runtime.h for the public contract.
 *
 * Pure C11 + POSIX pthread mutex (recursive). No Vulkan/Turnip/RADV,
 * metal2vulkan, LLVM, translator, IOKit, Metal framework, dynamic loader,
 * subprocess or environment access.
 */
#include "nvmtl_n3d_runtime.h"

#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Compile-time compatibility with existing production types -------------------------------------------------- */

_Static_assert((int)NVMTL_N3D_OK == (int)NVMTL_NATIVE_OK, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_INVALID == (int)NVMTL_NATIVE_ERR_INVALID, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_NOMEM == (int)NVMTL_NATIVE_ERR_NOMEM, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_BUSY == (int)NVMTL_NATIVE_ERR_BUSY, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_STALE == (int)NVMTL_NATIVE_ERR_STALE, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_DEVICE_LOST == (int)NVMTL_NATIVE_ERR_DEVICE_LOST, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_TRANSPORT == (int)NVMTL_NATIVE_ERR_TRANSPORT, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_UNSUPPORTED == (int)NVMTL_NATIVE_ERR_UNSUPPORTED, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_OVERFLOW == (int)NVMTL_NATIVE_ERR_OVERFLOW, "status compatibility");
_Static_assert((int)NVMTL_N3D_ERR_TIMEOUT == (int)NVMTL_NATIVE_ERR_TIMEOUT, "status compatibility");

/* ---- Internal object ledger ------------------------------------------------------------------------------------ */

#define N3D_MAX_OBJECTS 512u

typedef enum {
    N3D_KIND_NONE = 0,
    N3D_KIND_DEVICE = 1,
    N3D_KIND_QUEUE = 2,
    N3D_KIND_CMDBUF = 3
} n3d_obj_kind_t;

typedef struct {
    uint32_t generation;
    uint8_t live;
    uint8_t kind;
    void *ptr;
} n3d_slot_t;

struct nvmtl_n3d_device;
struct nvmtl_n3d_queue;
struct nvmtl_n3d_cmdbuf;

typedef struct {
    nvmtl_n3d_submit_seq_t seq;
    nvmtl_n3d_cmdbuf_handle_t cb_handle;
    struct nvmtl_n3d_cmdbuf *cb;
} n3d_pending_t;

typedef struct {
    nvmtl_n3d_plan_handle_t plan;
    uint64_t payload;
    uint32_t resource_start;
    uint32_t resource_count;
    uint8_t plan_retained;
} n3d_record_t;

struct nvmtl_n3d_device {
    nvmtl_n3d_device_handle_t handle;
    nvmtl_n3d_submit_ops_t submit;
    nvmtl_n3d_plan_ops_t plan;
    nvmtl_n3d_resource_ops_t resource;
    nvmtl_n3d_notify_ops_t notify;
    int lost;
    nvmtl_n3d_status_t lost_reason;
    uint32_t live_queues;
    uint32_t in_call;
    nvmtl_n3d_stats_t stats;
    struct nvmtl_n3d_queue *queues_head;
};

struct nvmtl_n3d_queue {
    nvmtl_n3d_queue_handle_t handle;
    struct nvmtl_n3d_device *device;
    nvmtl_n3d_device_handle_t device_handle;
    nvmtl_native_queue_kind queue_kind;
    uint32_t max_in_flight;
    nvmtl_n3d_submit_seq_t last_submitted_seq;
    nvmtl_n3d_submit_seq_t last_completed_seq;
    n3d_pending_t *pending;
    uint32_t head;
    uint32_t count;
    uint32_t live_cmdbufs;
    uint32_t in_call;
    uint64_t submitted_count;
    uint64_t completed_count;
    uint64_t failed_count;
    uint64_t rejected_commit_count;
    struct nvmtl_n3d_queue *prev;
    struct nvmtl_n3d_queue *next;
};

struct nvmtl_n3d_cmdbuf {
    nvmtl_n3d_cmdbuf_handle_t handle;
    nvmtl_n3d_queue_handle_t queue_handle;
    struct nvmtl_n3d_queue *queue;
    nvmtl_n3d_cmdbuf_state_t state;
    nvmtl_n3d_status_t sticky_status;
    uint32_t active_calls;
    int destroyed;
    int pending;
    uint32_t record_count;
    n3d_record_t records[NVMTL_N3D_MAX_RECORDS];
    nvmtl_n3d_resource_handle_t resources[NVMTL_N3D_MAX_RESOURCES];
    uint8_t resource_retained[NVMTL_N3D_MAX_RESOURCES];
    uint32_t resource_total;
    nvmtl_n3d_submission_id_t submission;
};

static n3d_slot_t g_slots[N3D_MAX_OBJECTS];
static pthread_mutex_t g_lock;
static pthread_once_t g_lock_once = PTHREAD_ONCE_INIT;

static void n3d_lock_init(void)
{
    pthread_mutexattr_t attr;
    (void)pthread_mutexattr_init(&attr);
    (void)pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    (void)pthread_mutex_init(&g_lock, &attr);
    (void)pthread_mutexattr_destroy(&attr);
}

static void n3d_lock(void)
{
    (void)pthread_once(&g_lock_once, n3d_lock_init);
    (void)pthread_mutex_lock(&g_lock);
}

static void n3d_unlock(void)
{
    (void)pthread_mutex_unlock(&g_lock);
}

/* ---- Small helpers ---------------------------------------------------------------------------------------------- */

static nvmtl_n3d_status_t n3d_err(char *err, size_t err_len, nvmtl_n3d_status_t status,
                                  const char *fmt, ...)
{
    if (err && err_len > 0u && fmt) {
        va_list ap;
        va_start(ap, fmt);
        (void)vsnprintf(err, err_len, fmt, ap);
        va_end(ap);
    }
    return status;
}

static int n3d_bytes_zero(const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    for (size_t i = 0u; i < n; i++) {
        if (b[i] != 0u) return 0;
    }
    return 1;
}

static int n3d_reserved_zero(const uint32_t reserved[4])
{
    return reserved[0] == 0u && reserved[1] == 0u && reserved[2] == 0u && reserved[3] == 0u;
}

static int n3d_status_parse(int status, nvmtl_n3d_status_t *out)
{
    switch (status) {
    case NVMTL_N3D_OK:              if (out) *out = NVMTL_N3D_OK; return 1;
    case NVMTL_N3D_ERR_INVALID:     if (out) *out = NVMTL_N3D_ERR_INVALID; return 1;
    case NVMTL_N3D_ERR_NOMEM:       if (out) *out = NVMTL_N3D_ERR_NOMEM; return 1;
    case NVMTL_N3D_ERR_BUSY:        if (out) *out = NVMTL_N3D_ERR_BUSY; return 1;
    case NVMTL_N3D_ERR_STATE:       if (out) *out = NVMTL_N3D_ERR_STATE; return 1;
    case NVMTL_N3D_ERR_STALE:       if (out) *out = NVMTL_N3D_ERR_STALE; return 1;
    case NVMTL_N3D_ERR_DEVICE_LOST: if (out) *out = NVMTL_N3D_ERR_DEVICE_LOST; return 1;
    case NVMTL_N3D_ERR_TRANSPORT:   if (out) *out = NVMTL_N3D_ERR_TRANSPORT; return 1;
    case NVMTL_N3D_ERR_UNSUPPORTED: if (out) *out = NVMTL_N3D_ERR_UNSUPPORTED; return 1;
    case NVMTL_N3D_ERR_OVERFLOW:    if (out) *out = NVMTL_N3D_ERR_OVERFLOW; return 1;
    case NVMTL_N3D_ERR_TIMEOUT:     if (out) *out = NVMTL_N3D_ERR_TIMEOUT; return 1;
    default: return 0;
    }
}

/* Normalize a callback return code. Known negative nvmtl_n3d_status_t values pass through; any other nonzero
 * value is treated as the supplied fallback error category. */
static nvmtl_n3d_status_t n3d_cb_error(int rc, nvmtl_n3d_status_t fallback)
{
    nvmtl_n3d_status_t st;
    if (n3d_status_parse(rc, &st) && st != NVMTL_N3D_OK) return st;
    return fallback;
}

static int n3d_slot_alloc(uint8_t kind, void *ptr, nvmtl_n3d_handle_t *out_handle)
{
    if (!out_handle || !ptr) return 0;
    for (uint32_t i = 0u; i < N3D_MAX_OBJECTS; i++) {
        if (g_slots[i].live) continue;
        uint32_t gen = g_slots[i].generation + 1u;
        if (gen == 0u) gen = 1u;
        g_slots[i].generation = gen;
        g_slots[i].live = 1u;
        g_slots[i].kind = kind;
        g_slots[i].ptr = ptr;
        *out_handle = ((uint64_t)gen << 32) | (uint64_t)(i + 1u);
        return 1;
    }
    return 0;
}

static nvmtl_n3d_status_t n3d_slot_lookup(nvmtl_n3d_handle_t handle, uint8_t kind, void **out_ptr)
{
    if (!nvmtl_n3d_handle_is_valid(handle)) return NVMTL_N3D_ERR_INVALID;
    uint32_t slot = nvmtl_n3d_handle_index(handle);
    if (slot == 0u || slot > N3D_MAX_OBJECTS) return NVMTL_N3D_ERR_STALE;
    const n3d_slot_t *s = &g_slots[slot - 1u];
    if (!s->live || s->kind != kind || s->generation != nvmtl_n3d_handle_generation(handle))
        return NVMTL_N3D_ERR_STALE;
    if (!out_ptr) return NVMTL_N3D_ERR_INVALID;
    *out_ptr = s->ptr;
    return NVMTL_N3D_OK;
}

static void n3d_slot_free(nvmtl_n3d_handle_t handle)
{
    if (!nvmtl_n3d_handle_is_valid(handle)) return;
    uint32_t slot = nvmtl_n3d_handle_index(handle);
    if (slot == 0u || slot > N3D_MAX_OBJECTS) return;
    n3d_slot_t *s = &g_slots[slot - 1u];
    if (!s->live || s->generation != nvmtl_n3d_handle_generation(handle)) return;
    s->live = 0u;
    s->kind = (uint8_t)N3D_KIND_NONE;
    s->ptr = NULL;
}

static nvmtl_n3d_status_t n3d_device_lookup(nvmtl_n3d_device_handle_t handle,
                                            struct nvmtl_n3d_device **out)
{
    void *p = NULL;
    nvmtl_n3d_status_t st = n3d_slot_lookup(handle, (uint8_t)N3D_KIND_DEVICE, &p);
    if (st != NVMTL_N3D_OK) return st;
    *out = (struct nvmtl_n3d_device *)p;
    return NVMTL_N3D_OK;
}

static nvmtl_n3d_status_t n3d_queue_lookup(nvmtl_n3d_queue_handle_t handle,
                                           struct nvmtl_n3d_queue **out)
{
    void *p = NULL;
    nvmtl_n3d_status_t st = n3d_slot_lookup(handle, (uint8_t)N3D_KIND_QUEUE, &p);
    if (st != NVMTL_N3D_OK) return st;
    *out = (struct nvmtl_n3d_queue *)p;
    return NVMTL_N3D_OK;
}

static nvmtl_n3d_status_t n3d_cmdbuf_lookup(nvmtl_n3d_cmdbuf_handle_t handle,
                                            struct nvmtl_n3d_cmdbuf **out)
{
    void *p = NULL;
    nvmtl_n3d_status_t st = n3d_slot_lookup(handle, (uint8_t)N3D_KIND_CMDBUF, &p);
    if (st != NVMTL_N3D_OK) return st;
    *out = (struct nvmtl_n3d_cmdbuf *)p;
    return NVMTL_N3D_OK;
}

/* ---- Ops table validation -------------------------------------------------------------------------------------- */

static nvmtl_n3d_status_t n3d_validate_ops_header(uint32_t abi, uint32_t size, size_t want,
                                                  const uint32_t reserved[4], const char *label,
                                                  char *err, size_t err_len)
{
    if (abi != NVMTL_N3D_OPS_ABI_VERSION)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "%s: unsupported abi_version %u", label, (unsigned)abi);
    if (size != (uint32_t)want)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "%s: struct_size mismatch", label);
    if (!n3d_reserved_zero(reserved))
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "%s: reserved words must be zero", label);
    return NVMTL_N3D_OK;
}

static int n3d_plan_ops_absent(const nvmtl_n3d_plan_ops_t *t)
{
    return t->abi_version == 0u && t->struct_size == 0u && t->name == NULL &&
           t->ctx == NULL && t->validate == NULL && t->retain == NULL &&
           t->release == NULL && n3d_reserved_zero(t->reserved);
}

static int n3d_resource_ops_absent(const nvmtl_n3d_resource_ops_t *t)
{
    return t->abi_version == 0u && t->struct_size == 0u && t->name == NULL &&
           t->ctx == NULL && t->validate == NULL && t->retain == NULL &&
           t->release == NULL && n3d_reserved_zero(t->reserved);
}

static int n3d_notify_ops_absent(const nvmtl_n3d_notify_ops_t *t)
{
    return t->abi_version == 0u && t->struct_size == 0u && t->name == NULL &&
           t->ctx == NULL && t->on_terminal == NULL && n3d_reserved_zero(t->reserved);
}

/* ---- Command-buffer reference helpers ------------------------------------------------------------------------- */

static void n3d_cb_pin(struct nvmtl_n3d_cmdbuf *cb)
{
    if (cb) cb->active_calls++;
}

static void n3d_cb_unpin(struct nvmtl_n3d_cmdbuf *cb)
{
    if (!cb) return;
    if (cb->active_calls > 0u) cb->active_calls--;
    if (cb->destroyed && !cb->pending && cb->active_calls == 0u) {
        free(cb);
    }
}

static void n3d_cb_release_refs(struct nvmtl_n3d_device *dev, struct nvmtl_n3d_cmdbuf *cb)
{
    if (!dev || !cb) return;
    if (dev->plan.release) {
        for (uint32_t i = 0u; i < cb->record_count && i < NVMTL_N3D_MAX_RECORDS; i++) {
            if (!cb->records[i].plan_retained) continue;
            cb->records[i].plan_retained = 0u;
            dev->plan.release(dev->plan.ctx, cb->records[i].plan);
            dev->stats.plans_released++;
        }
    } else {
        for (uint32_t i = 0u; i < cb->record_count && i < NVMTL_N3D_MAX_RECORDS; i++)
            cb->records[i].plan_retained = 0u;
    }
    if (dev->resource.release) {
        for (uint32_t i = 0u; i < cb->resource_total && i < NVMTL_N3D_MAX_RESOURCES; i++) {
            if (!cb->resource_retained[i]) continue;
            cb->resource_retained[i] = 0u;
            dev->resource.release(dev->resource.ctx, cb->resources[i]);
            dev->stats.resources_released++;
        }
    } else {
        for (uint32_t i = 0u; i < cb->resource_total && i < NVMTL_N3D_MAX_RESOURCES; i++)
            cb->resource_retained[i] = 0u;
    }
}

static void n3d_cb_finish_terminal(struct nvmtl_n3d_device *dev, struct nvmtl_n3d_cmdbuf *cb,
                                   nvmtl_n3d_cmdbuf_handle_t cb_handle,
                                   const nvmtl_n3d_submission_id_t *id,
                                   nvmtl_n3d_status_t status)
{
    cb->pending = 0;
    cb->state = (status == NVMTL_N3D_OK) ? NVMTL_N3D_CMDBUF_STATE_COMPLETED
                                         : NVMTL_N3D_CMDBUF_STATE_ERROR;
    cb->sticky_status = status;
    if (id) cb->submission = *id;
    n3d_cb_release_refs(dev, cb);
    if (dev->notify.on_terminal) {
        nvmtl_native_queue_kind kind = NVMTL_NATIVE_QUEUE_GFX;
        if (cb->queue) kind = cb->queue->queue_kind;
        nvmtl_n3d_submission_id_t local = cb->submission;
        dev->stats.notifications_fired++;
        dev->notify.on_terminal(dev->notify.ctx, cb_handle, &local, kind, status);
    }
}

static void n3d_fail_all_pending_locked(struct nvmtl_n3d_device *dev, nvmtl_n3d_status_t reason)
{
    for (struct nvmtl_n3d_queue *q = dev->queues_head; q != NULL; q = q->next) {
        q->in_call++;
        while (q->count > 0u) {
            n3d_pending_t ent = q->pending[q->head];
            q->head = (q->head + 1u) % q->max_in_flight;
            q->count--;
            q->last_completed_seq = ent.seq;
            q->failed_count++;
            dev->stats.failed_on_lost++;
            struct nvmtl_n3d_cmdbuf *cb = ent.cb;
            n3d_cb_pin(cb);
            nvmtl_n3d_submission_id_t id;
            id.queue_id = q->handle;
            id.seq = ent.seq;
            n3d_cb_finish_terminal(dev, cb, ent.cb_handle, &id, reason);
            n3d_cb_unpin(cb);
        }
        q->last_completed_seq = q->last_submitted_seq;
        q->in_call--;
    }
}

static void n3d_latch_lost_internal(struct nvmtl_n3d_device *dev, nvmtl_n3d_status_t reason)
{
    if (!dev || dev->lost) return;
    dev->lost = 1;
    dev->lost_reason = reason;
    dev->stats.device_lost_latches++;
    n3d_fail_all_pending_locked(dev, reason);
}

/* ---- Names ----------------------------------------------------------------------------------------------------- */

const char *nvmtl_n3d_status_name(nvmtl_n3d_status_t status)
{
    switch (status) {
    case NVMTL_N3D_OK:              return "OK";
    case NVMTL_N3D_ERR_INVALID:     return "INVALID";
    case NVMTL_N3D_ERR_NOMEM:       return "NOMEM";
    case NVMTL_N3D_ERR_BUSY:        return "BUSY";
    case NVMTL_N3D_ERR_STATE:       return "STATE";
    case NVMTL_N3D_ERR_STALE:       return "STALE";
    case NVMTL_N3D_ERR_DEVICE_LOST: return "DEVICE_LOST";
    case NVMTL_N3D_ERR_TRANSPORT:   return "TRANSPORT";
    case NVMTL_N3D_ERR_UNSUPPORTED: return "UNSUPPORTED";
    case NVMTL_N3D_ERR_OVERFLOW:    return "OVERFLOW";
    case NVMTL_N3D_ERR_TIMEOUT:     return "TIMEOUT";
    default:                        return "UNKNOWN_STATUS";
    }
}

const char *nvmtl_n3d_cmdbuf_state_name(nvmtl_n3d_cmdbuf_state_t state)
{
    switch (state) {
    case NVMTL_N3D_CMDBUF_STATE_CREATED:   return "CREATED";
    case NVMTL_N3D_CMDBUF_STATE_RECORDING: return "RECORDING";
    case NVMTL_N3D_CMDBUF_STATE_RECORDED:  return "RECORDED";
    case NVMTL_N3D_CMDBUF_STATE_COMMITTED: return "COMMITTED";
    case NVMTL_N3D_CMDBUF_STATE_COMPLETED: return "COMPLETED";
    case NVMTL_N3D_CMDBUF_STATE_ERROR:     return "ERROR";
    default:                               return "UNKNOWN_STATE";
    }
}

/* ---- Device API ------------------------------------------------------------------------------------------------ */

nvmtl_n3d_status_t nvmtl_n3d_device_create(const nvmtl_n3d_device_config_t *config,
                                           nvmtl_n3d_device_handle_t *out_device,
                                           char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    if (!config || !out_device)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID, "device_create: null argument");
    *out_device = NVMTL_N3D_HANDLE_NONE;
    if (config->abi_version != NVMTL_N3D_RUNTIME_ABI_VERSION)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "device_create: unsupported abi_version %u", (unsigned)config->abi_version);
    if (config->struct_size != (uint32_t)sizeof(nvmtl_n3d_device_config_t))
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "device_create: struct_size mismatch");
    if (config->flags != 0u || !n3d_reserved_zero(config->reserved))
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "device_create: flags/reserved must be zero");
    if (n3d_bytes_zero(&config->submit, sizeof(config->submit)) || !config->submit.submit)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "device_create: injected submit provider is required");
    nvmtl_n3d_status_t st = n3d_validate_ops_header(config->submit.abi_version,
                                                   config->submit.struct_size,
                                                   sizeof(nvmtl_n3d_submit_ops_t),
                                                   config->submit.reserved, "submit ops",
                                                   err, err_len);
    if (st != NVMTL_N3D_OK) return st;

    int plan_present = !n3d_plan_ops_absent(&config->plan);
    if (plan_present) {
        st = n3d_validate_ops_header(config->plan.abi_version, config->plan.struct_size,
                                     sizeof(nvmtl_n3d_plan_ops_t), config->plan.reserved,
                                     "plan ops", err, err_len);
        if (st != NVMTL_N3D_OK) return st;
        if ((config->plan.retain == NULL) != (config->plan.release == NULL))
            return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                           "plan ops: retain and release must be supplied together");
        if (config->plan.validate == NULL && config->plan.retain == NULL)
            return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                           "plan ops: table has no callbacks");
    }
    int resource_present = !n3d_resource_ops_absent(&config->resource);
    if (resource_present) {
        st = n3d_validate_ops_header(config->resource.abi_version, config->resource.struct_size,
                                     sizeof(nvmtl_n3d_resource_ops_t), config->resource.reserved,
                                     "resource ops", err, err_len);
        if (st != NVMTL_N3D_OK) return st;
        if ((config->resource.retain == NULL) != (config->resource.release == NULL))
            return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                           "resource ops: retain and release must be supplied together");
        if (config->resource.validate == NULL && config->resource.retain == NULL)
            return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                           "resource ops: table has no callbacks");
    }
    int notify_present = !n3d_notify_ops_absent(&config->notify);
    if (notify_present) {
        st = n3d_validate_ops_header(config->notify.abi_version, config->notify.struct_size,
                                     sizeof(nvmtl_n3d_notify_ops_t), config->notify.reserved,
                                     "notify ops", err, err_len);
        if (st != NVMTL_N3D_OK) return st;
        if (config->notify.on_terminal == NULL)
            return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                           "notify ops: on_terminal callback is required");
    }

    struct nvmtl_n3d_device *dev = (struct nvmtl_n3d_device *)calloc(1u, sizeof(*dev));
    if (!dev) return n3d_err(err, err_len, NVMTL_N3D_ERR_NOMEM, "device_create: out of memory");
    dev->submit = config->submit;
    if (plan_present) dev->plan = config->plan;
    if (resource_present) dev->resource = config->resource;
    if (notify_present) dev->notify = config->notify;
    dev->lost = 0;
    dev->lost_reason = NVMTL_N3D_OK;

    nvmtl_n3d_handle_t h = NVMTL_N3D_HANDLE_NONE;
    if (!n3d_slot_alloc((uint8_t)N3D_KIND_DEVICE, dev, &h)) {
        free(dev);
        return n3d_err(err, err_len, NVMTL_N3D_ERR_NOMEM,
                       "device_create: object handle slots exhausted");
    }
    dev->handle = h;
    *out_device = h;
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_device_destroy(nvmtl_n3d_device_handle_t device)
{
    n3d_lock();
    struct nvmtl_n3d_device *dev = NULL;
    nvmtl_n3d_status_t st = n3d_device_lookup(device, &dev);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    if (dev->in_call > 0u || dev->live_queues > 0u) {
        n3d_unlock();
        return NVMTL_N3D_ERR_BUSY;
    }
    n3d_slot_free(dev->handle);
    free(dev);
    n3d_unlock();
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_device_latch_lost(nvmtl_n3d_device_handle_t device,
                                               nvmtl_n3d_status_t reason)
{
    nvmtl_n3d_status_t parsed;
    if (!n3d_status_parse((int)reason, &parsed) || parsed == NVMTL_N3D_OK)
        return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_device *dev = NULL;
    nvmtl_n3d_status_t st = n3d_device_lookup(device, &dev);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    if (dev->lost) {
        n3d_unlock();
        return NVMTL_N3D_OK;
    }
    dev->in_call++;
    n3d_latch_lost_internal(dev, parsed);
    dev->in_call--;
    n3d_unlock();
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_device_lost_status(nvmtl_n3d_device_handle_t device,
                                                nvmtl_n3d_status_t *out_lost_status)
{
    if (!out_lost_status) return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_device *dev = NULL;
    nvmtl_n3d_status_t st = n3d_device_lookup(device, &dev);
    if (st == NVMTL_N3D_OK) *out_lost_status = dev->lost ? dev->lost_reason : NVMTL_N3D_OK;
    n3d_unlock();
    return st;
}

nvmtl_n3d_status_t nvmtl_n3d_device_stats(nvmtl_n3d_device_handle_t device,
                                          nvmtl_n3d_stats_t *out_stats)
{
    if (!out_stats) return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_device *dev = NULL;
    nvmtl_n3d_status_t st = n3d_device_lookup(device, &dev);
    if (st == NVMTL_N3D_OK) *out_stats = dev->stats;
    n3d_unlock();
    return st;
}

/* ---- Queue API ------------------------------------------------------------------------------------------------- */

nvmtl_n3d_status_t nvmtl_n3d_queue_create(nvmtl_n3d_device_handle_t device,
                                          const nvmtl_n3d_queue_config_t *config,
                                          nvmtl_n3d_queue_handle_t *out_queue,
                                          char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    if (!config || !out_queue)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID, "queue_create: null argument");
    *out_queue = NVMTL_N3D_HANDLE_NONE;
    if (config->abi_version != NVMTL_N3D_RUNTIME_ABI_VERSION)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "queue_create: unsupported abi_version %u", (unsigned)config->abi_version);
    if (config->struct_size != (uint32_t)sizeof(nvmtl_n3d_queue_config_t))
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID, "queue_create: struct_size mismatch");
    if (config->flags != 0u || !n3d_reserved_zero(config->reserved))
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "queue_create: flags/reserved must be zero");
    if (config->queue_kind != NVMTL_NATIVE_QUEUE_GFX &&
        config->queue_kind != NVMTL_NATIVE_QUEUE_COMPUTE)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID, "queue_create: invalid queue_kind");
    uint32_t max_inflight = config->max_in_flight;
    if (max_inflight == 0u) max_inflight = NVMTL_N3D_DEFAULT_MAX_IN_FLIGHT;
    if (max_inflight > NVMTL_N3D_MAX_IN_FLIGHT_LIMIT)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID,
                       "queue_create: max_in_flight out of range");

    n3d_lock();
    struct nvmtl_n3d_device *dev = NULL;
    nvmtl_n3d_status_t st = n3d_device_lookup(device, &dev);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return n3d_err(err, err_len, st, "queue_create: %s device handle",
                       nvmtl_n3d_status_name(st));
    }
    if (dev->lost) {
        n3d_unlock();
        return n3d_err(err, err_len, dev->lost_reason, "queue_create: device is lost");
    }
    struct nvmtl_n3d_queue *q = (struct nvmtl_n3d_queue *)calloc(1u, sizeof(*q));
    if (!q) {
        n3d_unlock();
        return n3d_err(err, err_len, NVMTL_N3D_ERR_NOMEM, "queue_create: out of memory");
    }
    q->pending = (n3d_pending_t *)calloc((size_t)max_inflight, sizeof(n3d_pending_t));
    if (!q->pending) {
        free(q);
        n3d_unlock();
        return n3d_err(err, err_len, NVMTL_N3D_ERR_NOMEM, "queue_create: out of memory");
    }
    q->device = dev;
    q->device_handle = device;
    q->queue_kind = config->queue_kind;
    q->max_in_flight = max_inflight;
    q->prev = NULL;
    q->next = dev->queues_head;
    if (dev->queues_head) dev->queues_head->prev = q;
    dev->queues_head = q;

    nvmtl_n3d_handle_t h = NVMTL_N3D_HANDLE_NONE;
    if (!n3d_slot_alloc((uint8_t)N3D_KIND_QUEUE, q, &h)) {
        dev->queues_head = q->next;
        if (q->next) q->next->prev = NULL;
        free(q->pending);
        free(q);
        n3d_unlock();
        return n3d_err(err, err_len, NVMTL_N3D_ERR_NOMEM,
                       "queue_create: object handle slots exhausted");
    }
    q->handle = h;
    dev->live_queues++;
    dev->stats.queues_created++;
    *out_queue = h;
    n3d_unlock();
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_queue_destroy(nvmtl_n3d_queue_handle_t queue)
{
    n3d_lock();
    struct nvmtl_n3d_queue *q = NULL;
    nvmtl_n3d_status_t st = n3d_queue_lookup(queue, &q);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    if (q->in_call > 0u || q->count > 0u || q->live_cmdbufs > 0u) {
        n3d_unlock();
        return NVMTL_N3D_ERR_BUSY;
    }
    struct nvmtl_n3d_device *dev = q->device;
    if (q->prev) q->prev->next = q->next; else dev->queues_head = q->next;
    if (q->next) q->next->prev = q->prev;
    if (dev->live_queues > 0u) dev->live_queues--;
    n3d_slot_free(q->handle);
    free(q->pending);
    free(q);
    n3d_unlock();
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_queue_get_id(nvmtl_n3d_queue_handle_t queue,
                                          nvmtl_n3d_queue_id_t *out_id)
{
    if (!out_id) return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_queue *q = NULL;
    nvmtl_n3d_status_t st = n3d_queue_lookup(queue, &q);
    if (st == NVMTL_N3D_OK) *out_id = (nvmtl_n3d_queue_id_t)q->handle;
    n3d_unlock();
    return st;
}

nvmtl_n3d_status_t nvmtl_n3d_queue_info(nvmtl_n3d_queue_handle_t queue,
                                        nvmtl_n3d_queue_info_t *out_info)
{
    if (!out_info) return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_queue *q = NULL;
    nvmtl_n3d_status_t st = n3d_queue_lookup(queue, &q);
    if (st == NVMTL_N3D_OK) {
        memset(out_info, 0, sizeof(*out_info));
        out_info->queue_id = (nvmtl_n3d_queue_id_t)q->handle;
        out_info->queue_kind = q->queue_kind;
        out_info->max_in_flight = q->max_in_flight;
        out_info->in_flight = q->count;
        out_info->last_submitted_seq = q->last_submitted_seq;
        out_info->last_completed_seq = q->last_completed_seq;
        out_info->submitted_count = q->submitted_count;
        out_info->completed_count = q->completed_count;
        out_info->failed_count = q->failed_count;
        out_info->rejected_commit_count = q->rejected_commit_count;
    }
    n3d_unlock();
    return st;
}

nvmtl_n3d_status_t nvmtl_n3d_queue_complete(nvmtl_n3d_queue_handle_t queue,
                                            nvmtl_n3d_submit_seq_t seq,
                                            nvmtl_n3d_status_t status)
{
    nvmtl_n3d_status_t parsed;
    if (!n3d_status_parse((int)status, &parsed)) return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_queue *q = NULL;
    nvmtl_n3d_status_t st = n3d_queue_lookup(queue, &q);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    struct nvmtl_n3d_device *dev = q->device;
    if (seq == 0u) {
        dev->stats.completions_rejected++;
        n3d_unlock();
        return NVMTL_N3D_ERR_INVALID;
    }
    nvmtl_n3d_submit_seq_t expected = q->last_completed_seq + 1u;
    if (q->count == 0u || seq != expected) {
        dev->stats.completions_rejected++;
        n3d_unlock();
        return NVMTL_N3D_ERR_STATE;
    }
    n3d_pending_t ent = q->pending[q->head];
    if (ent.seq != seq || ent.cb == NULL) {
        dev->stats.completions_rejected++;
        n3d_unlock();
        return NVMTL_N3D_ERR_STATE;
    }
    q->head = (q->head + 1u) % q->max_in_flight;
    q->count--;
    q->last_completed_seq = seq;
    dev->stats.completions_accepted++;
    if (parsed == NVMTL_N3D_OK) q->completed_count++; else q->failed_count++;

    q->in_call++;
    dev->in_call++;
    struct nvmtl_n3d_cmdbuf *cb = ent.cb;
    n3d_cb_pin(cb);
    nvmtl_n3d_submission_id_t id;
    id.queue_id = q->handle;
    id.seq = seq;
    n3d_cb_finish_terminal(dev, cb, ent.cb_handle, &id, parsed);
    n3d_cb_unpin(cb);
    if (parsed == NVMTL_N3D_ERR_DEVICE_LOST)
        n3d_latch_lost_internal(dev, parsed);
    dev->in_call--;
    q->in_call--;
    n3d_unlock();
    return NVMTL_N3D_OK;
}

/* ---- Command buffer API ---------------------------------------------------------------------------------------- */

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_create(nvmtl_n3d_queue_handle_t queue,
                                           uint32_t flags,
                                           nvmtl_n3d_cmdbuf_handle_t *out_cmdbuf,
                                           char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    if (!out_cmdbuf)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID, "cmdbuf_create: null argument");
    *out_cmdbuf = NVMTL_N3D_HANDLE_NONE;
    if (flags != 0u)
        return n3d_err(err, err_len, NVMTL_N3D_ERR_INVALID, "cmdbuf_create: flags must be zero");

    n3d_lock();
    struct nvmtl_n3d_queue *q = NULL;
    nvmtl_n3d_status_t st = n3d_queue_lookup(queue, &q);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return n3d_err(err, err_len, st, "cmdbuf_create: %s queue handle",
                       nvmtl_n3d_status_name(st));
    }
    struct nvmtl_n3d_device *dev = q->device;
    if (dev->lost) {
        n3d_unlock();
        return n3d_err(err, err_len, dev->lost_reason, "cmdbuf_create: device is lost");
    }
    struct nvmtl_n3d_cmdbuf *cb = (struct nvmtl_n3d_cmdbuf *)calloc(1u, sizeof(*cb));
    if (!cb) {
        n3d_unlock();
        return n3d_err(err, err_len, NVMTL_N3D_ERR_NOMEM, "cmdbuf_create: out of memory");
    }
    cb->queue = q;
    cb->queue_handle = q->handle;
    cb->state = NVMTL_N3D_CMDBUF_STATE_CREATED;
    cb->sticky_status = NVMTL_N3D_OK;
    nvmtl_n3d_handle_t h = NVMTL_N3D_HANDLE_NONE;
    if (!n3d_slot_alloc((uint8_t)N3D_KIND_CMDBUF, cb, &h)) {
        free(cb);
        n3d_unlock();
        return n3d_err(err, err_len, NVMTL_N3D_ERR_NOMEM,
                       "cmdbuf_create: object handle slots exhausted");
    }
    cb->handle = h;
    q->live_cmdbufs++;
    dev->stats.cmdbufs_created++;
    *out_cmdbuf = h;
    n3d_unlock();
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_destroy(nvmtl_n3d_cmdbuf_handle_t cmdbuf)
{
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    n3d_cb_pin(cb);
    struct nvmtl_n3d_queue *q = cb->queue;
    struct nvmtl_n3d_device *dev = q->device;
    q->in_call++;
    n3d_slot_free(cb->handle);
    if (q->live_cmdbufs > 0u) q->live_cmdbufs--;
    cb->destroyed = 1;
    if (!cb->pending) n3d_cb_release_refs(dev, cb);
    n3d_cb_unpin(cb);
    q->in_call--;
    n3d_unlock();
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_begin(nvmtl_n3d_cmdbuf_handle_t cmdbuf)
{
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    n3d_cb_pin(cb);
    struct nvmtl_n3d_device *dev = cb->queue->device;
    if (dev->lost) {
        st = dev->lost_reason;
    } else if (cb->state != NVMTL_N3D_CMDBUF_STATE_CREATED) {
        st = NVMTL_N3D_ERR_STATE;
    } else {
        cb->state = NVMTL_N3D_CMDBUF_STATE_RECORDING;
        st = NVMTL_N3D_OK;
    }
    n3d_cb_unpin(cb);
    n3d_unlock();
    return st;
}

static void n3d_cb_poison(struct nvmtl_n3d_cmdbuf *cb, nvmtl_n3d_status_t status)
{
    if (cb->sticky_status == NVMTL_N3D_OK && status != NVMTL_N3D_OK)
        cb->sticky_status = status;
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_record(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                           const nvmtl_n3d_record_desc_t *desc)
{
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    n3d_cb_pin(cb);
    if (cb->state != NVMTL_N3D_CMDBUF_STATE_RECORDING) {
        n3d_cb_unpin(cb);
        n3d_unlock();
        return NVMTL_N3D_ERR_STATE;
    }
    if (cb->sticky_status != NVMTL_N3D_OK) {
        st = cb->sticky_status;
        n3d_cb_unpin(cb);
        n3d_unlock();
        return st;
    }
    struct nvmtl_n3d_queue *q = cb->queue;
    struct nvmtl_n3d_device *dev = q->device;
    if (dev->lost) {
        st = dev->lost_reason;
        n3d_cb_unpin(cb);
        n3d_unlock();
        return st;
    }

    if (!desc || desc->abi_version != NVMTL_N3D_RECORD_ABI_VERSION ||
        desc->struct_size != (uint32_t)sizeof(nvmtl_n3d_record_desc_t) ||
        !n3d_reserved_zero(desc->reserved)) {
        st = NVMTL_N3D_ERR_INVALID;
        n3d_cb_poison(cb, st);
        n3d_cb_unpin(cb);
        n3d_unlock();
        return st;
    }
    if (!nvmtl_n3d_plan_handle_is_valid(desc->plan) ||
        (desc->resource_count > 0u && desc->resources == NULL)) {
        st = NVMTL_N3D_ERR_INVALID;
        n3d_cb_poison(cb, st);
        n3d_cb_unpin(cb);
        n3d_unlock();
        return st;
    }
    if (cb->record_count >= NVMTL_N3D_MAX_RECORDS ||
        desc->resource_count > NVMTL_N3D_MAX_RESOURCES ||
        cb->resource_total > NVMTL_N3D_MAX_RESOURCES - desc->resource_count) {
        st = NVMTL_N3D_ERR_OVERFLOW;
        n3d_cb_poison(cb, st);
        n3d_cb_unpin(cb);
        n3d_unlock();
        return st;
    }
    for (uint32_t i = 0u; i < desc->resource_count; i++) {
        if (!nvmtl_n3d_resource_handle_is_valid(desc->resources[i])) {
            st = NVMTL_N3D_ERR_INVALID;
            n3d_cb_poison(cb, st);
            n3d_cb_unpin(cb);
            n3d_unlock();
            return st;
        }
    }

    if (dev->plan.validate) {
        char perr[128];
        perr[0] = '\0';
        int rc = dev->plan.validate(dev->plan.ctx, desc->plan, q->queue_kind, perr, sizeof(perr));
        if (rc != 0) {
            st = NVMTL_N3D_ERR_UNSUPPORTED;
            n3d_cb_poison(cb, st);
            n3d_cb_unpin(cb);
            n3d_unlock();
            return st;
        }
    }
    if (dev->resource.validate) {
        for (uint32_t i = 0u; i < desc->resource_count; i++) {
            int rc = dev->resource.validate(dev->resource.ctx, desc->resources[i]);
            if (rc != 0) {
                st = n3d_cb_error(rc, NVMTL_N3D_ERR_STALE);
                n3d_cb_poison(cb, st);
                n3d_cb_unpin(cb);
                n3d_unlock();
                return st;
            }
        }
    }

    int plan_retained = 0;
    if (dev->plan.retain) {
        int rc = dev->plan.retain(dev->plan.ctx, desc->plan);
        if (rc != 0) {
            st = n3d_cb_error(rc, NVMTL_N3D_ERR_INVALID);
            n3d_cb_poison(cb, st);
            n3d_cb_unpin(cb);
            n3d_unlock();
            return st;
        }
        plan_retained = 1;
        dev->stats.plans_retained++;
    }

    uint32_t retained_res = 0u;
    if (dev->resource.retain) {
        for (uint32_t i = 0u; i < desc->resource_count; i++) {
            int rc = dev->resource.retain(dev->resource.ctx, desc->resources[i]);
            if (rc != 0) {
                st = n3d_cb_error(rc, NVMTL_N3D_ERR_INVALID);
                if (dev->resource.release) {
                    for (uint32_t j = 0u; j < retained_res; j++) {
                        dev->resource.release(dev->resource.ctx, desc->resources[j]);
                        dev->stats.resources_released++;
                    }
                }
                if (plan_retained) {
                    if (dev->plan.release) {
                        dev->plan.release(dev->plan.ctx, desc->plan);
                        dev->stats.plans_released++;
                    }
                }
                n3d_cb_poison(cb, st);
                n3d_cb_unpin(cb);
                n3d_unlock();
                return st;
            }
            retained_res++;
            dev->stats.resources_retained++;
        }
    }

    uint32_t start = cb->resource_total;
    for (uint32_t i = 0u; i < desc->resource_count; i++) {
        cb->resources[start + i] = desc->resources[i];
        cb->resource_retained[start + i] = (dev->resource.retain != NULL) ? 1u : 0u;
    }
    cb->resource_total += desc->resource_count;
    n3d_record_t *rec = &cb->records[cb->record_count];
    rec->plan = desc->plan;
    rec->payload = desc->payload;
    rec->resource_start = start;
    rec->resource_count = desc->resource_count;
    rec->plan_retained = (uint8_t)(plan_retained ? 1u : 0u);
    cb->record_count++;
    n3d_cb_unpin(cb);
    n3d_unlock();
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_fail(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                         nvmtl_n3d_status_t status)
{
    nvmtl_n3d_status_t parsed;
    if (!n3d_status_parse((int)status, &parsed) || parsed == NVMTL_N3D_OK)
        return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st == NVMTL_N3D_OK) {
        if (cb->state != NVMTL_N3D_CMDBUF_STATE_CREATED &&
            cb->state != NVMTL_N3D_CMDBUF_STATE_RECORDING &&
            cb->state != NVMTL_N3D_CMDBUF_STATE_RECORDED) {
            st = NVMTL_N3D_ERR_STATE;
        } else {
            n3d_cb_poison(cb, parsed);
            st = NVMTL_N3D_OK;
        }
    }
    n3d_unlock();
    return st;
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_end(nvmtl_n3d_cmdbuf_handle_t cmdbuf)
{
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    if (cb->state != NVMTL_N3D_CMDBUF_STATE_RECORDING) {
        n3d_unlock();
        return NVMTL_N3D_ERR_STATE;
    }
    if (cb->sticky_status != NVMTL_N3D_OK) {
        st = cb->sticky_status;
        cb->state = NVMTL_N3D_CMDBUF_STATE_RECORDED;
        n3d_unlock();
        return st;
    }
    if (cb->record_count == 0u) {
        n3d_unlock();
        return NVMTL_N3D_ERR_STATE;
    }
    cb->state = NVMTL_N3D_CMDBUF_STATE_RECORDED;
    n3d_unlock();
    return NVMTL_N3D_OK;
}

static void n3d_completion_trampoline(void *ctx, nvmtl_n3d_queue_id_t queue_id,
                                      nvmtl_n3d_submit_seq_t seq, int status)
{
    (void)ctx;
    nvmtl_n3d_status_t parsed;
    if (!n3d_status_parse(status, &parsed)) parsed = NVMTL_N3D_ERR_TRANSPORT;
    (void)nvmtl_n3d_queue_complete((nvmtl_n3d_queue_handle_t)queue_id, seq, parsed);
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_commit(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                           nvmtl_n3d_submission_id_t *out_id)
{
    if (out_id) {
        out_id->queue_id = 0u;
        out_id->seq = 0u;
    }
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st != NVMTL_N3D_OK) {
        n3d_unlock();
        return st;
    }
    n3d_cb_pin(cb);
    struct nvmtl_n3d_queue *q = cb->queue;
    struct nvmtl_n3d_device *dev = q->device;

    if (cb->state != NVMTL_N3D_CMDBUF_STATE_RECORDED) {
        dev->stats.commits_rejected_state++;
        q->rejected_commit_count++;
        n3d_cb_unpin(cb);
        n3d_unlock();
        return NVMTL_N3D_ERR_STATE;
    }

    if (cb->sticky_status != NVMTL_N3D_OK || dev->lost ||
        q->last_submitted_seq == UINT64_MAX || q->count >= q->max_in_flight) {
        if (q->count >= q->max_in_flight && cb->sticky_status == NVMTL_N3D_OK && !dev->lost &&
            q->last_submitted_seq != UINT64_MAX) {
            dev->stats.commits_rejected_busy++;
            q->rejected_commit_count++;
            n3d_cb_unpin(cb);
            n3d_unlock();
            return NVMTL_N3D_ERR_BUSY;
        }
        st = NVMTL_N3D_OK;
        if (cb->sticky_status != NVMTL_N3D_OK) st = cb->sticky_status;
        else if (dev->lost) { st = dev->lost_reason; dev->stats.commits_rejected_lost++; }
        else if (q->last_submitted_seq == UINT64_MAX) st = NVMTL_N3D_ERR_OVERFLOW;
        q->in_call++;
        dev->in_call++;
        nvmtl_n3d_submission_id_t fail_id;
        fail_id.queue_id = q->handle;
        fail_id.seq = 0u;
        n3d_cb_finish_terminal(dev, cb, cb->handle, &fail_id, st);
        dev->in_call--;
        q->in_call--;
        n3d_cb_unpin(cb);
        n3d_unlock();
        return st;
    }

    nvmtl_n3d_submit_seq_t seq = q->last_submitted_seq + 1u;
    nvmtl_n3d_submit_entry_t entries[NVMTL_N3D_MAX_RECORDS];
    for (uint32_t i = 0u; i < cb->record_count; i++) {
        entries[i].plan = cb->records[i].plan;
        entries[i].payload = cb->records[i].payload;
        entries[i].resource_count = cb->records[i].resource_count;
        entries[i].resources = cb->records[i].resource_count
                                   ? &cb->resources[cb->records[i].resource_start]
                                   : NULL;
        entries[i].reserved = 0u;
    }
    nvmtl_n3d_submit_request_t req;
    memset(&req, 0, sizeof(req));
    req.abi_version = NVMTL_N3D_SUBMIT_REQUEST_ABI_VERSION;
    req.struct_size = (uint32_t)sizeof(req);
    req.queue_id = (nvmtl_n3d_queue_id_t)q->handle;
    req.seq = seq;
    req.queue_kind = q->queue_kind;
    req.cmdbuf = cb->handle;
    req.entries = entries;
    req.entry_count = cb->record_count;
    req.completion_ctx = NULL;
    req.completion_cb = n3d_completion_trampoline;

    q->in_call++;
    dev->in_call++;
    uint32_t tail = (q->head + q->count) % q->max_in_flight;
    q->pending[tail].seq = seq;
    q->pending[tail].cb_handle = cb->handle;
    q->pending[tail].cb = cb;
    q->count++;
    q->last_submitted_seq = seq;
    cb->state = NVMTL_N3D_CMDBUF_STATE_COMMITTED;
    cb->pending = 1;
    cb->submission.queue_id = (nvmtl_n3d_queue_id_t)q->handle;
    cb->submission.seq = seq;
    dev->stats.submit_calls++;

    int rc = dev->submit.submit(dev->submit.ctx, &req);
    if (rc == 0) {
        dev->stats.commits_accepted++;
        q->submitted_count++;
        if (out_id) {
            out_id->queue_id = (nvmtl_n3d_queue_id_t)q->handle;
            out_id->seq = seq;
        }
        dev->in_call--;
        q->in_call--;
        n3d_cb_unpin(cb);
        n3d_unlock();
        return NVMTL_N3D_OK;
    }

    st = n3d_cb_error(rc, NVMTL_N3D_ERR_TRANSPORT);
    dev->stats.submit_failures++;
    if (cb->state == NVMTL_N3D_CMDBUF_STATE_COMMITTED && cb->pending) {
        if (q->count > 0u) {
            uint32_t tail_idx = (q->head + q->count - 1u) % q->max_in_flight;
            if (q->pending[tail_idx].cb == cb && q->pending[tail_idx].seq == seq) {
                q->count--;
                q->last_submitted_seq = seq - 1u;
                q->pending[tail_idx].cb = NULL;
                q->pending[tail_idx].cb_handle = NVMTL_N3D_HANDLE_NONE;
                q->pending[tail_idx].seq = 0u;
            }
        }
        nvmtl_n3d_submission_id_t fail_id;
        fail_id.queue_id = (nvmtl_n3d_queue_id_t)q->handle;
        fail_id.seq = 0u;
        n3d_cb_finish_terminal(dev, cb, cb->handle, &fail_id, st);
        if (st == NVMTL_N3D_ERR_DEVICE_LOST)
            n3d_latch_lost_internal(dev, st);
    } else {
        /* Provider synchronously completed the submission and also returned failure. Keep the terminal
         * completion outcome; only report the callback error to the caller. */
    }
    dev->in_call--;
    q->in_call--;
    n3d_cb_unpin(cb);
    n3d_unlock();
    return st;
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_state(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                          nvmtl_n3d_cmdbuf_state_t *out_state)
{
    if (!out_state) return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st == NVMTL_N3D_OK) *out_state = cb->state;
    n3d_unlock();
    return st;
}

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_status(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                           nvmtl_n3d_status_t *out_status)
{
    if (!out_status) return NVMTL_N3D_ERR_INVALID;
    n3d_lock();
    struct nvmtl_n3d_cmdbuf *cb = NULL;
    nvmtl_n3d_status_t st = n3d_cmdbuf_lookup(cmdbuf, &cb);
    if (st == NVMTL_N3D_OK) *out_status = cb->sticky_status;
    n3d_unlock();
    return st;
}
