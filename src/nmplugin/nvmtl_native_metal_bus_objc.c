/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_metal_bus_objc.c - Item 205 (Wave 7C / P10-2): production
 * transport wiring and the real ObjC-to-bus encode bridge for the unified
 * opt-in Native Metal execution bus.
 *
 * Two responsibilities, both strictly default-OFF and fail-closed:
 *
 *   1. Transport wiring. nvmtl_native_bus_objc_production_wire() borrows the
 *      PhxBringup ('N48N') connection that RADV already owns (nvmtl_ss_connection()),
 *      or an explicitly supplied one, or an injected offline nvmtl_phx_iokit_ops
 *      vtable, and configures the resulting nvmtl_native_transport_ops into the
 *      unified bus through nvmtl_native_bus_objc_configure_transport_raw(). It
 *      never opens a service of its own on the RADV-borrowed path and never runs
 *      unless NVMTL_BACKEND=native. Teardown is installed as a hook so
 *      nvmtl_native_metal_bus.c (pure C11, zero IOKit) stays transport-free.
 *
 *   2. Encode bridge. Every ObjC gate that used to classify supported=0 now
 *      calls one of the nvmtl_native_bus_objc_encode_*() entry points with the
 *      real Metal arguments. A fully backed, valid operation is recorded into a
 *      per-command-buffer bus session and returns NATIVE_OK; anything not
 *      natively representable returns PASSTHROUGH so the untouched RADV path
 *      runs; invalid or quarantined operations return REJECT (strict mode turns
 *      unsupported into REJECT as well). Sessions are committed only when
 *      NVMTL_NATIVE_BUS_TAKEOVER=1; otherwise they are discarded at finish, so
 *      RADV remains authoritative and nothing executes twice.
 *
 * Pure C11. Zero Vulkan, zero RADV, zero Metal. The only IOKit calls reachable
 * from here are inside nvmtl_native_phx_transport.c behind its explicit system
 * opt-in, and no test enables them.
 */
#include "nvmtl_native_metal_bus_objc.h"

#include "nvmtl_native_argbuf.h"
#include "nvmtl_native_funcconst.h"
#include "nvmtl_native_isa_cache.h"
#include "nvmtl_native_metal_bus.h"
#include "nvmtl_native_phx_transport.h"
#include "nvmtl_native_present_iosurface.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Hooks owned by nvmtl_native_metal_bus.c ---------------------------------------------------------------- */

void nvmtl_native_bus_objc_set_teardown_hook(void (*fn)(void));
void nvmtl_native_bus_objc_set_diag_hook(void (*fn)(nvmtl_native_bus_objc_diag *));
nvmtl_native_bus *nvmtl_native_bus_objc_bus_borrow(void);

/* RADV's adopted N48N connection (nvmtl_surf_share.c). Weak default so the pure-C
 * offline link (bus + PhxBringup transport only) resolves it to 0; the plugin bundle's
 * strong definition in nvmtl_surf_share.c overrides it. */
__attribute__((weak)) uint64_t nvmtl_ss_connection(void) { return 0ull; }

/* ---- Limits -------------------------------------------------------------------------------------------------- */

#define NVMTL_OBJC_BUS_MAX_SESSIONS 64
#define NVMTL_OBJC_BUS_MAX_SYNC     64
#define NVMTL_OBJC_BUS_MAX_HEAPS    16
#define NVMTL_OBJC_BUS_MAX_ENC      16
#define NVMTL_OBJC_BUS_MAX_BINDS    16
#define NVMTL_OBJC_BUS_ENC_BYTES    4096u
#define NVMTL_OBJC_BUS_HEAP_MAX_ALLOCS 64u

typedef struct {
    int                         used;
    void                       *token;
    nvmtl_native_bus           *bus;
    nvmtl_native_bus_cmdbuf    *cb;
    nvmtl_native_queue_kind     queue;
    int                         shadow_only; /* recorded but not semantically complete for takeover */
    uint64_t                    ops;
} objc_session;

typedef struct {
    int      used;
    void    *token;
    int      is_fence;
    uint32_t id;
    uint64_t gpu_va;
} objc_sync_slot;

typedef struct {
    int      used;
    void    *token;
    uint64_t handle;
    uint64_t size;
    uint32_t allocs;
    uint32_t last_alloc;
} objc_heap_slot;

typedef struct {
    uint32_t arg_index;
    uint64_t res_handle;
    uint64_t offset;
    uint64_t size;
    uint32_t stride;
} objc_bind;

typedef struct {
    int                          used;
    void                        *token;
    nvmtl_argbuf_layout_t       *layout;
    nvmtl_argbuf_encoder_t      *enc;
    void                        *storage;
    uint64_t                     gpu_va;
    objc_bind                    binds[NVMTL_OBJC_BUS_MAX_BINDS];
    uint32_t                     n_binds;
} objc_enc_slot;

typedef struct {
    int      used;
    void    *token;
    uint64_t bo_res;
    nvmtl_counter_sample_buffer csb;
    uint32_t slots;
} objc_query_slot;

static pthread_mutex_t g_objc_wire_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_objc_wire_init_lock = PTHREAD_MUTEX_INITIALIZER;
static objc_session   g_objc_sessions[NVMTL_OBJC_BUS_MAX_SESSIONS];
static objc_sync_slot g_objc_sync[NVMTL_OBJC_BUS_MAX_SYNC];
static objc_heap_slot g_objc_heaps[NVMTL_OBJC_BUS_MAX_HEAPS];
static objc_enc_slot  g_objc_encs[NVMTL_OBJC_BUS_MAX_ENC];
static objc_query_slot g_objc_queries[NVMTL_OBJC_BUS_MAX_ENC];

static nvmtl_phx_transport *g_objc_phx_tr;
static int                  g_objc_phx_source = (int)NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE;
static uint64_t             g_objc_transport_failures;
static uint64_t             g_objc_sessions_opened;
static uint64_t             g_objc_sessions_committed;
static uint64_t             g_objc_sessions_discarded;

/* ---- Transport lifecycle -------------------------------------------------------------------------------------- */

static void objc_wire_teardown_locked(void)
{
    if (g_objc_phx_tr) {
        nvmtl_phx_transport_destroy(g_objc_phx_tr);
        g_objc_phx_tr = NULL;
    }
    g_objc_phx_source = (int)NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE;
    /* Per-device/bus lifetime diagnostics restart with the next device. */
    g_objc_transport_failures = 0;
    g_objc_sessions_opened = 0;
    g_objc_sessions_committed = 0;
    g_objc_sessions_discarded = 0;
    /* The bus (and every command buffer wrapper it owned) is already destroyed when this hook runs;
     * only release host-side encoder scratch here. */
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_ENC; i++) {
        if (!g_objc_encs[i].used) continue;
        if (g_objc_encs[i].enc) nvmtl_argbuf_encoder_destroy(g_objc_encs[i].enc);
        if (g_objc_encs[i].layout) nvmtl_argbuf_layout_destroy(g_objc_encs[i].layout);
        free(g_objc_encs[i].storage);
    }
    memset(g_objc_sessions, 0, sizeof(g_objc_sessions));
    memset(g_objc_sync, 0, sizeof(g_objc_sync));
    memset(g_objc_heaps, 0, sizeof(g_objc_heaps));
    memset(g_objc_encs, 0, sizeof(g_objc_encs));
    memset(g_objc_queries, 0, sizeof(g_objc_queries));
}

