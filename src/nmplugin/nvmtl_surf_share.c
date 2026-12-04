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
#include <dlfcn.h>

#define NVMTL_SS_MAX_SURFACES 64

struct nvmtl_ss_binding {
    uint32_t surfaceID;
    uint32_t bo;
    uint64_t length;
};

static pthread_mutex_t g_ss_lock = PTHREAD_MUTEX_INITIALIZER;
static phx_ss_client *g_ss;            /* BORROWED from the process registry; never closed here */
static int g_ss_state = -1;            /* -1 not decided (retry), 0 unavailable (old path), 1 usable */
static struct nvmtl_ss_binding g_ss_bindings[NVMTL_SS_MAX_SURFACES];
static unsigned g_ss_log;

static void nvmtl_ss_log_once(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void nvmtl_ss_log_once(const char *fmt, ...)
{
    if (g_ss_log++ >= 8) return;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}

/* Provider installed into the RADV Darwin winsys (mesa-patches-phoenix 0008).
 * It lets RADV hand us the exact N48N connection that receives submit tickets,
 * and calls us after every successful submit. This plugin owns the mapping from
 * a submit ticket to the IOSurface it wrote; the kernel, not this table, proves
 * that the ticket belongs to the connection and the backing generation. */
struct nvmtl_ss_provider_v1 {
    uint32_t version;
    void *(*adopt_connection)(uint64_t connection, int *capable_out);
    void (*clear_registration)(uint64_t connection);
    /* The ticket and its exact producer-declared surface/plane/generation. */
    void (*note_submit)(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation);
};
typedef void (*nvmtl_ss_set_provider_fn)(const struct nvmtl_ss_provider_v1 *);
typedef int (*nvmtl_ss_available_fn)(void);
nvmtl_ss_declare_target_fn nvmtl_ss_declare_target;
nvmtl_ss_clear_target_fn nvmtl_ss_clear_target;
nvmtl_ss_submit_receipt_fn nvmtl_ss_submit_receipt;

static nvmtl_ss_set_provider_fn g_ss_set_provider;
static struct nvmtl_ss_provider_v1 g_ss_provider;
static int g_ss_provider_installed;
static int nvmtl_ss_ticket_hooks_installed;
static uint64_t g_ss_connection;   /* exact io_connect_t RADV adopted; 0 on the old path */

/* Offline tests cannot turn a fake transport pointer into an io_connect_t (that would dereference a user
 * pointer as a Mach port). They install a fake factory and call this seam with the fake transport's integer
 * identity; it runs the same adoption path with an already-registered C client. Production never uses it. */
void *nvmtl_ss_provider_adopt_for_test(uint64_t connection, int *capable_out)
{
    phx_ss_client *c = phx_ss_process_client();
    if (!c) return NULL;
    pthread_mutex_lock(&g_ss_lock);
    g_ss = c;
    g_ss_state = 1;
    g_ss_connection = connection;
    pthread_mutex_unlock(&g_ss_lock);
    if (capable_out) *capable_out = 1;
    return c;
}

static void *nvmtl_ss_provider_adopt(uint64_t connection, int *capable_out)
{
    phx_ss_client *c = phx_ss_adopt_n48n_connection(connection, capable_out);
    pthread_mutex_lock(&g_ss_lock);
    g_ss = c;
    g_ss_state = c ? 1 : 0;
    g_ss_connection = c ? connection : 0;
    pthread_mutex_unlock(&g_ss_lock);
    if (c) nvmtl_ss_log_once("phx surf-share: adopted the RADV N48N connection");
    return c;
}

static phx_ss_client *nvmtl_ss_borrowed_client(void)
{
    phx_ss_client *c = phx_ss_process_client();
    pthread_mutex_lock(&g_ss_lock);
    if (c && g_ss != c) { g_ss = c; g_ss_state = 1; }
    pthread_mutex_unlock(&g_ss_lock);
    return c;
}

/* Same refresh as nvmtl_ss_borrowed_client(), for callers that already hold g_ss_lock.
 * Non-recursive mutexes make the unlocked helper unsafe inside bind/publish/release. */
static phx_ss_client *nvmtl_ss_borrowed_client_locked(void)
{
    phx_ss_client *c = phx_ss_process_client();
    if (c && g_ss != c) { g_ss = c; g_ss_state = 1; }
    return c;
}

/* Mesa passes the exact connection being destroyed. A different connection's close must not clear this one's
 * provider, registration or submit tickets: each io_connect_t owns its own tickets. */
static void nvmtl_ss_provider_clear(uint64_t connection)
{
    pthread_mutex_lock(&g_ss_lock);
    if (connection && g_ss_connection && connection != g_ss_connection) {
        pthread_mutex_unlock(&g_ss_lock);
        return;
    }
    g_ss = NULL;
    g_ss_state = 0;
    g_ss_connection = 0;
    pthread_mutex_unlock(&g_ss_lock);
    // Drop the process registration before the owner (RADV) closes this io_connect_t.
    phx_ss_adopt_process_client(NULL);
    /* No exact-receipt publication may survive the closing connection, even if an older copy/mark caller kept a
     * generation/ticket pair in the process-wide ring. */
    phx_ss_clear_submits();
    nvmtl_ss_log_once("phx surf-share: connection registration cleared before close");
}

uint64_t nvmtl_ss_connection(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t connection = g_ss_connection;
    pthread_mutex_unlock(&g_ss_lock);
    return connection;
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
    /* Version 2 adds connection-scoped clear/declare/receipt; an older dylib keeps the old path. */
    if (!available || !g_ss_set_provider || !declare || !clear || !receipt || available() != 2) {
        g_ss_set_provider = NULL;
        nvmtl_ss_log_once("phx surf-share: RADV provider ABI absent - old path");
        return;
    }
    memset(&g_ss_provider, 0, sizeof(g_ss_provider));
    g_ss_provider.version = 2;
    g_ss_provider.adopt_connection = nvmtl_ss_provider_adopt;
    g_ss_provider.clear_registration = nvmtl_ss_provider_clear;
    g_ss_provider.note_submit = nvmtl_ss_provider_note_submit_for;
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

/* The plugin may hand the same surface to many wrappers; the registry's entry is per surface, so the binding is
 * keyed by ID and held for the process lifetime (or until an explicit release). Caller holds g_ss_lock. */
static struct nvmtl_ss_binding *binding_locked(uint32_t surfaceID)
{
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
        if (g_ss_bindings[i].surfaceID == surfaceID) return &g_ss_bindings[i];
    return NULL;
}

int nvmtl_surf_share_on(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const int state = g_ss_state;
    pthread_mutex_unlock(&g_ss_lock);
    if (state >= 0) return state;

    /* Opt-in: the shared service changes who owns the backing, so it is never chosen by default. */
    const char *e = getenv("NVMTL_PHX_SURFSHARE");
    if (!e || e[0] != '1') {
        pthread_mutex_lock(&g_ss_lock);
        if (g_ss_state < 0) g_ss_state = 0;
        const int now = g_ss_state;
        pthread_mutex_unlock(&g_ss_lock);
        nvmtl_ss_log_once("phx surf-share: off (NVMTL_PHX_SURFSHARE unset) - old path");
        return now;
    }

    /* The process's registered connection, if the winsys has opened one yet. If not, stay undecided (-1) and let
     * a later bind look again: the plugin can be used before RADV has opened its shared connection. */
    phx_ss_client *c = nvmtl_ss_borrowed_client();
    pthread_mutex_lock(&g_ss_lock);
    if (g_ss_state < 0 && c) {
        g_ss = c;
        g_ss_state = 1;
        nvmtl_ss_log_once("phx surf-share: on (borrowing the winsys connection)");
    }
    const int now = g_ss_state;
    pthread_mutex_unlock(&g_ss_lock);
    return now;
}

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
    if (binding_locked(surfaceID)) { pthread_mutex_unlock(&g_ss_lock); return 0; }   /* already bound */
    struct nvmtl_ss_binding *slot = NULL;
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
        if (!g_ss_bindings[i].surfaceID) { slot = &g_ss_bindings[i]; break; }
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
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
    slot->surfaceID = surfaceID;
    slot->bo = bo;
    slot->length = length;
    pthread_mutex_unlock(&g_ss_lock);
    nvmtl_ss_log_once("phx surf-share: surface %u plane %u exported (bo %u, %llu bytes)", surfaceID, plane, bo,
                      (unsigned long long)length);
    return 0;
}

/* ARM one produced version and publish the exact ticket the kernel acknowledged. This is the production bridge from
 * the GPU completion mark to the fence: without COMPOSITE the fence never reaches Composited and the display path has
 * no version it may name. ARM/COMPOSITE are two calls so the seq we publish is the one the kernel returned after
 * binding the ticket to THIS connection, the surface object and its backing generation -- not a seq guessed from
 * this process's counter. `generation` is the registry generation the caller actually wrote; 0 selects the legacy
 * newest-per-surface behaviour for old callers/tests only. */
static int nvmtl_surf_share_publish_seq(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t *seqOut)
{
    if (seqOut) *seqOut = 0;
    if (!surfaceID || !seq || !nvmtl_surf_share_on()) return -1;
    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *b = binding_locked(surfaceID);
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
    pthread_mutex_unlock(&g_ss_lock);
    if (!b || !c) return -1;

    uint32_t state = 0, status = 0;
    uint64_t acked = 0;
    /* ARM uses the exact seq from the submit receipt determined before this call. The kernel ACK must name that
     * same seq before COMPOSITE; a discrepancy is a refusal, never a reason to republish a different ticket. */
    const int arm = phx_ss_arm_acked(c, surfaceID, plane, seq, &state, &status, &acked);
    if (arm != PHX_SS_C_OK) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u arm of seq %llu refused (%d/%u)", surfaceID,
                                       (unsigned long long)seq, arm, status);
        return -1;
    }
    /* Publish ONLY the exact ticket the kernel acknowledged. An empty or mismatched ACK is a kernel/ABI violation,
     * not a version: falling back to the locally guessed seq would publish a fence the service never bound. */
    if (!acked || acked != seq) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u arm ACK mismatch (local %llu, ack %llu)",
                                       surfaceID, (unsigned long long)seq, (unsigned long long)acked);
        return -1;
    }
    uint32_t compState = 0;
    const int comp = phx_ss_composite(c, surfaceID, plane, seq, &compState, &status);
    if (comp != PHX_SS_C_OK) {
        /* The version stays Ready: the display will not name it as Presented, and the next completion retains. A
         * CANCEL is not issued here because the ticket may simply be in flight (the fence owns its own deadline). */
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u composite of seq %llu refused (%d/%u)", surfaceID,
                                       (unsigned long long)seq, comp, status);
        return -1;
    }
    if (seqOut) *seqOut = seq;
    return 0;
}

