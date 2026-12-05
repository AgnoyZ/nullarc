//
//  nvmtl_surf_share.c — the plugin's selector-23 glue (see nvmtl_surf_share.h).
//
// This file does two things and nothing else:
//   1. EXPORT a plane once, so the kernel's registry has the canonical backing the display path will reference.
//   2. ARM a produced version with the ticket this process's RADV submit really returned.
// It never writes pixels, never chooses a layout, and never retries a refusal. The shared Bo handle is owned here
// and released here (RELEASE, not BOFREE) or by the kernel at connection close.
//
// CONNECTION: selector 23 binds a ticket to the connection that submitted it, and an ARM naming another
// connection's ticket is refused. RADV is the submitting side, so the winsys owns the one shared connection and
// registers it (phx_ss_adopt_process_client). This plugin BORROWS it and never opens a second one: a ticket
// minted by the winsys would be refused on a different connection. Before the winsys registers it, bind reports
// "not available" and the old path stays in use.
//
#include "nvmtl_surf_share.h"
#include "nvmtl_vk.h"
#include "../uapi/phx_surf_share_c.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>

#define NVMTL_SS_MAX_SURFACES 64

struct nvmtl_ss_binding {
    uint32_t surfaceID;
    uint32_t bo;
    uint64_t length;
    /* A binding is an export on ONE registration. Including its connection and epoch in the identity keeps a
     * re-adopted connection from silently reusing an export made on the closed one, exactly as for a receipt. */
    uint64_t connection;
    uint64_t epoch;
};

static pthread_mutex_t g_ss_lock = PTHREAD_MUTEX_INITIALIZER;
static phx_ss_client *g_ss;            /* BORROWED from the process registry; never closed here */
static int g_ss_state = -1;            /* -1 not decided (retry), 0 unavailable (old path), 1 usable */
static struct nvmtl_ss_binding g_ss_bindings[NVMTL_SS_MAX_SURFACES];
static unsigned g_ss_log;

/* Capability renegotiation. RADV performs Hello once, when it opens the N48N connection. If the runtime gate was
 * still 0 then, that connection has no SURFSHARE grant for its whole lifetime and no new connection is opened
 * afterwards. The kernel's Hello is idempotent (it re-reads the live gate and touches nothing else), so the SAME
 * retained connection can be asked again on demand. Retries are rate-limited and never open or close a connection.
 * g_ss_retrying makes a concurrent caller wait for the in-flight Hello instead of sending a second one. A provider
 * clear (RADV is about to IOServiceClose) waits for the ONE in-flight Hello before letting the owner close, so the
 * call is never made against a connection that the owner has already torn down and whose numeric port name a new
 * context could have reused. */
static uint64_t g_ss_retry_after_ns;       /* monotonic deadline for the next attempt */
static uint64_t g_ss_retry_interval_ns = 1000000000ull;
static int g_ss_retrying;
static pthread_t g_ss_retry_thread;
/* The numeric connection the in-flight Hello is using. A close of that connection must wait even if a replacement
 * lifetime was adopted meanwhile (then g_ss_connection no longer names it, but the call in flight still targets the
 * port the owner is about to close). The reply is still discarded by the post-check's full identity comparison. */
static uint64_t g_ss_retry_connection;
static pthread_cond_t g_ss_retry_cv = PTHREAD_COND_INITIALIZER;