/* Installed into the bus bridge; runs after the bus and its command buffers are destroyed. */
static void objc_wire_teardown_hook(void)
{
    pthread_mutex_lock(&g_objc_wire_lock);
    objc_wire_teardown_locked();
    pthread_mutex_unlock(&g_objc_wire_lock);
}

static void objc_wire_diag_hook(nvmtl_native_bus_objc_diag *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_objc_wire_lock);
    out->transport_source = g_objc_phx_source;
    out->takeover_enabled = (getenv("NVMTL_NATIVE_BUS_TAKEOVER") &&
                             getenv("NVMTL_NATIVE_BUS_TAKEOVER")[0] == '1') ? 1 : 0;
    out->transport_failures = g_objc_transport_failures;
    out->sessions_opened = g_objc_sessions_opened;
    out->sessions_committed = g_objc_sessions_committed;
    out->sessions_discarded = g_objc_sessions_discarded;
    pthread_mutex_unlock(&g_objc_wire_lock);
}

int nvmtl_native_bus_objc_takeover_enabled(void)
{
    const char *e = getenv("NVMTL_NATIVE_BUS_TAKEOVER");
    return (e && e[0] == '1') ? 1 : 0;
}

static void objc_wire_note_failure(void)
{
    pthread_mutex_lock(&g_objc_wire_lock);
    g_objc_transport_failures++;
    pthread_mutex_unlock(&g_objc_wire_lock);
}

nvmtl_native_bus_objc_status nvmtl_native_bus_objc_production_wire(
    nvmtl_native_bus_objc_transport_source source,
    uint64_t borrowed_conn,
    int allow_system_iokit,
    uint64_t va_low_base_override,
    const void *iokit_ops,
    size_t iokit_ops_size)
{
    if (!nvmtl_native_bus_objc_is_enabled())
        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED;
    if (source < NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED ||
        source > NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT)
        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID;

    const int mock = (source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_MOCK_IOKIT ||
                      source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT);
    if (mock && (!iokit_ops || iokit_ops_size != sizeof(nvmtl_phx_iokit_ops)))
        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID;

    pthread_mutex_lock(&g_objc_wire_init_lock);

    nvmtl_native_bus_objc_transport_source resolved = source;
    uint64_t conn = borrowed_conn;
    int create_owned = (source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_SYSTEM ||
                        source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT) ? 1 : 0;
    int use_system = mock ? 0 : 1;

    if (source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED) {
        /* Borrow the N48N connection RADV already adopted; never open a second client while it exists. */
        if (!nvmtl_ss_connection) {
            pthread_mutex_unlock(&g_objc_wire_init_lock);
            return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_UNSUPPORTED;
        }
        conn = nvmtl_ss_connection();
        if (conn == 0ull) {
            /* No borrowed connection in this process (e.g. Metal-only probe before RADV surf-share):
             * open a cleanly owned transport when the explicit system-IOKit opt-in holds. */
            if (!allow_system_iokit) {
                pthread_mutex_unlock(&g_objc_wire_init_lock);
                return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_UNSUPPORTED;
            }
            resolved = NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_SYSTEM;
            create_owned = 1;
            use_system = 1;
        }
    } else if (source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_EXPLICIT_BORROWED) {
        if (conn == 0ull) {
            pthread_mutex_unlock(&g_objc_wire_init_lock);
            return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID;
        }
        use_system = 1;
    } else if (source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_SYSTEM) {
        if (!allow_system_iokit) {
            pthread_mutex_unlock(&g_objc_wire_init_lock);
            return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_UNSUPPORTED;
        }
        use_system = 1;
    }

    nvmtl_phx_transport_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (mock) {
        nvmtl_phx_iokit_ops io;
        memcpy(&io, iokit_ops, sizeof(io));
        nvmtl_phx_transport_config_init(&cfg, io);
    } else {
        nvmtl_phx_transport_config_init(&cfg, *nvmtl_phx_iokit_ops_system());
        cfg.allow_system_iokit = allow_system_iokit ? 1 : 0;
        /* Explicit process opt-in (NVMTL_BACKEND=native + allow_system_iokit): the production adapter
         * requires the system IOKit table to be enabled before any PhxBringup open/borrow call. */
        if (use_system && allow_system_iokit) nvmtl_phx_iokit_system_set_enabled(1);
    }

    nvmtl_phx_transport *tr = NULL;
    nvmtl_native_status tst;
    if (mock && !create_owned) {
        tst = nvmtl_phx_transport_create_borrowed_with_ops(&cfg, va_low_base_override, &tr);
    } else if (create_owned) {
        tst = nvmtl_phx_transport_create(&cfg, &tr);
    } else {
        tst = nvmtl_phx_transport_create_borrowed(conn, va_low_base_override,
                                                  use_system ? allow_system_iokit : 0, &tr);
    }
    if (tst != NVMTL_NATIVE_OK || !tr) {
        /* Fail closed: leave any previous working bus/transport untouched (or none on first init). */
        objc_wire_note_failure();
        pthread_mutex_unlock(&g_objc_wire_init_lock);
        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID;
    }

    nvmtl_native_transport_ops ops = nvmtl_phx_transport_ops(tr);
    /* Release session/encoder metadata bound to the previous bus. The previous transport stays alive
     * until configure_transport_raw() has built the new bus and destroyed the old bus (which frees
     * the old bus's BOs through the old transport's bo_free). */
    nvmtl_native_bus_objc_sessions_reset();
    const nvmtl_native_bus_objc_status cst =
        nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops));
    if (cst != NVMTL_NATIVE_BUS_OBJC_STATUS_OK) {
        nvmtl_phx_transport_destroy(tr);
        objc_wire_note_failure();
        pthread_mutex_unlock(&g_objc_wire_init_lock);
        return cst;
    }
    nvmtl_phx_transport *old_tr = NULL;
    pthread_mutex_lock(&g_objc_wire_lock);
    old_tr = g_objc_phx_tr;
    g_objc_phx_tr = tr;
    g_objc_phx_source = (int)resolved;
    pthread_mutex_unlock(&g_objc_wire_lock);
    /* The previous bus was destroyed by configure_transport_raw() before it returned OK, so the
     * previous transport can be released only now without leaving dangling ops in a live bus. */
    nvmtl_phx_transport_destroy(old_tr);
    pthread_mutex_unlock(&g_objc_wire_init_lock);
    return NVMTL_NATIVE_BUS_OBJC_STATUS_OK;
}

nvmtl_native_bus_objc_status nvmtl_native_bus_objc_device_init_with_phx(
    nvmtl_native_bus_objc_transport_source source,
    uint64_t borrowed_conn,
    int allow_system_iokit,
    uint64_t va_low_base_override,
    const void *iokit_ops,
    size_t iokit_ops_size)
{
    nvmtl_native_bus_objc_set_teardown_hook(objc_wire_teardown_hook);
    nvmtl_native_bus_objc_set_diag_hook(objc_wire_diag_hook);
    nvmtl_native_bus_objc_device_init();
    if (!nvmtl_native_bus_objc_is_enabled()) return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED;
    return nvmtl_native_bus_objc_production_wire(source, borrowed_conn, allow_system_iokit,
                                                 va_low_base_override, iokit_ops, iokit_ops_size);
}

