//
//  nvmtl_surf_share.h — opt-in selector 23 inside the Metal plugin (NVMTLDriver).
//
// The plugin imports an IOSurface's own pages (VK_EXT_external_memory_host) or its family VRAM and writes them with
// RADV submits in this same process. With PhxBringup's shared-surface service enabled, the plugin can additionally
// EXPORT that plane once (so the display path and a second client have one canonical backing to reference) and ARM
// each produced version against the RADV submit that actually wrote it.
//
// Everything is opt-in and fail-open to the OLD path: with no env opt-in, no PhxBringup, an older kext, or the
// runtime gate off, every function returns -1 quickly and no selector-23 call is made. Nothing here changes what
// the plugin writes or when; it only reports it.
//
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Register the selector-23 provider into an already-dlopened libvulkan_radeon.
// Safe on any ICD: a missing ABI/version is silently ignored and the old path is retained.
void nvmtl_surf_share_register_provider(void *icd_handle);
// Provider callback: record a successful submit under its exact surface/plane/generation.
void nvmtl_ss_provider_note_submit_for(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation);

/* The exact receipt returned by one producer submit, including the connection that received its kernel ticket.
 * Production publication consumes this value; the surface/plane/generation/seq tuple alone is not enough because
 * tickets are scoped to the io_connect_t that made them. */
typedef struct {
    uint64_t connection;
    uint64_t epoch;
    uint64_t seq;
    uint32_t surfaceID, plane, generation;
} nvmtl_ss_publish_receipt_t;

/* Producer transaction: a caller that has just made a RADV submit on the borrowed N48N connection declares the
 * exact IOSurface backing that submit wrote. The ticket is recorded for that surface/plane/generation only; a
 * NULL gss sequence or a zero surface/generation records nothing. It is safe on the old path. */
int nvmtl_ss_note_submit_transaction(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation);

/* Publish ONE exact submit receipt. The receipt is the one captured under nvmtl_submit_mutex for this command
 * buffer: its connection must still be the registered submitter, its backing must still be bound, and ARM must ACK
 * the same seq before COMPOSITE. No newest-ticket lookup; a stale or closed-connection receipt is refused. Returns
 * 0 only after the kernel ACKed ARM and COMPOSITE for that exact receipt. */
int nvmtl_ss_publish_receipt(const nvmtl_ss_publish_receipt_t *receipt, uint64_t *seqOut);
/* Registration epoch, paired with nvmtl_ss_connection() and nvmtl_ss_registration(): all three are required to
 * prove a receipt belongs to the live registration rather than an earlier connection that reused the same
 * io_connect_t number. */
uint64_t nvmtl_ss_epoch(void);
/* RADV's per-context lifetime ordinal for the current registration (0 when none). */
uint64_t nvmtl_ss_registration(void);
/* Offline test hooks only: invoked while g_ss_lock is held at the two publication boundaries. Production leaves
 * both null. They let a fixture switch the borrowed client/registry exactly between validation and ARM, and
 * between ARM and COMPOSITE, without dereferencing a user pointer as a Mach port. */
extern void (*nvmtl_ss_test_after_validate)(uint64_t connection);
extern void (*nvmtl_ss_test_after_arm)(uint64_t connection);
/* Offline seam for a reentrant boundary hook: adopt an already-resolved client without calling back into the
 * process registry while the publication gate is held. Production never uses it. */
struct phx_ss_client;
void *nvmtl_ss_provider_adopt_client(struct phx_ss_client *c, uint64_t connection, uint64_t registration,
                                     int *capable_out);
/* Hook-safe clear for the offline boundary fixture: assumes the publication gate lock is already held. */
void nvmtl_ss_provider_clear_for_test(uint64_t connection, uint64_t registration);
/* Hook-safe adopt for the offline boundary fixture: assumes the publication gate lock is already held. */
void *nvmtl_ss_provider_adopt_client_for_test(struct phx_ss_client *c, uint64_t connection, uint64_t registration,
                                              int *capable_out);

/* Legacy publish path: looks up a ticket by exact generation in the process ring. Kept for old callers and tests;
 * the production frame path must use nvmtl_ss_publish_receipt() so it also names the submitting connection. */
int nvmtl_ss_publish_frame(uint32_t surfaceID, uint32_t plane, uint32_t generation, uint64_t *seqOut);