static uint64_t nvmtl_ss_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void nvmtl_ss_log_once(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void nvmtl_ss_log_once(const char *fmt, ...)
{
    if (g_ss_log++ >= 8) return;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}

/* Bounded, explicit opt-in evidence for the selector-23 live run. Default off: it adds no call, no log and no
 * timing change. When NVMTL_PHX_SS_EVIDENCE=1, the production entry points below print one line per event and the
 * publish path performs one READY query between ARM and COMPOSITE on the same captured client. No cookie or raw
 * pointer is printed: the numeric Shared Bo handle is paired with pid, connection and registration epoch, which
 * disambiguates a reused handle across processes/lifetimes. */
static int g_ss_evidence = -1;
static unsigned g_ss_evidence_lines;
static int nvmtl_ss_evidence(void)
{
    /* adopt, bind and nominate can reach this without a common lock. Decide the one-time environment read with
     * a compare-exchange, then read the published value with acquire semantics; no torn/partly-initialized cache
     * and no second getenv decision from a racing caller. */
    int state = __atomic_load_n(&g_ss_evidence, __ATOMIC_ACQUIRE);
    if (state < 0) {
        const char *e = getenv("NVMTL_PHX_SS_EVIDENCE");
        const int want = e && e[0] == '1';
        int expected = -1;
        if (__atomic_compare_exchange_n(&g_ss_evidence, &expected, want, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            state = want;
        else
            state = expected;
    }
    return state;
}
static void nvmtl_ss_evidence_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void nvmtl_ss_evidence_line(const char *fmt, ...)
{
    if (!nvmtl_ss_evidence()) return;
    if (__atomic_fetch_add(&g_ss_evidence_lines, 1u, __ATOMIC_RELAXED) >= 32) return;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}

/* Offline fixture seam: production never calls it. Lets one test process exercise default-off and opt-in without
 * relying on the one-time getenv cache. */
#ifdef NVMTL_SS_TEST
void nvmtl_ss_test_set_evidence(int on)
{
    __atomic_store_n(&g_ss_evidence, on ? 1 : 0, __ATOMIC_RELEASE);
}
void nvmtl_ss_test_reset_evidence(void)
{
    __atomic_store_n(&g_ss_evidence, -1, __ATOMIC_RELEASE);
}
int nvmtl_ss_test_evidence_on(void)
{
    return nvmtl_ss_evidence();
}
#endif

/* Provider installed into the RADV Darwin winsys (mesa-patches-phoenix 0008).
 * It lets RADV hand us the exact N48N connection that receives submit tickets,
 * and calls us after every successful submit. This plugin owns the mapping from
 * a submit ticket to the IOSurface it wrote; the kernel, not this table, proves
 * that the ticket belongs to the connection and the backing generation. */
struct nvmtl_ss_provider {
    uint32_t version;
    /* Admit exactly (connection, registration). Non-NULL even when the live gate withholds SURFSHARE: that is a
     * registered lifetime that may be renegotiated later, and `*capable_out` says whether the gate grants it now. */
    void *(*adopt_connection)(uint64_t connection, uint64_t registration, int *capable_out);
    void (*clear_registration)(uint64_t connection, uint64_t registration);
    /* The ticket and its exact producer-declared surface/plane/generation. */
    void (*note_submit)(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation);
    /* Live, no-I/O reads of THIS registration. A reused io_connect_t number or a cleared registration answers 0. */
    uint64_t (*registration_epoch)(uint64_t connection, uint64_t registration);
    int (*authorized)(uint64_t connection, uint64_t registration);
};
typedef void (*nvmtl_ss_set_provider_fn)(const struct nvmtl_ss_provider *);
typedef int (*nvmtl_ss_available_fn)(void);
nvmtl_ss_declare_target_fn nvmtl_ss_declare_target;
nvmtl_ss_clear_target_fn nvmtl_ss_clear_target;
nvmtl_ss_submit_receipt_fn nvmtl_ss_submit_receipt;

/* Additive RADV exports (mesa-patches-phoenix 0010): pair one canonical Shared Bo with one host import and report
 * what that import actually wrapped. An older dylib has none of these symbols; the host path then keeps its
 * ordinary Host Bo and claims no ownership at all. */
typedef uint64_t (*nvmtl_ss_nominate_fn)(const void *ptr, uint64_t size, uint32_t handle, uint64_t connection,
                                         uint64_t epoch);
typedef void (*nvmtl_ss_clear_nominate_fn)(uint64_t token);
typedef int (*nvmtl_ss_import_result_fn)(uint64_t token, uint32_t *handle, uint64_t *connection, uint64_t *epoch,
                                         uint32_t *wrapped);

static nvmtl_ss_set_provider_fn g_ss_set_provider;
static nvmtl_ss_nominate_fn g_ss_nominate;
static nvmtl_ss_clear_nominate_fn g_ss_clear_nominate;
static nvmtl_ss_import_result_fn g_ss_import_result;
static int g_ss_nominate_available;   /* all three v2 symbols resolved at registration */
static int g_ss_nominate_resolved;    /* what registration resolved, for the offline availability hook */
static struct nvmtl_ss_provider g_ss_provider;
static int g_ss_provider_installed;
static int nvmtl_ss_ticket_hooks_installed;
static uint64_t g_ss_connection;   /* exact io_connect_t RADV adopted; 0 on the old path */
/* RADV's per-context lifetime ordinal for that connection. A numeric io_connect_t may be reused by a later context;
 * (connection, registration) is the identity every provider callback and the in-flight Hello check use, so a stale
 * reply or a renegotiation can never be applied to a replacement lifetime. */
static uint64_t g_ss_registration;
/* Registration epoch. A connection may be reopened with the same io_connect_t number, so the epoch (not the number
 * alone) identifies registration identity. A receipt captured under one registration never authorizes a later one.
 * g_ss_publishing counts publications in flight; a close/re-register waits for them before reusing the process
 * client, so validation, binding, the borrowed client and both selector calls are one lifetime. */
static uint64_t g_ss_epoch;
static unsigned g_ss_publishing;
static pthread_cond_t g_ss_publish_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_ss_publish_thread;
static int g_ss_publish_active;
/* A close/re-register interposed synchronously from the publishing thread (offline transport hooks, and the same
 * reentrant shape if a provider callback ever calls back) cannot block on the mutex it already holds. It records an
 * auditable deferred registration change; publish refuses to continue on it and applies the change as it leaves. */
static int g_ss_deferred_clear;
static phx_ss_client *g_ss_deferred_client;
static uint64_t g_ss_deferred_connection;
static uint64_t g_ss_deferred_registration;
static int g_ss_deferred_capable;
static int g_ss_deferred_clear_tickets;
void (*nvmtl_ss_test_after_validate)(uint64_t connection);
void (*nvmtl_ss_test_after_arm)(uint64_t connection);

static int nvmtl_ss_reentrant_publisher(void)
{
    return g_ss_publish_active && pthread_equal(pthread_self(), g_ss_publish_thread);
}

/* Offline tests cannot turn a fake transport pointer into an io_connect_t (that would dereference a user
 * pointer as a Mach port). They install a fake factory and call this seam with the fake transport's integer
 * identity; it runs the same adoption path with an already-registered C client. Production never uses it. */
static void nvmtl_ss_bindings_invalidate_locked(void)
{
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) g_ss_bindings[i] = (struct nvmtl_ss_binding){0};
}

static void nvmtl_ss_apply_deferred_locked(void)
{
    if (g_ss_deferred_client || g_ss_deferred_clear) nvmtl_ss_bindings_invalidate_locked();
    if (g_ss_deferred_client) {
        g_ss = g_ss_deferred_client;
        g_ss_state = phx_ss_capable(g_ss_deferred_client) ? 1 : 0;
        g_ss_connection = g_ss_deferred_connection;
        g_ss_registration = g_ss_deferred_registration;
        g_ss_epoch++;
        g_ss_retry_after_ns = 0;
    } else if (g_ss_deferred_clear) {
        g_ss = NULL;
        g_ss_state = 0;
        g_ss_connection = 0;
        g_ss_registration = 0;
        g_ss_epoch++;
    }
    g_ss_deferred_clear = 0;
    g_ss_deferred_clear_tickets = 0;
    g_ss_deferred_client = NULL;
    g_ss_deferred_connection = 0;
    g_ss_deferred_registration = 0;
    g_ss_deferred_capable = 0;
}

void *nvmtl_ss_provider_adopt_client_for_test(phx_ss_client *c, uint64_t connection, uint64_t registration,
                                              int *capable_out)
{
    if (!c) return NULL;
    const int capable = phx_ss_capable(c) ? 1 : 0;
    if (nvmtl_ss_reentrant_publisher()) {
        g_ss_deferred_client = c;
        g_ss_deferred_connection = connection;
        g_ss_deferred_registration = registration;
        g_ss_deferred_capable = capable;
        if (capable_out) *capable_out = capable;
        return c;
    }
    pthread_mutex_lock(&g_ss_lock);
    if (nvmtl_ss_reentrant_publisher()) {
        g_ss_deferred_client = c;
        g_ss_deferred_connection = connection;
        g_ss_deferred_registration = registration;
        g_ss_deferred_capable = capable;
        pthread_mutex_unlock(&g_ss_lock);
        if (capable_out) *capable_out = capable;
        return c;
    }
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    g_ss = c;
    g_ss_state = capable;
    g_ss_connection = connection;
    g_ss_registration = registration;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;
    nvmtl_ss_bindings_invalidate_locked();
    pthread_mutex_unlock(&g_ss_lock);
    if (capable_out) *capable_out = capable;
    return c;
}

void *nvmtl_ss_provider_adopt_client(phx_ss_client *c, uint64_t connection, uint64_t registration,
                                     int *capable_out)
{
    if (nvmtl_ss_reentrant_publisher())
        return nvmtl_ss_provider_adopt_client_for_test(c, connection, registration, capable_out);
    if (!c) return NULL;
    const int capable = phx_ss_capable(c) ? 1 : 0;
    pthread_mutex_lock(&g_ss_lock);
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    g_ss = c;
    g_ss_state = capable;
    g_ss_connection = connection;
    g_ss_registration = registration;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;
    nvmtl_ss_bindings_invalidate_locked();
    pthread_mutex_unlock(&g_ss_lock);
    if (capable_out) *capable_out = capable;
    return c;
}

void *nvmtl_ss_provider_adopt_for_test(uint64_t connection, int *capable_out)
{
    return nvmtl_ss_provider_adopt_client(phx_ss_process_client(), connection, 0, capable_out);
}

static void *nvmtl_ss_provider_adopt(uint64_t connection, uint64_t registration, int *capable_out)
{
    phx_ss_client *c = phx_ss_adopt_n48n_connection(connection, capable_out);
    const int capable = c && phx_ss_capable(c) ? 1 : 0;
    pthread_mutex_lock(&g_ss_lock);
    if (nvmtl_ss_reentrant_publisher()) {
        g_ss_deferred_client = c;
        g_ss_deferred_connection = c ? connection : 0;
        g_ss_deferred_registration = c ? registration : 0;
        g_ss_deferred_capable = capable;
        pthread_mutex_unlock(&g_ss_lock);
        if (capable_out) *capable_out = capable;
        return c;
    }
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    g_ss = c;
    /* A gate-off Hello still leaves a registered connection we may renegotiate; it is not usable until then. */
    g_ss_state = capable;
    g_ss_connection = c ? connection : 0;
    g_ss_registration = c ? registration : 0;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;
    const uint64_t epoch = g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    if (c) nvmtl_ss_log_once("phx surf-share: adopted the RADV N48N connection");
    if (c) nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=adopt conn=%llu reg=%llu epoch=%llu capable=%d",
                                  (int)getpid(), (unsigned long long)connection,
                                  (unsigned long long)registration, (unsigned long long)epoch, capable);
    return c;
}

/* Refresh the borrowed view from the process registry and record whether THIS connection is capable. Called with
 * g_ss_lock held: the non-recursive mutex makes an unlocked variant unsafe in bind/publish/release. */
static phx_ss_client *nvmtl_ss_borrowed_client_locked(void)
{
    phx_ss_client *c = phx_ss_process_client();
    if (c && g_ss != c) { g_ss = c; g_ss_state = phx_ss_capable(c) ? 1 : 0; }
    return c;
}

/* Returns 1 when (connection, registration) names THIS live registration. A zero registration from a legacy caller
 * (offline seam) matches by connection. */
static int nvmtl_ss_identity_matches_locked(uint64_t connection, uint64_t registration)
{
    if (!g_ss || !g_ss_connection) return 0;
    if (connection && connection != g_ss_connection) return 0;
    if (registration && registration != g_ss_registration) return 0;
    return 1;
}

/* Mesa passes the exact (connection, registration) being destroyed. A different lifetime's close must not clear
 * this one's provider, registration or submit tickets, even when a later context reused the numeric io_connect_t. */
static void nvmtl_ss_provider_clear_locked(uint64_t connection, uint64_t registration)
{
    if (!nvmtl_ss_identity_matches_locked(connection, registration)) {
        if (connection && g_ss_connection) return;
    }
    /* Close the admission gate first: an in-flight publication cannot be re-pointed at a replacement connection. */
    /* The hook-safe variant must defer; a normal close can clear tickets synchronously after the gate. */
    const int reentrant = nvmtl_ss_reentrant_publisher();
    g_ss_deferred_clear = reentrant;
    g_ss_deferred_clear_tickets = reentrant;
    g_ss = NULL;
    g_ss_state = 0;
    g_ss_connection = 0;
    g_ss_registration = 0;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;   /* a replacement connection may be retried immediately */
    nvmtl_ss_bindings_invalidate_locked();
    // Drop the process registration before the owner (RADV) closes this io_connect_t.
    if (!reentrant) phx_ss_adopt_process_client(NULL);
    /* No exact-receipt publication may survive the closing connection, even if an older copy/mark caller kept a
     * generation/ticket pair in the process-wide ring. */
    if (!reentrant) phx_ss_clear_submits();
    nvmtl_ss_log_once("phx surf-share: connection registration cleared before close");
}

void nvmtl_ss_provider_clear_for_test(uint64_t connection, uint64_t registration)
{
    nvmtl_ss_provider_clear_locked(connection, registration);
}

static void nvmtl_ss_provider_clear(uint64_t connection, uint64_t registration)
{
    pthread_mutex_lock(&g_ss_lock);
    if (nvmtl_ss_reentrant_publisher()) {
        /* Hook already runs under g_ss_lock; record the auditable deferred change without re-locking. */
        nvmtl_ss_provider_clear_locked(connection, registration);
        pthread_mutex_unlock(&g_ss_lock);
        return;
    }
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    /* RADV calls this immediately BEFORE IOServiceClose. Wait for the ONE in-flight re-Hello on THIS numeric
     * connection: its client pointer and port belong to the connection the owner is about to close, and letting the
     * close overtake it could route the call to a reused port name. This wait happens BEFORE the identity check:
     * a replacement lifetime may already have been adopted (so g_ss_connection names it instead), but the Hello in
     * flight still targets the port being closed. The waiter releases g_ss_lock, so the Hello can finish and be
     * discarded by its own post-check; the replacement registration is never touched. The same thread never waits on
     * itself. */
    while (g_ss_retrying && g_ss_retry_connection == connection &&
           !(g_ss_publishing && pthread_equal(pthread_self(), g_ss_publish_thread)) &&
           !pthread_equal(pthread_self(), g_ss_retry_thread))
        pthread_cond_wait(&g_ss_retry_cv, &g_ss_lock);
    /* Only the exact lifetime may clear the registration; a late clear of a replaced one is a no-op here. */
    if (!nvmtl_ss_identity_matches_locked(connection, registration)) {
        pthread_mutex_unlock(&g_ss_lock);
        return;
    }
    nvmtl_ss_provider_clear_locked(connection, registration);
    pthread_mutex_unlock(&g_ss_lock);
}

uint64_t nvmtl_ss_connection(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t connection = g_ss_connection;
    pthread_mutex_unlock(&g_ss_lock);
    return connection;
}

uint64_t nvmtl_ss_epoch(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t epoch = g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    return epoch;
}

uint64_t nvmtl_ss_registration(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t registration = g_ss_registration;
    pthread_mutex_unlock(&g_ss_lock);
    return registration;
}

/* Provider ABI v3 live reads. Mesa asks these at the actual import/wrap point instead of trusting the capability
 * it saw at connection creation, so a same-connection renegotiation is visible and a reused io_connect_t number or
 * a cleared registration is not. They take only g_ss_lock and never call back into Mesa. */
static uint64_t nvmtl_ss_provider_registration_epoch(uint64_t connection, uint64_t registration)
{
    pthread_mutex_lock(&g_ss_lock);
    const int match = nvmtl_ss_identity_matches_locked(connection, registration);
    const uint64_t epoch = match ? g_ss_epoch : 0;
    pthread_mutex_unlock(&g_ss_lock);
    return epoch;
}

static int nvmtl_ss_provider_authorized(uint64_t connection, uint64_t registration)
{
    pthread_mutex_lock(&g_ss_lock);
    const int match = nvmtl_ss_identity_matches_locked(connection, registration);
    const int capable = match && g_ss_state == 1 && g_ss && phx_ss_capable(g_ss);
    pthread_mutex_unlock(&g_ss_lock);
    return capable ? 1 : 0;
}

/* A submit carries exactly the surface/plane/generation its producer supplies.
 * No all-surface broadcast: interleaved frames must never borrow each other's
 * ticket, and the kernel still rejects old/cross-surface tickets on ARM. */
void nvmtl_ss_provider_note_submit_for(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation)
{
    if (seq && surfaceID && generation)
        phx_ss_note_submit_for_surface(seq, surfaceID, plane, generation);
}

int nvmtl_ss_note_submit_transaction(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation)
{
    // The transaction's target is explicit. A normal submit with no surface target, a failed/early-returned submit,
    // or an unknown generation records no ticket; no caller may fall back to the global newest sequence.
    if (!seq || !surfaceID || !generation || plane != 0) return 0;
    nvmtl_ss_provider_note_submit_for(seq, surfaceID, plane, generation);
    return 1;
}

/* Called from the plugin once libvulkan_radeon is dlopened. Missing symbol or a
 * different ABI version leaves the old path intact: no connection is borrowed. */
void nvmtl_surf_share_register_provider(void *icd_handle)
{
    if (!icd_handle || g_ss_provider_installed) return;
    const char *e = getenv("NVMTL_PHX_SURFSHARE");
    if (!e || e[0] != '1') return;
    nvmtl_ss_available_fn available = (nvmtl_ss_available_fn)dlsym(icd_handle, "radv_darwin_surf_share_available");
    g_ss_set_provider = (nvmtl_ss_set_provider_fn)dlsym(icd_handle, "radv_darwin_surf_share_set_provider");
    nvmtl_ss_declare_target_fn declare = (nvmtl_ss_declare_target_fn)dlsym(icd_handle, "radv_darwin_surf_share_declare_target");
    nvmtl_ss_clear_target_fn clear = (nvmtl_ss_clear_target_fn)dlsym(icd_handle, "radv_darwin_surf_share_clear_target");
    nvmtl_ss_submit_receipt_fn receipt = (nvmtl_ss_submit_receipt_fn)dlsym(icd_handle, "radv_darwin_surf_share_submit_receipt");
    /* Additive: absent on an older dylib, in which case the host path imports an ordinary Host Bo. */
    g_ss_nominate = (nvmtl_ss_nominate_fn)dlsym(icd_handle, "radv_darwin_surf_share_nominate_host_bo_v2");
    g_ss_clear_nominate = (nvmtl_ss_clear_nominate_fn)dlsym(icd_handle, "radv_darwin_surf_share_clear_host_bo_v2");
    g_ss_import_result = (nvmtl_ss_import_result_fn)dlsym(icd_handle, "radv_darwin_surf_share_host_import_result");
    g_ss_nominate_available = g_ss_nominate && g_ss_clear_nominate && g_ss_import_result;
    g_ss_nominate_resolved = g_ss_nominate_available;
    /* Version 3 adds lifetime-keyed registration and the live epoch/authorization reads. An older dylib (v2 or
     * absent) keeps the old path: no connection is borrowed and the ordinary Host Bo is imported. */
    if (!available || !g_ss_set_provider || !declare || !clear || !receipt || available() != 3) {
        g_ss_set_provider = NULL;
        nvmtl_ss_log_once("phx surf-share: RADV provider ABI absent - old path");
        return;
    }
    memset(&g_ss_provider, 0, sizeof(g_ss_provider));
    g_ss_provider.version = 3;
    g_ss_provider.adopt_connection = nvmtl_ss_provider_adopt;
    g_ss_provider.clear_registration = nvmtl_ss_provider_clear;
    g_ss_provider.note_submit = nvmtl_ss_provider_note_submit_for;
    g_ss_provider.registration_epoch = nvmtl_ss_provider_registration_epoch;
    g_ss_provider.authorized = nvmtl_ss_provider_authorized;
    g_ss_set_provider(&g_ss_provider);
    g_ss_provider_installed = 1;
    if (!nvmtl_ss_ticket_hooks_installed) {
        // Only a versioned provider with the one-shot declare/receipt ABI can fence a frame. The call sequence
        // stays under nvmtl_submit_mutex; no global newest ticket is used.
        nvmtl_ss_declare_target = declare;
        nvmtl_ss_clear_target = clear;
        nvmtl_ss_submit_receipt = receipt;
        nvmtl_ss_ticket_hooks_installed = 1;
    }
    nvmtl_ss_log_once("phx surf-share: provider registered with RADV");
}

/* A cached export is valid only for the registration that made it. Caller holds g_ss_lock. */
static struct nvmtl_ss_binding *binding_locked(uint32_t surfaceID)
{
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
        if (g_ss_bindings[i].surfaceID == surfaceID && g_ss_bindings[i].connection == g_ss_connection &&
            g_ss_bindings[i].epoch == g_ss_epoch)
            return &g_ss_bindings[i];
    return NULL;
}

int nvmtl_surf_share_on(void)
{
    phx_ss_client *c;
    uint64_t epoch, connection, registration, now;

    pthread_mutex_lock(&g_ss_lock);
    if (g_ss_state == 1) {
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }

    /* Opt-in: the shared service changes who owns the backing, so it is never chosen by default. */
    const char *e = getenv("NVMTL_PHX_SURFSHARE");
    if (!e || e[0] != '1') {
        const int was = g_ss_state;
        if (g_ss_state < 0) g_ss_state = 0;
        pthread_mutex_unlock(&g_ss_lock);
        if (was < 0) nvmtl_ss_log_once("phx surf-share: off (NVMTL_PHX_SURFSHARE unset) - old path");
        return 0;
    }

    /* The process's registered connection, if RADV has opened one. It may be the incapable client retained from a
     * Hello that ran while the runtime gate was still 0; capability is re-read, never assumed from existence. */
    c = nvmtl_ss_borrowed_client_locked();
    if (c && phx_ss_capable(c)) {
        g_ss = c;
        g_ss_state = 1;
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }
    if (!c) {
        /* No connection yet: stay undecided and let a later bind look again after RADV registers one. */
        pthread_mutex_unlock(&g_ss_lock);
        return 0;
    }

    /* A concurrent caller is already renegotiating: wait for its Hello instead of sending a parallel one. */
    while (g_ss_retrying) pthread_cond_wait(&g_ss_retry_cv, &g_ss_lock);
    if (g_ss_state == 1) {
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }
    c = nvmtl_ss_borrowed_client_locked();
    if (c && phx_ss_capable(c)) {
        g_ss = c;
        g_ss_state = 1;
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }

    /* Rate limit: a bind-heavy frame path must not turn into a Hello storm. The attempt is recorded before the
     * I/O, so parallel callers that arrive after this point also fall back instead of queueing a second attempt. */
    now = nvmtl_ss_now_ns();
    if (now < g_ss_retry_after_ns) {
        pthread_mutex_unlock(&g_ss_lock);
        return 0;
    }
    g_ss_retry_after_ns = now + g_ss_retry_interval_ns;
    g_ss_retrying = 1;
    g_ss_retry_thread = pthread_self();
    epoch = g_ss_epoch;
    connection = g_ss_connection;
    registration = g_ss_registration;
    g_ss_retry_connection = connection;
    pthread_mutex_unlock(&g_ss_lock);

    /* Preflight immediately before the I/O: the identity captured above must still be the live one. A close/adopt
     * that already ran cannot be discovered only from the reply; the call is not made at all. The owner's close
     * additionally waits for this retry (nvmtl_ss_provider_clear), so IOServiceClose cannot overtake the call. */
    pthread_mutex_lock(&g_ss_lock);
    const int still = g_ss == c && g_ss_state != 1 && g_ss_connection == connection &&
                      g_ss_registration == registration && g_ss_epoch == epoch && !g_ss_deferred_clear &&
                      !g_ss_deferred_client;
    pthread_mutex_unlock(&g_ss_lock);

    const int capable = still ? phx_ss_renegotiate(c) : 0;   /* Hello on the SAME connection; opens/closes nothing */

    pthread_mutex_lock(&g_ss_lock);
    g_ss_retrying = 0;
    g_ss_retry_thread = 0;
    g_ss_retry_connection = 0;
    pthread_cond_broadcast(&g_ss_retry_cv);
    /* Accept the grant only if the registration did not change while the Hello was in flight. A close/re-adopt in
     * that window means the reply belongs to a connection that is no longer registered. */
    if (capable && g_ss == c && g_ss_connection == connection && g_ss_registration == registration &&
        g_ss_epoch == epoch && !g_ss_deferred_clear && !g_ss_deferred_client) {
        g_ss_state = 1;
        /* The gate-off lifetime's bindings (none can exist: EXPORT was refused) and submit receipts must not be
         * carried into the capable lifetime; the epoch is the registration identity both are keyed by. */
        g_ss_epoch++;
        nvmtl_ss_bindings_invalidate_locked();
        nvmtl_ss_log_once("phx surf-share: capability became available on the existing N48N connection");
    }
    const int state = g_ss_state;
    pthread_mutex_unlock(&g_ss_lock);
    return state;
}

#ifdef NVMTL_SS_TEST
/* Offline drills only: make the throttle deterministic and observe the cached state. Production never calls these. */
void nvmtl_ss_test_set_retry_interval(uint64_t ns)
{
    pthread_mutex_lock(&g_ss_lock);
    g_ss_retry_interval_ns = ns;
    pthread_mutex_unlock(&g_ss_lock);
}
void nvmtl_ss_test_reset_retry(void)
{
    pthread_mutex_lock(&g_ss_lock);
    g_ss_retry_after_ns = 0;
    pthread_mutex_unlock(&g_ss_lock);
}
int nvmtl_ss_test_state(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const int state = g_ss_state;
    pthread_mutex_unlock(&g_ss_lock);
    return state;
}
void nvmtl_ss_test_clear_registration(uint64_t connection, uint64_t registration)
{
    nvmtl_ss_provider_clear(connection, registration);
}
#endif

/* The IOSurface fourccs the kext's formatFromFourcc() accepts, in its order. A format outside this set has no
 * shared representation: binding it would be refused (BadArgument) and the caller would log a refusal per surface
 * for no reason, so it is mapped to 0 here and bind() is skipped by its caller. */
uint32_t nvmtl_surf_share_fourcc(uint32_t f)
{
    switch (f) {
    case 0x42475241u: return 1u;   /* 'BGRA' -> PHXN_SS_FMT_BGRA8 */
    case 0x52474241u: return 2u;   /* 'RGBA' -> PHXN_SS_FMT_RGBA8 */
    case 0x6C313072u: return 3u;   /* 'l10r' ARGB2101010 -> PHXN_SS_FMT_BGR10A2 */
    case 0x78663230u:              /* 'xf20' biplanar 10-bit */
    case 0x78343230u: return 4u;   /* 'x420' -> PHXN_SS_FMT_P010 */
    default:          return 0u;
    }
}

int nvmtl_surf_share_bind(uint32_t surfaceID, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                          uint32_t pitch, uint64_t length)
{
    if (!surfaceID || plane != 0 || !format || !width || !height || !pitch || !length || !nvmtl_surf_share_on())
        return -1;   /* plane 0 only and a known format: v1 has no independent plane-1 geometry to check */

    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    if (slot) { pthread_mutex_unlock(&g_ss_lock); return 0; }   /* already bound on THIS registration */
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
        if (!g_ss_bindings[i].surfaceID) { slot = &g_ss_bindings[i]; break; }
    if (!slot) {
        /* No free slot: a previous registration's entries may still be present because it was closed without a
         * provider clear. Reclaim only entries that no longer match this registration. */
        for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
            if (g_ss_bindings[i].surfaceID &&
                (g_ss_bindings[i].connection != g_ss_connection || g_ss_bindings[i].epoch != g_ss_epoch)) {
                slot = &g_ss_bindings[i]; break;
            }
    }
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
    const uint64_t connection = g_ss_connection;
    const uint64_t epoch = g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    if (!slot || !c) return -1;

    uint64_t cookie = 0;
    uint32_t bo = 0, status = 0;
    const int r = phx_ss_export(c, surfaceID, plane, format, width, height, pitch, 0, length,
                                PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookie, &bo, &status);
    if (r != PHX_SS_C_OK) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u export refused (%d/%u)", surfaceID, r, status);
        return -1;
    }
    pthread_mutex_lock(&g_ss_lock);
    /* The registration can change while export is outside the lock, and a concurrent bind of a DIFFERENT surface
     * can claim this very slot. Accept only a slot that is still free or still holds a superseded registration's
     * entry; refuse to overwrite a live binding (the old guard only looked for a duplicate of THIS surface, so the
     * losing surface overwrote the winner and its grant leaked). */
    int keep = 1, alreadyBound = 0;
    const int sameRegistration =
        g_ss == c && g_ss_connection == connection && g_ss_epoch == epoch && g_ss_state == 1;
    if (!sameRegistration) {
        keep = 0;   /* the export belongs to a registration that is no longer live: never cache it */
    } else if (binding_locked(surfaceID)) {
        keep = 0;   /* a concurrent bind of this same surface won: ours is a redundant grant */
        alreadyBound = 1;
    } else if (slot->surfaceID && slot->connection == connection && slot->epoch == epoch) {
        keep = 0;   /* a concurrent bind of a different surface claimed this slot in this registration */
    }
    if (keep) {
        slot->surfaceID = surfaceID;
        slot->bo = bo;
        slot->length = length;
        slot->connection = connection;
        slot->epoch = epoch;
    }
    pthread_mutex_unlock(&g_ss_lock);

    if (!keep) {
        /* This handle was exported by THIS connection, so only this connection may retire it. A slot that now
         * belongs to another surface's binding is left untouched. */
        (void)phx_ss_release(c, bo);
        return alreadyBound ? 0 : -1;
    }
    nvmtl_ss_log_once("phx surf-share: surface %u plane %u exported (bo %u, %llu bytes)", surfaceID, plane, bo,
                      (unsigned long long)length);
    nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=export surface=%u plane=%u fmt=%u %ux%u pitch=%u "
                           "len=%llu bo=%u conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane, format,
                           width, height, pitch, (unsigned long long)length, bo,
                           (unsigned long long)connection, (unsigned long long)epoch);
    return 0;
}

