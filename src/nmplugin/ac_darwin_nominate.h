/*
 * ac_darwin_nominate.h — selector-23 host-import nomination state machine (Mesa side).
 *
 * The Metal plugin EXPORTs an IOSurface plane through selector 23 and then asks RADV to import the surface's own
 * pages as host memory. This header pairs the canonical Shared BO with exactly ONE import attempt and reports what
 * that attempt actually produced, so the plugin never assumes a wrap it did not get:
 *
 *   publish(ptr,size,handle,connection,epoch) -> token      (plugin, immediately before vkAllocateMemory)
 *   consume(ptr,size) -> token,handle,connection,epoch      (acd_create_bo_from_user_mem, same thread)
 *   report(token, ..., wrapped)                             (after the wrapper exists, or the fallback is chosen)
 *   result(token) -> handle,connection,epoch,wrapped        (plugin, after the import call returned)
 *
 * Rules the state machine enforces, and the offline stand-in test pins:
 *   - A nomination is consumed only by the thread that published it, and only for the identical (pointer, size).
 *     An import on another thread (or of another range) never wraps someone else's grant.
 *   - Publishing a new nomination supersedes any pending one. The superseded nominator sees no result and must
 *     treat its import as an ordinary Host BO; it may not claim or retire the other grant.
 *   - A result exists only when the import actually consumed the token. `wrapped` is 1 only when a wrapper for
 *     exactly that kext handle was installed in the core's Bo table; a duplicate view, an out-of-range handle or a
 *     failed allocation reports 0 (fallback), never "assume wrapped".
 *   - Tokens are never reused, so a stale query cannot read a newer nomination's result.
 *
 * This file is compiled by Mesa (ac_darwin_drm.c) and, unchanged, by the offline CPU stand-in test. The Mesa patch
 * installs an identical copy; tools check that the two are byte-for-byte the same.
 */
#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ACD_NOMINATE_RESULTS 16u

struct acd_nominate_pending {
    bool used;
    uint64_t token;
    pthread_t thread;
    const void *ptr;
    uint64_t size;
    uint32_t handle;
    uint64_t connection;
    uint64_t epoch;
};

struct acd_nominate_answer {
    bool used;
    bool wrapped;
    uint64_t token;
    uint32_t handle;
    uint64_t connection;
    uint64_t epoch;
};

struct acd_nominate_state {
    pthread_mutex_t lock;
    uint64_t next_token;
    uint32_t next_result;
    struct acd_nominate_pending pending;
    struct acd_nominate_answer results[ACD_NOMINATE_RESULTS];
};

#define ACD_NOMINATE_STATE_INIT { PTHREAD_MUTEX_INITIALIZER }

static inline void acd_nominate_init(struct acd_nominate_state *s) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    pthread_mutex_init(&s->lock, NULL);
}

static inline void acd_nominate_fini(struct acd_nominate_state *s) {
    if (!s) return;
    pthread_mutex_destroy(&s->lock);
}

/* 1 only for a handle the core's Bo table can index (handles are 1..limit-1; 0 is never valid). */
static inline int acd_nominate_handle_fits(uint32_t handle, uint32_t limit) {
    return handle != 0 && limit != 0 && handle < limit;
}

/* Publish one nomination and return its token (0 on a bad argument). Supersedes any pending nomination. */
static inline uint64_t acd_nominate_publish(struct acd_nominate_state *s, const void *ptr, uint64_t size,
                                            uint32_t handle, uint64_t connection, uint64_t epoch) {
    if (!s || !ptr || !size || !handle) return 0;
    pthread_mutex_lock(&s->lock);
    if (++s->next_token == 0) s->next_token = 1;   /* tokens are never 0 */
    const uint64_t token = s->next_token;
    s->pending.used = true;
    s->pending.token = token;
    s->pending.thread = pthread_self();
    s->pending.ptr = ptr;
    s->pending.size = size;
    s->pending.handle = handle;
    s->pending.connection = connection;
    s->pending.epoch = epoch;
    pthread_mutex_unlock(&s->lock);
    return token;
}