/* ---- Session / sync / heap / encoder tables ------------------------------------------------------------------ */

static objc_session *objc_session_find_locked(void *token, nvmtl_native_queue_kind queue)
{
    if (!token) return NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_SESSIONS; i++) {
        if (g_objc_sessions[i].used && g_objc_sessions[i].token == token &&
            g_objc_sessions[i].queue == queue) return &g_objc_sessions[i];
    }
    return NULL;
}

/* Returns the session for (token, queue), opening a bus command buffer when needed. NULL means
 * "not representable right now" (bus inactive, capacity, or begin failure). One command buffer
 * may hold both a GFX and a COMPUTE session (a Metal command buffer records both kinds of work). */
static objc_session *objc_session_get(void *token, nvmtl_native_queue_kind queue)
{
    if (!token || !nvmtl_native_bus_objc_is_enabled()) return NULL;
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus) return NULL;

    pthread_mutex_lock(&g_objc_wire_lock);
    objc_session *s = objc_session_find_locked(token, queue);
    if (s) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return s;
    }
    objc_session *free_slot = NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_SESSIONS; i++) {
        if (!g_objc_sessions[i].used) { free_slot = &g_objc_sessions[i]; break; }
    }
    if (!free_slot) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return NULL;
    }
    nvmtl_native_bus_cmdbuf *cb = NULL;
    nvmtl_native_bus_decision dec;
    memset(&dec, 0, sizeof(dec));
    if (nvmtl_native_bus_cmdbuf_begin(bus, queue, &cb, &dec) != NVMTL_NATIVE_BUS_OK || !cb) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return NULL;
    }
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->used = 1;
    free_slot->token = token;
    free_slot->bus = bus;
    free_slot->cb = cb;
    free_slot->queue = queue;
    g_objc_sessions_opened++;
    pthread_mutex_unlock(&g_objc_wire_lock);
    return free_slot;
}

static objc_sync_slot *objc_sync_find_locked(void *token, int is_fence)
{
    if (!token) return NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_SYNC; i++) {
        if (g_objc_sync[i].used && g_objc_sync[i].token == token &&
            g_objc_sync[i].is_fence == is_fence) return &g_objc_sync[i];
    }
    return NULL;
}

#define OBJC_SYNC_ID_INVALID UINT32_MAX

/* Returns the bus sync id for `token`, creating the event/fence on first use. UINT32_MAX = not available. */
static uint32_t objc_sync_get(void *token, int is_fence)
{
    if (!token) return OBJC_SYNC_ID_INVALID;
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus) return OBJC_SYNC_ID_INVALID;
    pthread_mutex_lock(&g_objc_wire_lock);
    objc_sync_slot *s = objc_sync_find_locked(token, is_fence);
    if (s) {
        const uint32_t id = s->id;
        pthread_mutex_unlock(&g_objc_wire_lock);
        return id;
    }
    objc_sync_slot *free_slot = NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_SYNC; i++) {
        if (!g_objc_sync[i].used) { free_slot = &g_objc_sync[i]; break; }
    }
    if (!free_slot) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return OBJC_SYNC_ID_INVALID;
    }
    uint32_t id = 0u;
    uint64_t va = 0ull;
    nvmtl_native_bus_decision dec;
    memset(&dec, 0, sizeof(dec));
    const nvmtl_native_bus_status st = is_fence
        ? nvmtl_native_bus_create_fence(bus, &id, &va, &dec)
        : nvmtl_native_bus_create_event(bus, &id, &va, &dec);
    if (st != NVMTL_NATIVE_BUS_OK) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return OBJC_SYNC_ID_INVALID;
    }
    free_slot->used = 1;
    free_slot->token = token;
    free_slot->is_fence = is_fence;
    free_slot->id = id;
    free_slot->gpu_va = va;
    pthread_mutex_unlock(&g_objc_wire_lock);
    return id;
}

/* Lazily register a caller-supplied VMID-B native span as bus metadata (never owns the BO). */
static uint64_t objc_span_ensure(nvmtl_native_bus *bus, uint64_t va, uint64_t size)
{
    if (!bus || va == 0ull || size == 0ull) return 0ull;
    uint64_t res = 0ull;
    nvmtl_native_bus_resource_info info;
    nvmtl_native_bus_decision dec;
    memset(&dec, 0, sizeof(dec));
    if (nvmtl_native_bus_find_resource_by_va(bus, va, size, &res, &info, &dec) == NVMTL_NATIVE_BUS_OK)
        return res;
    if (nvmtl_native_bus_register_external_bo(bus, 0ull, va, size, &res, &dec) != NVMTL_NATIVE_BUS_OK)
        return 0ull;
    return res;
}


/* ---- Gate helpers --------------------------------------------------------------------------------------------- */

typedef nvmtl_native_bus_objc_gate (*objc_gate_fn)(int, int, int, int32_t, nvmtl_native_bus_objc_decision *);

/* Converts an encode-side status into a single gate call. */
static nvmtl_native_bus_objc_gate objc_finish_encode(objc_gate_fn gate_fn,
                                                     nvmtl_native_bus_status st,
                                                     const nvmtl_native_bus_decision *bdec,
                                                     int valid,
                                                     nvmtl_native_bus_objc_decision *out_decision)
{
    if (st == NVMTL_NATIVE_BUS_OK)
        return gate_fn(1, valid, NVMTL_NATIVE_REASON_NONE, 0, out_decision);
    const int reason = bdec ? (int)bdec->reason : (int)NVMTL_NATIVE_REASON_UNSUPPORTED_OP;
    const int32_t detail = bdec ? bdec->detail : (int32_t)st;
    if (st == NVMTL_NATIVE_BUS_ERR_QUARANTINED ||
        (bdec && bdec->verdict == NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED))
        return gate_fn(1, 1, (int)NVMTL_NATIVE_REASON_QUARANTINED, detail, out_decision);
    if (st == NVMTL_NATIVE_BUS_ERR_INVALID || st == NVMTL_NATIVE_BUS_ERR_RESIDENCY ||
        st == NVMTL_NATIVE_BUS_ERR_STATE)
        return gate_fn(1, 0, reason, detail, out_decision);
    return gate_fn(0, 1, reason, detail, out_decision);
}

/* 1 when an encode may be attempted; 0 when the gate must decide disabled/no-bus/quarantine/strict. */
static int objc_encode_ready(void)
{
    return nvmtl_native_bus_objc_is_enabled() &&
           nvmtl_native_bus_objc_bus_is_active() &&
           !nvmtl_native_bus_objc_is_quarantined();
}

/* ---- Session finish ------------------------------------------------------------------------------------------- */