/* ARM one produced version and publish the exact ticket the kernel acknowledged. This is the production bridge from
 * the GPU completion mark to the fence: without COMPOSITE the fence never reaches Composited and the display path has
 * no version it may name. ARM/COMPOSITE are two calls so the seq we publish is the one the kernel returned after
 * binding the ticket to THIS connection, the surface object and its backing generation -- not a seq guessed from
 * this process's counter. `generation` is the registry generation the caller actually wrote; 0 selects the legacy
 * newest-per-surface behaviour for old callers/tests only. */
/* One publication is one protected operation: validate the receipt/binding, keep the borrowed client alive, and
 * make ARM + COMPOSITE while the registration cannot be closed or replaced underneath it. clear/adopt wait for
 * g_ss_publishing before touching g_ss/g_ss_connection, so an in-flight publication finishes on the connection that
 * submitted its ticket instead of being re-pointed at a replacement client. */
static int nvmtl_surf_share_publish_locked(uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                            const nvmtl_ss_publish_receipt_t *receipt, uint64_t *seqOut)
{
    int rc = -1;
    uint64_t acked = 0;
    uint32_t state = 0, status = 0, compState = 0;
    phx_ss_client *c = NULL;
    int clear_tickets = 0;
    phx_ss_client *deferred_client = NULL;
    g_ss_publishing++;
    g_ss_publish_active = 1;
    g_ss_publish_thread = pthread_self();
    /* Freeze the concrete borrowed client at entry, before any hook can switch registration. Never query the
     * process global again in this operation: an adopt from another thread may replace the global registration,
     * but the old receipt belongs to the client and connection captured here. */
    if (!surfaceID || !seq || g_ss_state != 1 || !g_ss) goto out;
    c = g_ss;
    if (receipt) {
        /* The numeric io_connect_t alone is not registration identity: close/reopen may reuse the number. The epoch
         * captured with the submit receipt must still be the live provider registration. */
        if (g_ss_connection != receipt->connection || g_ss_epoch != receipt->epoch ||
            g_ss_deferred_clear || g_ss_deferred_client)
            goto out;
        /* Validate the exact ticket while the registration is still ours. A second ticket for this generation is
         * not a substitute for the caller's receipt. Nothing here records a new ticket: a late completion must not
         * re-note a possibly revoked receipt into a replacement connection's ring. */
        if (!phx_ss_submit_recorded(receipt->seq, receipt->surfaceID, receipt->plane, receipt->generation)) goto out;
        seq = receipt->seq;
        surfaceID = receipt->surfaceID;
        plane = receipt->plane;
    }
    if (!binding_locked(surfaceID)) goto out;
    if (!c || g_ss != c || g_ss_state != 1) goto out;
    if (nvmtl_ss_test_after_validate) nvmtl_ss_test_after_validate(g_ss_connection);
    /* A reentrant close/re-register deferred at the boundary invalidates this operation before the first selector
     * call. It is applied on return; the caller keeps the copy/mark path. */
    if (g_ss_deferred_clear || g_ss_deferred_client || g_ss != c || g_ss_state != 1) goto out;

    const uint64_t armConnection = g_ss_connection;
    const uint64_t armEpoch = g_ss_epoch;
    const int arm = phx_ss_arm_acked(c, surfaceID, plane, seq, &state, &status, &acked);
    if (arm != PHX_SS_C_OK) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u arm of seq %llu refused (%d/%u)", surfaceID,
                                       (unsigned long long)seq, arm, status);
        nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=arm surface=%u plane=%u seq=%llu result=%d "
                               "state=%u status=%u ack=%llu conn=%llu epoch=%llu", (int)getpid(), surfaceID,
                               plane, (unsigned long long)seq, arm, state, status, (unsigned long long)acked,
                               (unsigned long long)armConnection, (unsigned long long)armEpoch);
        goto out;
    }
    /* Publish ONLY the exact ticket the kernel acknowledged. An empty or mismatched ACK is an ABI violation, not a
     * version: falling back to a guessed seq would publish a fence the service never bound. */
    if (!acked || acked != seq) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u arm ACK mismatch (local %llu, ack %llu)",
                                       surfaceID, (unsigned long long)seq, (unsigned long long)acked);
        nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=arm surface=%u plane=%u seq=%llu result=ack-mismatch "
                               "state=%u status=%u ack=%llu conn=%llu epoch=%llu", (int)getpid(), surfaceID,
                               plane, (unsigned long long)seq, state, status, (unsigned long long)acked,
                               (unsigned long long)armConnection, (unsigned long long)armEpoch);
        goto out;
    }
    nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=arm surface=%u plane=%u seq=%llu result=0 "
                           "state=%u status=%u ack=%llu conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                           (unsigned long long)seq, state, status, (unsigned long long)acked,
                           (unsigned long long)armConnection, (unsigned long long)armEpoch);
    if (nvmtl_ss_evidence()) {
        /* Read-only same-client query, opt-in only: proves READY names this exact version on the backing this
         * registration holds. It never changes publish success, fallback or ownership. */
        uint32_t readyState = 0, readyStatus = 0;
        const int ready = phx_ss_ready(c, surfaceID, plane, seq, &readyState, &readyStatus);
        nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=ready surface=%u plane=%u seq=%llu result=%d "
                               "state=%u status=%u conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                               (unsigned long long)seq, ready, readyState, readyStatus,
                               (unsigned long long)armConnection, (unsigned long long)armEpoch);
    }
    if (nvmtl_ss_test_after_arm) nvmtl_ss_test_after_arm(g_ss_connection);
    /* Same rule after ARM: the deferred registration change cannot redirect COMPOSITE to a replacement client. */
    if (g_ss_deferred_clear || g_ss_deferred_client || g_ss != c || g_ss_state != 1) goto out;
    const int comp = phx_ss_composite(c, surfaceID, plane, seq, &compState, &status);
    if (comp != PHX_SS_C_OK) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u composite of seq %llu refused (%d/%u)", surfaceID,
                                       (unsigned long long)seq, comp, status);
        nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=composite surface=%u plane=%u seq=%llu result=%d "
                               "state=%u status=%u conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                               (unsigned long long)seq, comp, compState, status,
                               (unsigned long long)armConnection, (unsigned long long)armEpoch);
        goto out;
    }
    nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=composite surface=%u plane=%u seq=%llu result=0 "
                           "state=%u status=%u conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                           (unsigned long long)seq, compState, status,
                           (unsigned long long)armConnection, (unsigned long long)armEpoch);
    if (seqOut) *seqOut = seq;
    rc = 0;