// 1 when the service is usable (this process's winsys connection is registered and the plugin is opted in); the
// plugin never opens a connection of its own -- see the CONNECTION note in the .c. If the registered connection was
// adopted while the runtime gate was off, this may re-send Hello on that SAME connection (rate-limited) and report 1
// once the gate opens. It never reattaches an already-imported ordinary Host Bo to a new grant.
int nvmtl_surf_share_on(void);

// The IOSurface pixel fourcc mapped to the wire format (PHXN_SS_FMT_*); 0 when the format has no shared form, in
// which case the caller must not bind. Kept next to the fourcc table the kext checks against.
uint32_t nvmtl_surf_share_fourcc(uint32_t pixelFormat);

// Bind one IOSurface plane to the shared service (EXPORT once per surface). `format` is a PHXN_SS_FMT_*.
// Returns 0 when bound (or already bound), -1 when the old path applies. Safe to call on every binding attempt.
int nvmtl_surf_share_bind(uint32_t surfaceID, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                          uint32_t pitch, uint64_t length);

// ARM a produced version for `surfaceID` against the newest RADV submit this process recorded, then publish the
// exact ticket the kernel acknowledged as COMPOSITE. The kernel binds the ticket to this connection and checks the
// surface reference and backing generation on both calls; a refusal is returned and nothing is guessed. Returns 0
// only when the exact (surface, plane, seq) reached Composited, -1 when there is no ticket, the surface is not
// bound, or either kernel call refused. `seqOut` receives the acked ticket when non-null.
int nvmtl_surf_share_publish(uint32_t surfaceID, uint64_t *seqOut);
// ARM only (kept for the plug-in's older callers and offline tests); this alone does NOT make a version composited.
int nvmtl_surf_share_arm(uint32_t surfaceID);

/* Canonical backing for a real producer that writes an IOSurface's own pages. After nvmtl_surf_share_bind() the
 * cached export's Shared Bo is this process's writable grant over the canonical backing. A grant names the exact
 * export AND the registration that made it, so a buffer from an earlier registration can never retire a newer
 * binding that happens to reuse the same kext handle number. */
typedef struct {
    uint32_t bo;          /* selector-23 Shared Bo handle (0 = no grant) */
    uint32_t surfaceID;   /* the exported surface */
    uint64_t connection;  /* registration that exported it */
    uint64_t epoch;       /* registration epoch (the number alone is not identity) */
} nvmtl_ss_grant;

/* The live cached grant for `surfaceID` on the current registration, or -1. */
int nvmtl_surf_share_grant(uint32_t surfaceID, nvmtl_ss_grant *out);

/* Lock-free binding-table generation: bumped on every export/release/clear that changes a cached grant's
 * identity. A caller that verified a grant at generation G may skip the g_ss_lock re-read while the generation
 * is still G (no binding changed underneath it). */
uint64_t nvmtl_surf_share_bindings_gen(void);

/* Live binding count in this process's current registration (lock-free approximate snapshot for proactive
 * keep-table reclamation under burst churn; authoritative checks still happen under g_ss_lock). */
unsigned nvmtl_surf_share_live_count(void);

/* Wave 14 (W14-NM2 / Item 250): structured SurfaceShare lifecycle counters for the exit-time telemetry
 * summary. exports/releases count successful kernel EXPORT/RELEASE calls; live is the current live binding
 * count; peak_live is the high-water mark since reset/process start. */
typedef struct {
    uint64_t exports;
    uint64_t releases;
    uint32_t live;
    uint32_t peak_live;
} nvmtl_surf_share_stats;

void nvmtl_surf_share_stats_get(nvmtl_surf_share_stats *out);
void nvmtl_surf_share_stats_reset(void);

/* Wave 11 (W11-NM1 / Item 235): process-level and surface-usage eligibility policy for selector-23 SurfaceShare.
 *
 * The kernel SurfaceShare registry is a single device-wide 64-entry table shared across all processes.
 * /Library/GPUBundles/nvmtl/nvrm610.conf sets NVMTL_PHX_SURFSHARE=1 globally so WindowServer can publish
 * direct-scanout swapchains to PhxAccel DCN. Ordinary desktop apps that merely inherit NVMTL_PHX_SURFSHARE=1
 * from global nvrm610.conf never import via PHXN_SS_OP_IMPORT and never publish ARM/COMPOSITE; keeping them on
 * selector-21 Host BO (zero-copy VK_EXT_external_memory_host) eliminates ~30-60 unused global SurfaceShare slots
 * without affecting WindowServer scanout or native-render/present/bus opt-in workloads. */