void nvmtl_native_bus_objc_session_finish(nvmtl_native_bus_objc_token token, int submit)
{
    if (!token) return;
    /* Default-RADV fast path: no sessions can exist when the bus is not opted in. */
    if (!nvmtl_native_bus_objc_is_enabled()) return;
    const int takeover = nvmtl_native_bus_objc_takeover_enabled();
    pthread_mutex_lock(&g_objc_wire_lock);
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_SESSIONS; i++) {
        objc_session *s = &g_objc_sessions[i];
        if (!s->used || s->token != token) continue;
        if (submit && takeover && !s->shadow_only && s->ops > 0u && s->cb &&
            !nvmtl_native_bus_objc_is_quarantined()) {
            nvmtl_native_bus_decision dec;
            memset(&dec, 0, sizeof(dec));
            if (nvmtl_native_bus_cmdbuf_end(s->cb, &dec) == NVMTL_NATIVE_BUS_OK) {
                uint64_t seq = 0ull;
                if (nvmtl_native_bus_cmdbuf_commit(s->cb, NULL, NULL, &seq, &dec) == NVMTL_NATIVE_BUS_OK) {
                    nvmtl_native_bus_cmdbuf_destroy(s->cb);
                    g_objc_sessions_committed++;
                    memset(s, 0, sizeof(*s));
                    continue;
                }
            }
        }
        if (s->cb) nvmtl_native_bus_cmdbuf_destroy(s->cb);
        g_objc_sessions_discarded++;
        memset(s, 0, sizeof(*s));
    }
    pthread_mutex_unlock(&g_objc_wire_lock);
}

void nvmtl_native_bus_objc_sessions_reset(void)
{
    pthread_mutex_lock(&g_objc_wire_lock);
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_SESSIONS; i++) {
        objc_session *s = &g_objc_sessions[i];
        if (!s->used) continue;
        if (s->cb) nvmtl_native_bus_cmdbuf_destroy(s->cb);
        memset(s, 0, sizeof(*s));
    }
    memset(g_objc_sync, 0, sizeof(g_objc_sync));
    memset(g_objc_heaps, 0, sizeof(g_objc_heaps));
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_ENC; i++) {
        if (!g_objc_encs[i].used) continue;
        if (g_objc_encs[i].enc) nvmtl_argbuf_encoder_destroy(g_objc_encs[i].enc);
        if (g_objc_encs[i].layout) nvmtl_argbuf_layout_destroy(g_objc_encs[i].layout);
        free(g_objc_encs[i].storage);
    }
    memset(g_objc_encs, 0, sizeof(g_objc_encs));
    memset(g_objc_queries, 0, sizeof(g_objc_queries));
    pthread_mutex_unlock(&g_objc_wire_lock);
}