out:
    /* A reentrant close/re-register was recorded rather than allowed to swap the client mid-operation. Apply it
     * only now, once the caller's ARM/COMPOSITE are no longer in flight. */
    clear_tickets = g_ss_deferred_clear_tickets;
    deferred_client = g_ss_deferred_client;
    /* Return the auditable deferred registration change to the ordinary registration path only after the gate is
     * released; no late completion may re-note the old receipt into a replacement connection's ticket ring. */
    nvmtl_ss_apply_deferred_locked();
    g_ss_publish_active = 0;
    g_ss_publishing--;
    pthread_cond_signal(&g_ss_publish_cv);
    pthread_mutex_unlock(&g_ss_lock);
    if (clear_tickets) phx_ss_clear_submits();
    if (deferred_client) phx_ss_adopt_process_client((phx_ss_client *)deferred_client);
    return rc;
}

/* Legacy publish path: retain the exact-generation lookup for old callers/offline tests. The producer path must use
 * nvmtl_ss_publish_receipt() so it also names the submitting connection and registration epoch. */
static int nvmtl_surf_share_publish_at(uint32_t surfaceID, uint32_t plane, uint32_t generation, uint64_t *seqOut)
{
    if (seqOut) *seqOut = 0;
    if (!surfaceID || plane != 0 || !nvmtl_surf_share_on()) return -1;
    const uint64_t seq = generation
        ? phx_ss_submit_for_surface_generation(surfaceID, plane, generation)
        : phx_ss_last_submit_for_surface(surfaceID, plane, NULL);
    if (!seq) return -1;
    pthread_mutex_lock(&g_ss_lock);
    return nvmtl_surf_share_publish_locked(surfaceID, plane, seq, NULL, seqOut);
}