/* Withdraw this token if it is still pending. A consumed or superseded token is already gone. */
static inline void acd_nominate_withdraw(struct acd_nominate_state *s, uint64_t token) {
    if (!s || !token) return;
    pthread_mutex_lock(&s->lock);
    if (s->pending.used && s->pending.token == token) {
        memset(&s->pending, 0, sizeof s->pending);
    }
    pthread_mutex_unlock(&s->lock);
}

/* The import side asks to consume the pending nomination for exactly this range. Only the publishing thread can
 * consume it. Outputs stay 0 when nothing matches; the nomination (if any) remains pending in that case. */
static inline void acd_nominate_consume(struct acd_nominate_state *s, const void *ptr, uint64_t size,
                                        uint64_t *tokenOut, uint32_t *handleOut, uint64_t *connectionOut,
                                        uint64_t *epochOut) {
    if (tokenOut) *tokenOut = 0;
    if (handleOut) *handleOut = 0;
    if (connectionOut) *connectionOut = 0;
    if (epochOut) *epochOut = 0;
    if (!s || !ptr || !size) return;
    pthread_mutex_lock(&s->lock);
    if (s->pending.used && s->pending.ptr == ptr && s->pending.size == size &&
        pthread_equal(s->pending.thread, pthread_self())) {
        if (tokenOut) *tokenOut = s->pending.token;
        if (handleOut) *handleOut = s->pending.handle;
        if (connectionOut) *connectionOut = s->pending.connection;
        if (epochOut) *epochOut = s->pending.epoch;
        memset(&s->pending, 0, sizeof s->pending);
    }
    pthread_mutex_unlock(&s->lock);
}

/* Record what the consuming import actually did. `wrapped` is 1 only when the wrapper installed in the Bo table
 * carries exactly `handle`; every other outcome (duplicate view, bad handle, allocation failure) reports 0. */
static inline void acd_nominate_report(struct acd_nominate_state *s, uint64_t token, uint32_t handle,
                                       uint64_t connection, uint64_t epoch, int wrapped) {
    if (!s || !token) return;
    pthread_mutex_lock(&s->lock);
    struct acd_nominate_answer *a = &s->results[s->next_result];
    a->used = true;
    a->wrapped = wrapped != 0;
    a->token = token;
    a->handle = handle;
    a->connection = connection;
    a->epoch = epoch;
    s->next_result = (s->next_result + 1u) % ACD_NOMINATE_RESULTS;
    pthread_mutex_unlock(&s->lock);
}

/* The nominator reads (and clears) its answer. 0: found (wrapped may be 0); 1: no answer (superseded, withdrawn, or
 * the import never consumed it); -1: bad argument. */
static inline int acd_nominate_result(struct acd_nominate_state *s, uint64_t token, uint32_t *handleOut,
                                      uint64_t *connectionOut, uint64_t *epochOut, int *wrappedOut) {
    if (handleOut) *handleOut = 0;
    if (connectionOut) *connectionOut = 0;
    if (epochOut) *epochOut = 0;
    if (wrappedOut) *wrappedOut = 0;
    if (!s || !token) return -1;
    int found = 0;
    pthread_mutex_lock(&s->lock);
    for (uint32_t i = 0; i < ACD_NOMINATE_RESULTS; i++) {
        struct acd_nominate_answer *a = &s->results[i];
        if (!a->used || a->token != token) continue;
        if (handleOut) *handleOut = a->handle;
        if (connectionOut) *connectionOut = a->connection;
        if (epochOut) *epochOut = a->epoch;
        if (wrappedOut) *wrappedOut = a->wrapped ? 1 : 0;
        a->used = false;
        found = 1;
        break;
    }
    pthread_mutex_unlock(&s->lock);
    return found ? 0 : 1;
}