/* ---- Blit ----------------------------------------------------------------------------------------------------- */

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_copy(
    nvmtl_native_bus_objc_token token,
    uint64_t src_va, uint64_t src_size, uint64_t src_offset,
    uint64_t dst_va, uint64_t dst_size, uint64_t dst_offset,
    uint64_t size, nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = token && src_va && dst_va && size > 0u &&
                      src_offset <= src_size && size <= src_size - src_offset &&
                      dst_offset <= dst_size && size <= dst_size - dst_offset;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_blit(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_blit(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_blit(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    objc_session *s = objc_session_get(token, NVMTL_NATIVE_QUEUE_COMPUTE);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!s)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_blit, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    if (!objc_span_ensure(s->bus, src_va, src_size) || !objc_span_ensure(s->bus, dst_va, dst_size))
        return objc_finish_encode(nvmtl_native_bus_objc_gate_blit, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    nvmtl_native_blit_buffer src = { src_va, src_size };
    nvmtl_native_blit_buffer dst = { dst_va, dst_size };
    const nvmtl_native_bus_status st = nvmtl_native_bus_blit_copy_buffer(
        s->bus, s->cb, &src, src_offset, &dst, dst_offset, size, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    return objc_finish_encode(nvmtl_native_bus_objc_gate_blit, st, &bdec, 1, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_blit_fill(
    nvmtl_native_bus_objc_token token,
    uint64_t dst_va, uint64_t dst_size, uint64_t offset, uint64_t length, uint8_t value,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = token && dst_va && length > 0u &&
                      offset <= dst_size && length <= dst_size - offset;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_blit(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_blit(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_blit(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    objc_session *s = objc_session_get(token, NVMTL_NATIVE_QUEUE_COMPUTE);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!s)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_blit, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    if (!objc_span_ensure(s->bus, dst_va, dst_size))
        return objc_finish_encode(nvmtl_native_bus_objc_gate_blit, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    nvmtl_native_blit_buffer dst = { dst_va, dst_size };
    const nvmtl_native_bus_status st = nvmtl_native_bus_blit_fill_buffer(
        s->bus, s->cb, &dst, offset, length, value, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    return objc_finish_encode(nvmtl_native_bus_objc_gate_blit, st, &bdec, 1, out_decision);
}

/* ---- Heap ----------------------------------------------------------------------------------------------------- */

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_heap_alloc(
    nvmtl_native_bus_objc_token heap_token, uint64_t heap_size, int heap_type, int queue_kind,
    uint64_t size, uint64_t align, nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = heap_token && heap_size > 0u && size > 0u && size <= heap_size &&
                      queue_kind >= 0 && queue_kind < NVMTL_NATIVE_QUEUE_COUNT;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_heap(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_heap(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_heap(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus)
        return nvmtl_native_bus_objc_gate_heap(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, 0, out_decision);

    pthread_mutex_lock(&g_objc_wire_lock);
    objc_heap_slot *hs = NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_HEAPS; i++) {
        if (g_objc_heaps[i].used && g_objc_heaps[i].token == heap_token) { hs = &g_objc_heaps[i]; break; }
    }
    if (!hs) {
        for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_HEAPS; i++) {
            if (!g_objc_heaps[i].used) { hs = &g_objc_heaps[i]; break; }
        }
        if (!hs) {
            pthread_mutex_unlock(&g_objc_wire_lock);
            return nvmtl_native_bus_objc_gate_heap(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);
        }
        nvmtl_native_bus_decision bdec;
        memset(&bdec, 0, sizeof(bdec));
        uint64_t handle = 0ull;
        nvmtl_native_bus_heap_info hinfo;
        memset(&hinfo, 0, sizeof(hinfo));
        const nvmtl_native_bus_status hst = nvmtl_native_bus_heap_create(
            bus, heap_size, NVMTL_NATIVE_PAGE_SIZE, NVMTL_NATIVE_BO_CPU_MAPPED,
            heap_type ? NVMTL_HEAP_TYPE_PLACEMENT : NVMTL_HEAP_TYPE_AUTOMATIC,
            (nvmtl_native_queue_kind)queue_kind, &handle, &hinfo, &bdec);
        if (hst != NVMTL_NATIVE_BUS_OK) {
            pthread_mutex_unlock(&g_objc_wire_lock);
            return objc_finish_encode(nvmtl_native_bus_objc_gate_heap, hst, &bdec, 1, out_decision);
        }
        memset(hs, 0, sizeof(*hs));
        hs->used = 1;
        hs->token = heap_token;
        hs->handle = handle;
        hs->size = heap_size;
    }
    uint32_t a = (uint32_t)(align ? align : NVMTL_HEAP_MIN_ALIGN);
    if (a < NVMTL_HEAP_MIN_ALIGN) a = NVMTL_HEAP_MIN_ALIGN;
    if (a > NVMTL_HEAP_MAX_ALIGN) a = NVMTL_HEAP_MAX_ALIGN;
    if ((a & (a - 1u)) != 0u) {
        uint32_t p = NVMTL_HEAP_MIN_ALIGN;
        while (p < a) p <<= 1;
        a = p;
    }
    nvmtl_native_bus_heap_alloc_info alloc;
    memset(&alloc, 0, sizeof(alloc));
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    const nvmtl_native_bus_status st = nvmtl_native_bus_heap_alloc(
        bus, hs->handle, size, a, NVMTL_HEAP_HAZARD_TRACKED, &alloc, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) {
        hs->allocs++;
        hs->last_alloc = alloc.core.alloc_id;
    }
    pthread_mutex_unlock(&g_objc_wire_lock);
    return objc_finish_encode(nvmtl_native_bus_objc_gate_heap, st, &bdec, 1, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_heap_free(
    nvmtl_native_bus_objc_token heap_token, uint64_t size,
    nvmtl_native_bus_objc_decision *out_decision)
{
    (void)size;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_heap(0, heap_token != NULL, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!heap_token)
        return nvmtl_native_bus_objc_gate_heap(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_heap(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus)
        return nvmtl_native_bus_objc_gate_heap(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, 0, out_decision);
    pthread_mutex_lock(&g_objc_wire_lock);
    objc_heap_slot *hs = NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_HEAPS; i++) {
        if (g_objc_heaps[i].used && g_objc_heaps[i].token == heap_token) { hs = &g_objc_heaps[i]; break; }
    }
    if (!hs || hs->last_alloc == 0u) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return nvmtl_native_bus_objc_gate_heap(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    }
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    const nvmtl_native_bus_status st = nvmtl_native_bus_heap_free(bus, hs->handle, hs->last_alloc, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) hs->last_alloc = 0u;
    pthread_mutex_unlock(&g_objc_wire_lock);
    return objc_finish_encode(nvmtl_native_bus_objc_gate_heap, st, &bdec, 1, out_decision);
}

/* ---- Fences & events ------------------------------------------------------------------------------------------ */

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_fence_update(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token fence_token, int queue_kind,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = cb_token && fence_token && queue_kind >= 0 && queue_kind < NVMTL_NATIVE_QUEUE_COUNT;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_fence(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_fence(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_fence(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    objc_session *s = objc_session_get(cb_token, (nvmtl_native_queue_kind)queue_kind);
    const uint32_t fid = objc_sync_get(fence_token, 1);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!s || fid == OBJC_SYNC_ID_INVALID)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_fence, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    const nvmtl_native_bus_status st = nvmtl_native_bus_cmdbuf_update_fence(s->bus, s->cb, fid, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    return objc_finish_encode(nvmtl_native_bus_objc_gate_fence, st, &bdec, 1, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_fence_wait(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token fence_token, int queue_kind,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = cb_token && fence_token && queue_kind >= 0 && queue_kind < NVMTL_NATIVE_QUEUE_COUNT;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_fence(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_fence(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_fence(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    objc_session *s = objc_session_get(cb_token, (nvmtl_native_queue_kind)queue_kind);
    const uint32_t fid = objc_sync_get(fence_token, 1);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!s || fid == OBJC_SYNC_ID_INVALID)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_fence, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    const nvmtl_native_bus_status st = nvmtl_native_bus_cmdbuf_wait_fence(s->bus, s->cb, fid, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    return objc_finish_encode(nvmtl_native_bus_objc_gate_fence, st, &bdec, 1, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_event_signal(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token event_token, uint64_t value,
    int queue_kind, nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = cb_token && event_token && value > 0u && queue_kind >= 0 && queue_kind < NVMTL_NATIVE_QUEUE_COUNT;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_event(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_event(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_event(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    objc_session *s = objc_session_get(cb_token, (nvmtl_native_queue_kind)queue_kind);
    const uint32_t eid = objc_sync_get(event_token, 0);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!s || eid == OBJC_SYNC_ID_INVALID)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_event, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    const nvmtl_native_bus_status st = nvmtl_native_bus_cmdbuf_signal_event(
        s->bus, s->cb, eid, value, NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    return objc_finish_encode(nvmtl_native_bus_objc_gate_event, st, &bdec, 1, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_event_wait(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token event_token, uint64_t value,
    int queue_kind, nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = cb_token && event_token && value > 0u && queue_kind >= 0 && queue_kind < NVMTL_NATIVE_QUEUE_COUNT;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_event(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_event(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_event(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    objc_session *s = objc_session_get(cb_token, (nvmtl_native_queue_kind)queue_kind);
    const uint32_t eid = objc_sync_get(event_token, 0);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!s || eid == OBJC_SYNC_ID_INVALID)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_event, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    const nvmtl_native_bus_status st = nvmtl_native_bus_cmdbuf_wait_event(s->bus, s->cb, eid, value, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    return objc_finish_encode(nvmtl_native_bus_objc_gate_event, st, &bdec, 1, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_event_host_signal(
    nvmtl_native_bus_objc_token event_token, uint64_t value,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = event_token != NULL;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_event(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_event(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (value == 0u)
        return nvmtl_native_bus_objc_gate_event(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_event(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    const uint32_t eid = objc_sync_get(event_token, 0);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!bus || eid == OBJC_SYNC_ID_INVALID)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_event, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    const nvmtl_native_bus_status st = nvmtl_native_bus_host_signal_event(bus, eid, value, &bdec);
    return objc_finish_encode(nvmtl_native_bus_objc_gate_event, st, &bdec, 1, out_decision);
}

/* ---- Argument buffers ----------------------------------------------------------------------------------------- */

static void objc_enc_release_locked(objc_enc_slot *e)
{
    if (!e) return;
    if (e->enc) nvmtl_argbuf_encoder_destroy(e->enc);
    if (e->layout) nvmtl_argbuf_layout_destroy(e->layout);
    free(e->storage);
    void *tok = e->token;
    memset(e, 0, sizeof(*e));
    e->token = tok;
    e->used = 1;
}

static int objc_enc_build_locked(objc_enc_slot *e, uint32_t n_fields)
{
    if (!e || n_fields == 0u || n_fields > NVMTL_ARGBUF_MAX_FIELDS) return 0;
    nvmtl_argbuf_field_desc_t *fields = (nvmtl_argbuf_field_desc_t *)calloc(n_fields, sizeof(*fields));
    if (!fields) return 0;
    for (uint32_t i = 0u; i < n_fields; i++) {
        fields[i].index = i;
        fields[i].kind = NVMTL_ARGBUF_KIND_BUFFER;
        fields[i].array_length = 1u;
        fields[i].access_flags = NVMTL_ARGBUF_ACCESS_READ | NVMTL_ARGBUF_ACCESS_WRITE;
        fields[i].required = 0u;
    }
    nvmtl_argbuf_layout_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tier = NVMTL_ARGBUF_TIER_2;
    cfg.max_bytes = NVMTL_ARGBUF_TIER2_DEFAULT_MAX_BYTES;
    cfg.max_slots = n_fields;
    nvmtl_argbuf_layout_t *layout = NULL;
    const nvmtl_argbuf_status_t lst = nvmtl_argbuf_layout_create(&cfg, fields, n_fields, NULL, &layout);
    free(fields);
    if (lst != NVMTL_ARGBUF_OK || !layout) return 0;

    const size_t bytes = (size_t)nvmtl_argbuf_layout_encoded_length(layout);
    const size_t alloc_bytes = bytes > NVMTL_OBJC_BUS_ENC_BYTES ? bytes : NVMTL_OBJC_BUS_ENC_BYTES;
    void *storage = NULL;
    if (posix_memalign(&storage, 64u, alloc_bytes) != 0 || !storage) {
        nvmtl_argbuf_layout_destroy(layout);
        return 0;
    }
    nvmtl_argbuf_encoder_t *enc = NULL;
    const uint64_t base_va = e->gpu_va;
    if (nvmtl_argbuf_encoder_init(layout, storage, alloc_bytes, 0u, base_va, NULL, &enc) != NVMTL_ARGBUF_OK || !enc) {
        free(storage);
        nvmtl_argbuf_layout_destroy(layout);
        return 0;
    }
    if (e->enc) nvmtl_argbuf_encoder_destroy(e->enc);
    if (e->layout) nvmtl_argbuf_layout_destroy(e->layout);
    free(e->storage);
    e->layout = layout;
    e->enc = enc;
    e->storage = storage;
    return 1;
}

static objc_enc_slot *objc_enc_find_or_create_locked(void *token)
{
    if (!token) return NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_ENC; i++) {
        if (g_objc_encs[i].used && g_objc_encs[i].token == token) return &g_objc_encs[i];
    }
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_ENC; i++) {
        if (!g_objc_encs[i].used) {
            memset(&g_objc_encs[i], 0, sizeof(g_objc_encs[i]));
            g_objc_encs[i].used = 1;
            g_objc_encs[i].token = token;
            return &g_objc_encs[i];
        }
    }
    return NULL;
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_argbuf_set(
    nvmtl_native_bus_objc_token enc_token,
    uint64_t argbuf_va, uint64_t argbuf_size, uint64_t argbuf_offset, uint64_t encoded_length,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = enc_token && argbuf_va && argbuf_size > 0u && encoded_length > 0u &&
                      argbuf_offset <= argbuf_size && encoded_length <= argbuf_size - argbuf_offset &&
                      argbuf_offset <= UINT64_MAX - argbuf_va;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_argbuf(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_argbuf(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus)
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, 0, out_decision);
    if (!objc_span_ensure(bus, argbuf_va, argbuf_size))
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);
    pthread_mutex_lock(&g_objc_wire_lock);
    objc_enc_slot *e = objc_enc_find_or_create_locked(enc_token);
    if (!e) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);
    }
    const uint64_t base = argbuf_va + argbuf_offset;
    if (e->enc && e->gpu_va != base) objc_enc_release_locked(e);
    e->gpu_va = base;
    e->n_binds = 0u;
    pthread_mutex_unlock(&g_objc_wire_lock);
    return nvmtl_native_bus_objc_gate_argbuf(1, 1, NVMTL_NATIVE_BUS_OBJC_REASON_NONE, 0, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_argbuf_bind(
    nvmtl_native_bus_objc_token enc_token,
    uint64_t argbuf_va, uint64_t argbuf_size, uint64_t argbuf_offset,
    uint32_t arg_index, uint64_t buf_va, uint64_t buf_size, uint64_t buf_offset,
    uint32_t stride_bytes, nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = enc_token && argbuf_va && argbuf_size > 0u && buf_va && buf_size > 0u &&
                      buf_offset < buf_size && arg_index < 64u &&
                      argbuf_offset <= argbuf_size;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_argbuf(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_argbuf(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (stride_bytes != 0u && (stride_bytes & 3u) != 0u)
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_MISALIGNED, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus)
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, 0, out_decision);
    const uint64_t buf_res = objc_span_ensure(bus, buf_va, buf_size);
    if (!buf_res)
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);

    pthread_mutex_lock(&g_objc_wire_lock);
    objc_enc_slot *e = objc_enc_find_or_create_locked(enc_token);
    if (!e) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);
    }
    const uint64_t base = argbuf_va + argbuf_offset;
    if (e->enc && e->gpu_va != base) objc_enc_release_locked(e);
    e->gpu_va = base;
    const uint32_t need_fields = arg_index + 1u;
    if (!e->enc || nvmtl_argbuf_layout_field_count(e->layout) < need_fields) {
        objc_enc_slot saved = *e;
        e->enc = NULL;
        e->layout = NULL;
        e->storage = NULL;
        e->n_binds = 0u;
        if (!objc_enc_build_locked(e, need_fields)) {
            e->enc = saved.enc;
            e->layout = saved.layout;
            e->storage = saved.storage;
            e->n_binds = saved.n_binds;
            memcpy(e->binds, saved.binds, sizeof(e->binds));
            pthread_mutex_unlock(&g_objc_wire_lock);
            return nvmtl_native_bus_objc_gate_argbuf(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
        }
        /* Replay previously recorded bindings into the rebuilt layout. */
        for (uint32_t i = 0u; i < saved.n_binds; i++) {
            const objc_bind *b = &saved.binds[i];
            nvmtl_native_bus_decision rdec;
            memset(&rdec, 0, sizeof(rdec));
            (void)nvmtl_native_bus_argbuf_bind_buffer(bus, e->enc, b->arg_index, b->res_handle,
                                                      b->offset, b->size, b->stride, &rdec);
        }
        if (saved.enc) nvmtl_argbuf_encoder_destroy(saved.enc);
        if (saved.layout) nvmtl_argbuf_layout_destroy(saved.layout);
        free(saved.storage);
    }
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    const uint64_t len = buf_size - buf_offset;
    const uint32_t stride = stride_bytes ? stride_bytes : 4u;
    const nvmtl_native_bus_status st = nvmtl_native_bus_argbuf_bind_buffer(
        bus, e->enc, arg_index, buf_res, buf_offset, len, stride, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK && e->n_binds < NVMTL_OBJC_BUS_MAX_BINDS) {
        objc_bind *b = &e->binds[e->n_binds++];
        b->arg_index = arg_index;
        b->res_handle = buf_res;
        b->offset = buf_offset;
        b->size = len;
        b->stride = stride;
    }
    pthread_mutex_unlock(&g_objc_wire_lock);
    return objc_finish_encode(nvmtl_native_bus_objc_gate_argbuf, st, &bdec, 1, out_decision);
}

/* ---- Function constants --------------------------------------------------------------------------------------- */

static int objc_fc_type_from_mtl(uint32_t t, nvmtl_funcconst_type_t *out)
{
    switch (t) {
    case 3u:  *out = NVMTL_FC_TYPE_FLOAT32; return 1;
    case 4u:  *out = NVMTL_FC_TYPE_FLOAT32X2; return 1;
    case 5u:  *out = NVMTL_FC_TYPE_FLOAT32X3; return 1;
    case 6u:  *out = NVMTL_FC_TYPE_FLOAT32X4; return 1;
    case 16u: *out = NVMTL_FC_TYPE_FLOAT16; return 1;
    case 17u: *out = NVMTL_FC_TYPE_FLOAT16X2; return 1;
    case 18u: *out = NVMTL_FC_TYPE_FLOAT16X3; return 1;
    case 19u: *out = NVMTL_FC_TYPE_FLOAT16X4; return 1;
    case 29u: *out = NVMTL_FC_TYPE_INT32; return 1;
    case 30u: *out = NVMTL_FC_TYPE_INT32X2; return 1;
    case 31u: *out = NVMTL_FC_TYPE_INT32X3; return 1;
    case 32u: *out = NVMTL_FC_TYPE_INT32X4; return 1;
    case 33u: *out = NVMTL_FC_TYPE_UINT32; return 1;
    case 34u: *out = NVMTL_FC_TYPE_UINT32X2; return 1;
    case 35u: *out = NVMTL_FC_TYPE_UINT32X3; return 1;
    case 36u: *out = NVMTL_FC_TYPE_UINT32X4; return 1;
    case 37u: *out = NVMTL_FC_TYPE_INT16; return 1;
    case 38u: *out = NVMTL_FC_TYPE_INT16X2; return 1;
    case 39u: *out = NVMTL_FC_TYPE_INT16X3; return 1;
    case 40u: *out = NVMTL_FC_TYPE_INT16X4; return 1;
    case 41u: *out = NVMTL_FC_TYPE_UINT16; return 1;
    case 42u: *out = NVMTL_FC_TYPE_UINT16X2; return 1;
    case 43u: *out = NVMTL_FC_TYPE_UINT16X3; return 1;
    case 44u: *out = NVMTL_FC_TYPE_UINT16X4; return 1;
    case 45u: *out = NVMTL_FC_TYPE_INT8; return 1;
    case 46u: *out = NVMTL_FC_TYPE_INT8X2; return 1;
    case 47u: *out = NVMTL_FC_TYPE_INT8X3; return 1;
    case 48u: *out = NVMTL_FC_TYPE_INT8X4; return 1;
    case 49u: *out = NVMTL_FC_TYPE_UINT8; return 1;
    case 50u: *out = NVMTL_FC_TYPE_UINT8X2; return 1;
    case 51u: *out = NVMTL_FC_TYPE_UINT8X3; return 1;
    case 52u: *out = NVMTL_FC_TYPE_UINT8X4; return 1;
    case 53u: *out = NVMTL_FC_TYPE_BOOL; return 1;
    case 54u: *out = NVMTL_FC_TYPE_BOOL2; return 1;
    case 55u: *out = NVMTL_FC_TYPE_BOOL3; return 1;
    case 56u: *out = NVMTL_FC_TYPE_BOOL4; return 1;
    default: return 0;
    }
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_funcconst_specialize(
    const char *entry_name, uint32_t stage,
    const uint32_t *indices, const uint32_t *types, const uint32_t *sizes,
    const void *const *values, uint32_t count,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = entry_name && entry_name[0] && count > 0u && count <= NVMTL_FUNCCONST_MAX_ENTRIES &&
                      indices && types && sizes && values;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_funcconst(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_funcconst(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_funcconst(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus)
        return nvmtl_native_bus_objc_gate_funcconst(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, 0, out_decision);

    nvmtl_funcconst_table_t *table = NULL;
    if (nvmtl_funcconst_table_create(NULL, 0u, &table) != NVMTL_FUNCCONST_OK || !table)
        return nvmtl_native_bus_objc_gate_funcconst(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);
    nvmtl_funcconst_status_t fcst = NVMTL_FUNCCONST_OK;
    for (uint32_t i = 0u; i < count && fcst == NVMTL_FUNCCONST_OK; i++) {
        nvmtl_funcconst_type_t ft;
        if (!objc_fc_type_from_mtl(types[i], &ft)) { fcst = NVMTL_FUNCCONST_ERR_TYPE_MISMATCH; break; }
        if (!values[i] || sizes[i] != nvmtl_funcconst_type_size(ft)) { fcst = NVMTL_FUNCCONST_ERR_SIZE_MISMATCH; break; }
        fcst = nvmtl_funcconst_set_by_index(table, indices[i], ft, values[i], sizes[i]);
    }
    if (fcst != NVMTL_FUNCCONST_OK) {
        nvmtl_funcconst_table_destroy(table);
        return nvmtl_native_bus_objc_gate_funcconst(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_FUNCCONST_ERROR, (int32_t)fcst, out_decision);
    }
    nvmtl_isa_entry_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    const uint32_t stg = (stage >= NVMTL_ISA_STAGE_CS && stage <= NVMTL_ISA_STAGE_PS) ? stage : NVMTL_ISA_STAGE_CS;
    meta.air_nir_abi_version = (stg == NVMTL_ISA_STAGE_CS) ? NVMTL_ISA_ABI_COMPUTE_V1 : NVMTL_ISA_ABI_GRAPHICS_V2;
    meta.stage = stg;
    meta.gfx_ip = NVMTL_ISA_GFX_IP_GFX1103;
    meta.wave_size = 32u;
    snprintf(meta.entry_name, sizeof(meta.entry_name), "%s", entry_name);
    for (uint32_t i = 0u; i < NVMTL_ISA_SHA256_BYTES; i++) {
        meta.input_ir_sha256[i] = (uint8_t)(0x10u + i);
        meta.compiler_build_fingerprint[i] = (uint8_t)(0x80u + i);
    }
    meta.code_size = 64u;
    meta.resource_table_size = 32u;
    nvmtl_isa_entry_meta_t spec;
    nvmtl_isa_cache_key_t key;
    memset(&spec, 0, sizeof(spec));
    memset(&key, 0, sizeof(key));
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    const nvmtl_native_bus_status st = nvmtl_native_bus_funcconst_specialize(
        bus, &meta, table, &spec, &key, &bdec);
    nvmtl_funcconst_table_destroy(table);
    return objc_finish_encode(nvmtl_native_bus_objc_gate_funcconst, st, &bdec, 1, out_decision);
}

/* ---- Present -------------------------------------------------------------------------------------------------- */

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_present_record(
    nvmtl_native_bus_objc_token token,
    uint32_t surface_id, uint64_t gpu_va, uint64_t length,
    uint32_t width, uint32_t height, uint32_t bytes_per_row,
    int format, int tiling, uint64_t share_cookie, int depth_active,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const char *opt = getenv("NVMTL_NATIVE_BUS_PRESENT");
    const int opted = opt && opt[0] == '1' && opt[1] == '\0';
    const int valid = token && length > 0ull && width > 0u && height > 0u && bytes_per_row > 0u &&
                      (depth_active == 0 || depth_active == 1);
    const int backed = surface_id != 0u && gpu_va != 0ull && share_cookie != 0ull;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_present(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_present(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0, out_decision);
    if (!opted || !backed)
        return nvmtl_native_bus_objc_gate_present(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_PRESENT_STATE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_present(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    objc_session *s = objc_session_get(token, NVMTL_NATIVE_QUEUE_GFX);
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    if (!s)
        return objc_finish_encode(nvmtl_native_bus_objc_gate_present, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    if (!objc_span_ensure(s->bus, gpu_va, length))
        return objc_finish_encode(nvmtl_native_bus_objc_gate_present, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
    nvmtl_present_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.surface_id = surface_id;
    desc.plane = 0u;
    desc.share_cookie = share_cookie;
    desc.gpu_va = gpu_va;
    desc.width = width;
    desc.height = height;
    desc.bytes_per_row = bytes_per_row;
    desc.length = length;
    desc.format = (nvmtl_present_format)format;
    desc.tiling = (uint32_t)tiling;
    uint64_t fseq = 0ull;
    const nvmtl_native_bus_status st = nvmtl_native_bus_present_record(
        s->bus, s->cb, &desc, depth_active, &fseq, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    return objc_finish_encode(nvmtl_native_bus_objc_gate_present, st, &bdec, 1, out_decision);
}

/* ---- ICB ------------------------------------------------------------------------------------------------------ */

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_icb_range(
    nvmtl_native_bus_objc_token token, uint64_t total, uint64_t start, uint64_t count,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = token && total > 0u && total <= NVMTL_ICB_MAX_COMMANDS &&
                      count > 0u && start <= total && count <= total - start;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_icb(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_icb(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_icb(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_icb_descriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.command_types = NVMTL_ICB_CMD_TYPE_DRAW | NVMTL_ICB_CMD_TYPE_DRAW_INDEXED |
                         NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH |
                         NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH_THREADS;
    desc.max_command_count = (uint32_t)total;
    desc.inherit_pipeline_state = 1u;
    desc.inherit_buffers = 1u;
    nvmtl_native_icb *icb = NULL;
    if (nvmtl_icb_create(&desc, &icb) != NVMTL_ICB_OK || !icb)
        return nvmtl_native_bus_objc_gate_icb(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_ICB_ERROR, 0, out_decision);
    const nvmtl_icb_status rst = nvmtl_icb_reset_range(icb, (uint32_t)start, (uint32_t)count);
    nvmtl_icb_destroy(icb);
    if (rst != NVMTL_ICB_OK)
        return nvmtl_native_bus_objc_gate_icb(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_ICB_ERROR, (int32_t)rst, out_decision);
    return nvmtl_native_bus_objc_gate_icb(1, 1, NVMTL_NATIVE_BUS_OBJC_REASON_NONE, 0, out_decision);
}

/* ---- Queries -------------------------------------------------------------------------------------------------- */

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_query_sample(
    nvmtl_native_bus_objc_token cb_token, nvmtl_native_bus_objc_token sample_token,
    uint64_t slot, uint64_t count, int queue_kind,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = cb_token && sample_token && count > 0u && count <= NVMTL_QUERY_MAX_SLOTS &&
                      slot < count && queue_kind >= 0 && queue_kind < NVMTL_NATIVE_QUEUE_COUNT;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_query(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_query(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus)
        return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, 0, out_decision);
    objc_session *s = objc_session_get(cb_token, (nvmtl_native_queue_kind)queue_kind);
    if (!s)
        return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);

    pthread_mutex_lock(&g_objc_wire_lock);
    objc_query_slot *qs = NULL;
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_ENC; i++) {
        if (g_objc_queries[i].used && g_objc_queries[i].token == sample_token) { qs = &g_objc_queries[i]; break; }
    }
    if (!qs) {
        for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_ENC; i++) {
            if (!g_objc_queries[i].used) { qs = &g_objc_queries[i]; break; }
        }
        if (!qs) {
            pthread_mutex_unlock(&g_objc_wire_lock);
            return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, 0, out_decision);
        }
        uint64_t res = 0ull;
        nvmtl_native_bo_info binfo;
        memset(&binfo, 0, sizeof(binfo));
        nvmtl_native_bus_decision bdec;
        memset(&bdec, 0, sizeof(bdec));
        const uint64_t bytes = ((count * 8ull) + 4095ull) & ~4095ull;
        if (nvmtl_native_bus_bo_alloc(bus, bytes, 4096ull, NVMTL_NATIVE_BO_CPU_MAPPED, &res, &binfo, &bdec) !=
            NVMTL_NATIVE_BUS_OK) {
            pthread_mutex_unlock(&g_objc_wire_lock);
            return objc_finish_encode(nvmtl_native_bus_objc_gate_query, NVMTL_NATIVE_BUS_ERR_CAPACITY, &bdec, 1, out_decision);
        }
        memset(qs, 0, sizeof(*qs));
        qs->used = 1;
        qs->token = sample_token;
        qs->bo_res = res;
        qs->slots = (uint32_t)count;
        if (nvmtl_counter_buffer_init(&qs->csb, binfo.gpu_va, (uint32_t)count, 0ull, 0ull, 0u) != NVMTL_QUERY_OK) {
            (void)nvmtl_native_bus_bo_unref(bus, res);
            memset(qs, 0, sizeof(*qs));
            pthread_mutex_unlock(&g_objc_wire_lock);
            return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_QUERY_ERROR, 0, out_decision);
        }
    }
    if (count > qs->slots) {
        pthread_mutex_unlock(&g_objc_wire_lock);
        return nvmtl_native_bus_objc_gate_query(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    }
    s->shadow_only = 1; /* timestamp targets the bridge's shadow sample BO, not the Vulkan pool */
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    const nvmtl_native_bus_status st = nvmtl_native_bus_counter_timestamp(
        s->bus, s->cb, &qs->csb, (uint32_t)slot, &bdec);
    if (st == NVMTL_NATIVE_BUS_OK) s->ops++;
    pthread_mutex_unlock(&g_objc_wire_lock);
    return objc_finish_encode(nvmtl_native_bus_objc_gate_query, st, &bdec, 1, out_decision);
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_encode_query_resolve(
    nvmtl_native_bus_objc_token sample_token, uint64_t slot_count, uint64_t location, uint64_t length,
    nvmtl_native_bus_objc_decision *out_decision)
{
    const int valid = sample_token && slot_count > 0u && slot_count <= NVMTL_QUERY_MAX_SLOTS &&
                      length > 0u && location <= slot_count && length <= slot_count - location;
    if (!nvmtl_native_bus_objc_is_enabled())
        return nvmtl_native_bus_objc_gate_query(0, valid, NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, 0, out_decision);
    if (!valid)
        return nvmtl_native_bus_objc_gate_query(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, 0, out_decision);
    if (!objc_encode_ready())
        return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus)
        return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, 0, out_decision);

    nvmtl_counter_sample_buffer csb;
    memset(&csb, 0, sizeof(csb));
    uint32_t native_slots = 0u;
    pthread_mutex_lock(&g_objc_wire_lock);
    for (uint32_t i = 0u; i < NVMTL_OBJC_BUS_MAX_ENC; i++) {
        if (g_objc_queries[i].used && g_objc_queries[i].token == sample_token) {
            csb = g_objc_queries[i].csb;
            native_slots = g_objc_queries[i].slots;
            break;
        }
    }
    pthread_mutex_unlock(&g_objc_wire_lock);
    /* Nothing was ever timestamped into this sample buffer: no native backing to resolve. */
    if (native_slots == 0u || location > native_slots || length > (uint64_t)native_slots - location)
        return nvmtl_native_bus_objc_gate_query(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, out_decision);

    const uint32_t n = (uint32_t)(length > 64u ? 64u : length);
    uint64_t ticks[64];
    uint64_t out_ns[64];
    for (uint32_t i = 0u; i < n; i++) ticks[i] = 0ull;
    memset(out_ns, 0, sizeof(out_ns));
    nvmtl_native_bus_decision bdec;
    memset(&bdec, 0, sizeof(bdec));
    const nvmtl_native_bus_status st = nvmtl_native_bus_query_resolve_timestamps(
        bus, &csb, ticks, n, NULL, out_ns, &bdec);
    return objc_finish_encode(nvmtl_native_bus_objc_gate_query, st, &bdec, 1, out_decision);
}

int nvmtl_native_bus_objc_quarantine(int queue_kind, uint32_t reason_code)
{
    nvmtl_native_bus *bus = nvmtl_native_bus_objc_bus_borrow();
    if (!bus || queue_kind < 0 || queue_kind >= NVMTL_NATIVE_QUEUE_COUNT) return -1;
    return nvmtl_native_bus_quarantine(bus, (nvmtl_native_queue_kind)queue_kind, reason_code) ==
                   NVMTL_NATIVE_BUS_OK ? 0 : -1;
}