int nvmtl_ss_publish_receipt(const nvmtl_ss_publish_receipt_t *receipt, uint64_t *seqOut)
{
    if (seqOut) *seqOut = 0;
    if (!receipt || !receipt->connection || !receipt->epoch || !receipt->seq || !receipt->surfaceID ||
        !receipt->generation || receipt->plane != 0 || !nvmtl_surf_share_on())
        return -1;
    pthread_mutex_lock(&g_ss_lock);
    return nvmtl_surf_share_publish_locked(receipt->surfaceID, receipt->plane, receipt->seq, receipt, seqOut);
}

int nvmtl_surf_share_publish(uint32_t surfaceID, uint64_t *seqOut)
{
    return nvmtl_surf_share_publish_at(surfaceID, 0, 0, seqOut);
}

int nvmtl_ss_publish_frame(uint32_t surfaceID, uint32_t plane, uint32_t generation, uint64_t *seqOut)
{
    if (!surfaceID || !generation || plane != 0) return -1;
    return nvmtl_surf_share_publish_at(surfaceID, plane, generation, seqOut);
}

int nvmtl_surf_share_arm(uint32_t surfaceID)
{
    uint64_t seq = 0;
    return nvmtl_surf_share_publish(surfaceID, &seq);
}

int nvmtl_surf_share_release(uint32_t surfaceID)
{
    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
    if (!slot || !c || !slot->bo) { pthread_mutex_unlock(&g_ss_lock); return -1; }
    /* Pin the exact entry: a concurrent clear/re-adopt or a second surface's fresh bind can move it before the
     * unlock. RELEASE is issued on the connection that exported this BO, and only THAT entry may be retired. */
    struct nvmtl_ss_binding taken = *slot;
    *slot = (struct nvmtl_ss_binding){0};
    pthread_mutex_unlock(&g_ss_lock);

    const int r = phx_ss_release(c, taken.bo);
    return r == PHX_SS_C_OK ? 0 : -1;
}