typedef struct {
    const char *env_surfshare;     /* getenv("NVMTL_PHX_SURFSHARE") */
    const char *progname;          /* getprogname() */
    int from_conf_default;         /* 1 iff NVMTLObjects.m loaded NVMTL_PHX_SURFSHARE from global nvrm610.conf */
    int native_optin;              /* 1 iff native render G1/G2, native present, or unified native bus opted in */
    int explicit_evidence;         /* 1 iff NVMTL_PHX_SS_EVIDENCE=1 explicitly opted in */
} nvmtl_ss_proc_policy_input;

int nvmtl_surf_share_process_eligible(const nvmtl_ss_proc_policy_input *in);

/* Called only by NVMTLObjects.m's nvmtl_conf_knobs() constructor when NVMTL_PHX_SURFSHARE was injected from
 * /Library/GPUBundles/nvmtl/nvrm610.conf (as opposed to an explicit process environment override). */
void nvmtl_surf_share_note_conf_default(int from_conf);

/* Surface-usage eligibility: Metal MTLTextureUsage bitmask values are Unknown=0, ShaderRead=1, ShaderWrite=2,
 * RenderTarget=4, PixelFormatView=16. Explicit read-only sampled surfaces (usage != 0 with neither ShaderWrite
 * nor RenderTarget, and !fbo && !drawable && !want_share) stay zero-copy Host BO via VK_EXT_external_memory_host
 * without consuming a global SurfaceShare slot. Writable/render-target/drawable/Unknown surfaces and surfaces
 * promoted on demand (nvmtl_surf_dirty, G1/G2 native render, or writable W9-WS aliases) bind selector-23. */
static inline int nvmtl_surf_share_usage_eligible(uint32_t usage, int fbo, int drawable, int want_share)
{
    if (want_share || fbo || drawable) return 1;
    if (usage == 0u) return 1; /* MTLTextureUsageUnknown */
    return (usage & (2u | 4u)) != 0u ? 1 : 0; /* ShaderWrite | RenderTarget */
}

/* Returns the selector-23 share cookie for a live exported `surfaceID` on the current registration, or -1.
 * Used exclusively in-process to pair an exported IOSurface with a borrowed VMID-B selector-23 IMPORT. */
int nvmtl_surf_share_cookie(uint32_t surfaceID, uint64_t *cookieOut);

/* Acquire a direct refcounted grant on a live bound surface (used by the VRAM backing path, which does not run
 * through the RADV host-import nomination seam). Increments the binding's wrapper refcount so
 * nvmtl_surf_share_retire_grant() releases the kernel slot cleanly on texture dealloc without double-release. */
int nvmtl_surf_share_acquire_direct_grant(uint32_t surfaceID, nvmtl_ss_grant *grantOut);

/* Release a live binding for `surfaceID` ONLY IF its wrapper refcount is 0 (no live Host/VRAM buffer owns it).
 * Used when an export was made ahead of an import/upgrade that then failed or fell back to owns == 0: frees the
 * unclaimed kernel SurfaceShare slot immediately while never disturbing another live owner (refs > 0). */
int nvmtl_surf_share_release_if_unowned(uint32_t surfaceID);

/* Pair one host-import attempt with the canonical grant: publishes a nomination carrying (handle, connection,
 * epoch) to the paired RADV. Returns 0 and sets *tokenOut; -1 when the RADV has no nomination ABI, the grant is not
 * the live binding, or the argument is bad. Nothing is claimed by this call. */
int nvmtl_surf_share_nominate_grant(const nvmtl_ss_grant *grant, const void *base, uint64_t span,
                                    uint64_t *tokenOut);

/* Ask RADV what that exact token's import actually produced. Returns 0 ONLY when the wrapper installed by the
 * import is exactly this grant's kext handle and still the live binding on the same connection/epoch; every
 * fallback (no wrapper, duplicate view, superseded nomination, registration change) returns -1. */
int nvmtl_surf_share_claim_grant(const nvmtl_ss_grant *grant, uint64_t token);

/* Withdraw a nomination whose import is over (no-op once consumed/superseded). */
void nvmtl_surf_share_withdraw_nomination(uint64_t token);

/* Retire this exact grant after the buffer that wrapped it is gone. A grant from an earlier registration never
 * touches the replacement connection's selector (its per-connection handle space may name a different grant); the
 * kernel frees it when that connection closes. Returns 0 only when THIS registration's exact entry was released. */
int nvmtl_surf_share_retire_grant(const nvmtl_ss_grant *grant);