/* Legacy publish path: retain the exact-generation lookup for old callers/offline tests. A producer that has the
 * submit receipt must use nvmtl_ss_publish_receipt() instead, which also verifies the connection identity. */
static int nvmtl_surf_share_publish_at(uint32_t surfaceID, uint32_t plane, uint32_t generation, uint64_t *seqOut)
{
    if (!surfaceID || plane != 0 || !nvmtl_surf_share_on()) return -1;
    const uint64_t seq = generation
        ? phx_ss_submit_for_surface_generation(surfaceID, plane, generation)
        : phx_ss_last_submit_for_surface(surfaceID, plane, NULL);
    return nvmtl_surf_share_publish_seq(surfaceID, plane, seq, seqOut);
}

int nvmtl_ss_publish_receipt(const nvmtl_ss_publish_receipt_t *receipt, uint64_t *seqOut)
{
    if (seqOut) *seqOut = 0;
    if (!receipt || !receipt->connection || !receipt->seq || !receipt->surfaceID || !receipt->generation ||
        receipt->plane != 0 || !nvmtl_surf_share_on())
        return -1;
    /* Connection identity is part of the receipt. A receipt captured before a close/re-registration must never
     * be used through the new connection, even if the kernel happens to reuse the io_connect_t name. */
    if (nvmtl_ss_connection() != receipt->connection) return -1;
    /* The ticket for this exact sequence must still be recorded for the same backing. A second ticket for the
     * same generation is not a substitute for the caller's receipt: generate 4 must not publish ticket 5. */
    if (!phx_ss_submit_recorded(receipt->seq, receipt->surfaceID, receipt->plane, receipt->generation))
        return -1;
    return nvmtl_surf_share_publish_seq(receipt->surfaceID, receipt->plane, receipt->seq, seqOut);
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
    struct nvmtl_ss_binding *b = binding_locked(surfaceID);
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
    uint32_t bo = b ? b->bo : 0;
    pthread_mutex_unlock(&g_ss_lock);
    if (!b || !c || !bo) return -1;

    const int r = phx_ss_release(c, bo);
    /* Either way the binding is gone: a handle the service no longer knows must not be reused by this plugin. */
    pthread_mutex_lock(&g_ss_lock);
    b = binding_locked(surfaceID);
    if (b) { b->surfaceID = 0; b->bo = 0; b->length = 0; }
    pthread_mutex_unlock(&g_ss_lock);
    return r == PHX_SS_C_OK ? 0 : -1;
}

void nvmtl_surf_share_close(void)
{
    /* RADV clears its registration before it closes the connection; drop our
     * borrowed view here as well so no later ARM can use a dead ticket. */
    nvmtl_ss_provider_clear(g_ss_connection);
    pthread_mutex_lock(&g_ss_lock);
    g_ss = NULL;   /* borrowed: the winsys owns and closes it, and the kernel frees held Shared Bos at close */
    g_ss_state = 0;
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) g_ss_bindings[i] = (struct nvmtl_ss_binding){0};
    pthread_mutex_unlock(&g_ss_lock);
}