/* The live cached grant for one surface, including the registration that exported it. binding_locked() already
 * requires the CURRENT connection and epoch, so a returned grant is live by construction. */
int nvmtl_surf_share_grant(uint32_t surfaceID, nvmtl_ss_grant *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!surfaceID || !out) return -1;
    pthread_mutex_lock(&g_ss_lock);
    const struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    if (slot && slot->bo) {
        out->bo = slot->bo;
        out->surfaceID = slot->surfaceID;
        out->connection = slot->connection;
        out->epoch = slot->epoch;
    }
    pthread_mutex_unlock(&g_ss_lock);
    return out->bo ? 0 : -1;
}

/* Publish the grant for exactly one upcoming host import. The Mesa side pairs (pointer, size) with the handle and
 * echoes (handle, connection, epoch) in the import's result, so ownership is decided by that result, never by the
 * mere existence of ssBo. */
int nvmtl_surf_share_nominate_grant(const nvmtl_ss_grant *grant, const void *base, uint64_t span,
                                    uint64_t *tokenOut)
{
    if (tokenOut) *tokenOut = 0;
    if (!grant || !grant->bo || !base || !span || !g_ss_nominate_available) return -1;
    /* Re-check the exact entry right before publishing: a clear/re-adopt or a rebound surface may have moved it
     * between grant() and here. */
    int live;
    pthread_mutex_lock(&g_ss_lock);
    const struct nvmtl_ss_binding *slot = binding_locked(grant->surfaceID);
    live = slot && slot->bo == grant->bo && slot->connection == grant->connection &&
           slot->epoch == grant->epoch && grant->connection == g_ss_connection && grant->epoch == g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    if (!live) return -1;
    const uint64_t token = g_ss_nominate(base, span, grant->bo, grant->connection, grant->epoch);
    if (!token) return -1;
    if (tokenOut) *tokenOut = token;
    nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=nominate surface=%u bo=%u conn=%llu epoch=%llu "
                           "span=%llu", (int)getpid(), grant->surfaceID, grant->bo,
                           (unsigned long long)grant->connection, (unsigned long long)grant->epoch,
                           (unsigned long long)span);
    return 0;
}