/* Host import with the nomination/consume/claim sequence tied to one import. `import` is the ordinary host import
 * (0 on success, nonzero on failure, exactly like nvmtl_vk_buffer_import_host). The nominated attempt is retried
 * once WITHOUT a nomination if it fails, and that retry can never own the grant. On success *grantOut receives the
 * identity the successful import was nominated with (zero when none) and *ownedOut is 1 only when the import
 * actually wrapped that exact grant and it is still the live binding. */
typedef int (*nvmtl_ss_host_import_fn)(void *ctx, const void *base, uint64_t span);
int nvmtl_surf_share_import_host(uint32_t surfaceID, const void *base, uint64_t span,
                                 nvmtl_ss_host_import_fn import, void *ctx,
                                 nvmtl_ss_grant *grantOut, int *ownedOut);

/* Offline test hook only: model an ICD without the nomination ABI by making the v2 symbols unavailable (0) or
 * restoring whatever register_provider resolved (1). Production never calls it. */
void nvmtl_ss_test_set_nominate_available(int available);
#ifdef NVMTL_SS_TEST
/* Offline test hooks only (compiled only into the fixture): force or reset the bounded
 * NVMTL_PHX_SS_EVIDENCE decision and read it through the production cache. Production has no such symbols
 * and reads the environment once, race-free. */
void nvmtl_ss_test_set_evidence(int on);
void nvmtl_ss_test_reset_evidence(void);
int nvmtl_ss_test_evidence_on(void);
/* Offline test hooks for the unified-log mirror (the WindowServer /dev/null case): force the default-off
 * os_log decision, redirect the mirrored line to a capture, and read the bounded-line counter. */
void nvmtl_ss_test_set_unified(int on);
void nvmtl_ss_test_reset_unified(void);
void nvmtl_ss_test_set_unified_sink(void (*sink)(const char *));
unsigned nvmtl_ss_test_unified_lines(void);
/* Number of (surface, connection, epoch) buckets that emitted their one bounded `op=evidence-budget` marker. */
unsigned nvmtl_ss_test_unified_exhausted(void);
/* Time-sampled unified mode: force the interval (ms) and read the bounded total / window markers. */
void nvmtl_ss_test_set_sample_ms(int ms);
unsigned nvmtl_ss_test_sample_lines(void);
unsigned nvmtl_ss_test_sample_markers(void);
/* Force the rolling per-window sampled budget (0 = production formula) and the window length (0 = one hour), and
 * read the budget the production formula would grant for a given interval. Offline only. */
void nvmtl_ss_test_set_sample_budget(unsigned lines);
void nvmtl_ss_test_set_sample_window_ns(unsigned long long ns);
unsigned nvmtl_ss_test_sample_budget(int ms);
/* Make the capability-retry throttle deterministic, and observe the cached state, in the offline drill. */
void nvmtl_ss_test_set_retry_interval(uint64_t ns);
void nvmtl_ss_test_reset_retry(void);
int nvmtl_ss_test_state(void);
/* Drive the monotonic clock the throttle reads (NULL restores CLOCK_MONOTONIC), so a drill can place two fresh
 * surface binds on either side of the recorded retry deadline without sleeping. */
void nvmtl_ss_test_set_now(uint64_t (*fn)(void));
/* Drive the provider's real clear path (which waits for the in-flight Hello on that numeric connection) for an
 * OLD lifetime, as Mesa does when a replaced context is destroyed. Offline only. */
void nvmtl_ss_test_clear_registration(uint64_t connection, uint64_t registration);
#endif

// RELEASE the bound Bo for one surface (exactly once; the entry is dropped).
int nvmtl_surf_share_release(uint32_t surfaceID);

/* Wave 14E (Item 259): PROCESS-EXIT teardown only. Releases every SurfaceShare binding owned by this process's
 * current registration and clears the binding table (live -> 0), returning the number of kernel RELEASE calls that
 * succeeded. Idempotent: a second call finds no bindings and issues no selector call. Later wrapper destructors
 * see no binding and never double-release. MUST only be called from the process-exit (atexit) path: during normal
 * runtime the CFGetRetainCount <= 1 dead-reclaim rule remains the safe policy so active windows/submissions are
 * never disturbed. */
unsigned nvmtl_surf_share_release_all_for_exit(void);

// Drop every binding and close the client. The kernel also frees any remaining Shared Bo when the connection closes.
void nvmtl_surf_share_close(void);

#ifdef __cplusplus
}
#endif