/* 0 only when the import that consumed `token` actually installed a wrapper for THIS grant's handle and the grant is
 * still the live binding of the same registration+epoch. Anything else is a fallback the caller must not own. */
int nvmtl_surf_share_claim_grant(const nvmtl_ss_grant *grant, uint64_t token)
{
    if (!grant || !grant->bo || !token || !g_ss_import_result) return -1;
    uint32_t handle = 0, wrapped = 0;
    uint64_t connection = 0, epoch = 0;
    if (g_ss_import_result(token, &handle, &connection, &epoch, &wrapped) != 0) return -1;
    nvmtl_ss_evidence_line("phx surf-evidence: pid=%d op=map surface=%u bo=%u handle=%u wrapped=%u conn=%llu "
                           "epoch=%llu", (int)getpid(), grant->surfaceID, grant->bo, handle, wrapped,
                           (unsigned long long)connection, (unsigned long long)epoch);
    if (!wrapped || handle != grant->bo || connection != grant->connection || epoch != grant->epoch) return -1;
    pthread_mutex_lock(&g_ss_lock);
    const struct nvmtl_ss_binding *slot = binding_locked(grant->surfaceID);
    const int owned = slot && slot->bo == grant->bo && slot->connection == grant->connection &&
                      slot->epoch == grant->epoch && grant->connection == g_ss_connection &&
                      grant->epoch == g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    return owned ? 0 : -1;
}

void nvmtl_surf_share_withdraw_nomination(uint64_t token)
{
    if (token && g_ss_clear_nominate) g_ss_clear_nominate(token);
}

/* Retire exactly this grant. A buffer from an earlier registration must NOT be RELEASEed on the replacement
 * connection: BO handles are per-connection, so the number can name a different grant there (a same-numbered new
 * grant is exactly what the fixture forces). With no live-registration entry for this identity, the grant belongs
 * to the dead connection, whose close frees it; this function then touches nothing. */
int nvmtl_surf_share_retire_grant(const nvmtl_ss_grant *grant)
{
    if (!grant || !grant->bo) return -1;
    pthread_mutex_lock(&g_ss_lock);
    if (grant->connection != g_ss_connection || grant->epoch != g_ss_epoch) {
        pthread_mutex_unlock(&g_ss_lock);
        return -1;   /* dead registration: never touch the live selector */
    }
    phx_ss_client *c = NULL;
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) {
        struct nvmtl_ss_binding *b = &g_ss_bindings[i];
        if (!b->surfaceID || b->bo != grant->bo || b->surfaceID != grant->surfaceID ||
            b->connection != grant->connection || b->epoch != grant->epoch)
            continue;
        *b = (struct nvmtl_ss_binding){0};
        c = nvmtl_ss_borrowed_client_locked();
        break;
    }
    pthread_mutex_unlock(&g_ss_lock);
    return c && phx_ss_release(c, grant->bo) == PHX_SS_C_OK ? 0 : -1;
}

void nvmtl_ss_test_set_nominate_available(int available)
{
    g_ss_nominate_available = available ? g_ss_nominate_resolved : 0;
}

int nvmtl_surf_share_import_host(uint32_t surfaceID, const void *base, uint64_t span,
                                 nvmtl_ss_host_import_fn import, void *ctx,
                                 nvmtl_ss_grant *grantOut, int *ownedOut)
{
    if (grantOut) memset(grantOut, 0, sizeof *grantOut);
    if (ownedOut) *ownedOut = 0;
    if (!import) return -1;

    nvmtl_ss_grant grant;
    uint64_t token = 0;
    const int nominated = nvmtl_surf_share_grant(surfaceID, &grant) == 0 &&
                          nvmtl_surf_share_nominate_grant(&grant, base, span, &token) == 0;
    int r = import(ctx, base, span);
    int owned = 0;
    if (nominated) {
        owned = nvmtl_surf_share_claim_grant(&grant, token) == 0;
        nvmtl_surf_share_withdraw_nomination(token);
    }
    if (r && nominated) {
        /* The nominated attempt failed: retry the ordinary host import WITHOUT a nomination. That retry creates a
         * Host Bo (or nothing), so it can never own the canonical grant. */
        r = import(ctx, base, span);
        owned = 0;
    }
    if (r == 0) {
        /* grantOut names the identity this import was NOMINATED with; without a nomination it is zero, so a
         * caller can never mistake a plain Host Bo for a grant-carrying import. */
        if (grantOut) {
            if (nominated) *grantOut = grant;
            else memset(grantOut, 0, sizeof *grantOut);
        }
        if (ownedOut) *ownedOut = owned;
    }
    return r;
}

void nvmtl_surf_share_close(void)
{
    /* RADV clears its registration before it closes the connection; drop our borrowed view here as well so no
     * later ARM can use a dead ticket. Snapshot the exact lifetime (a numeric number alone is not identity) and
     * let the provider clear path wait out an in-flight same-connection Hello before this connection goes away. */
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t connection = g_ss_connection;
    const uint64_t registration = g_ss_registration;
    pthread_mutex_unlock(&g_ss_lock);
    nvmtl_ss_provider_clear(connection, registration);
    pthread_mutex_lock(&g_ss_lock);
    g_ss = NULL;   /* borrowed: the winsys owns and closes it, and the kernel frees held Shared Bos at close */
    g_ss_state = 0;
    g_ss_connection = 0;
    g_ss_registration = 0;
    g_ss_retry_after_ns = 0;
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) g_ss_bindings[i] = (struct nvmtl_ss_binding){0};
    pthread_mutex_unlock(&g_ss_lock);
}
