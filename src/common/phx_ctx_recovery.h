/* SPDX-License-Identifier: MIT */
/*
 * phx_ctx_recovery.h — Pure C11 per-context GPU hang isolation & self-healing
 * recovery state machine for NullArc (PhxBringup kernel + NVMTLDriver userspace).
 *
 * Design invariants:
 *   - Pure C11, freestanding-friendly (<stdint.h>, <stddef.h>, <stdbool.h> only).
 *     Zero heap allocations, zero OS/IOKit/STL dependencies, fixed bounded
 *     static capacity suitable for kernel IRQ/watchdog paths and userspace
 *     mirrors alike.
 *   - Caller-serialized (lock-friendly): no internal locks are acquired; the
 *     embedder holds its own scheduler/device lock (e.g. PhxBringup gpuLock or
 *     NVMTLDriver mutex) across mutating calls.
 *   - Compositor immunity: PHX_CTX_ROLE_COMPOSITOR (WindowServer) is NEVER
 *     hard-banned. It receives priority recovery and grace so a desktop session
 *     cannot be locked out by a fault or by a misbehaving client app queued
 *     ahead of it.
 *   - Escalation ladder per hang event:
 *       1. PHX_RECOVERY_QUEUE_RESET  (single-queue/single-VMID wave kill or
 *                                     MES per-queue reset; zero impact on peers)
 *       2. PHX_RECOVERY_SOFT_RESET   (GFX/compute soft reset when queue reset
 *                                     fails or ring is wedged; innocent peers
 *                                     notified/replayed, guilty penalized)
 *       3. PHX_RECOVERY_CTX_BAN      (guilty non-compositor context exceeding
 *                                     threshold in sliding window is banned
 *                                     until process exit or cooldown expiry,
 *                                     fast-rejecting future submits with EIO /
 *                                     DEVICE_LOST without re-hanging the GPU)
 *       4. PHX_RECOVERY_FAIL_CLOSED  (safety valve when a soft-reset storm
 *                                     occurs across multiple independent
 *                                     contexts, disabling GFXOFF & native
 *                                     opt-in while keeping display alive)
 *   - Innocent-vs-guilty batch attribution: phx_ctx_recovery_classify_batch()
 *     separates the oldest unfinished submission (guilty) from later queued
 *     submissions (innocent), ensuring an innocent WindowServer frame queued
 *     behind a wedged app shader is never blamed or banned.
 */

#ifndef PHX_CTX_RECOVERY_H
#define PHX_CTX_RECOVERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed static capacities (matches PhxBringup's kMaxCtx = 96 and kDepth = 64). */
#define PHX_CTX_RECOVERY_MAX_CONTEXTS        96u
#define PHX_CTX_RECOVERY_MAX_FAULT_EVENTS    16u
#define PHX_CTX_RECOVERY_MAX_STORM_EVENTS    16u
#define PHX_CTX_RECOVERY_MAX_BATCH_ENTRIES   64u

/* Monotonic nanosecond helper constants. */
#define PHX_CTX_NS_PER_MS                    1000000ull
#define PHX_CTX_NS_PER_SEC                   1000000000ull

/* Default policy thresholds (tunable via phx_ctx_recovery_config_t). */
#define PHX_CTX_DEFAULT_WINDOW_NS            (60ull * PHX_CTX_NS_PER_SEC)
#define PHX_CTX_DEFAULT_BAN_THRESHOLD        3u
#define PHX_CTX_DEFAULT_PAGEFAULT_THRESHOLD  5u
#define PHX_CTX_DEFAULT_COOLDOWN_NS          (30ull * PHX_CTX_NS_PER_SEC)
#define PHX_CTX_DEFAULT_STORM_WINDOW_NS      (30ull * PHX_CTX_NS_PER_SEC)
#define PHX_CTX_DEFAULT_STORM_RESETS         4u
#define PHX_CTX_DEFAULT_STORM_DISTINCT_CTXS  2u
#define PHX_CTX_DEFAULT_SYSTEM_BAN_MULT      2u

/* Context role classification. */
typedef enum phx_ctx_role {
    PHX_CTX_ROLE_APP           = 0, /* Normal user application (default) */
    PHX_CTX_ROLE_COMPUTE_MEDIA = 1, /* Compute / ML / MPS / WebGPU / VCN media */
    PHX_CTX_ROLE_SYSTEM        = 2, /* Privileged/system daemon (higher threshold) */
    PHX_CTX_ROLE_COMPOSITOR    = 3  /* WindowServer: NEVER hard-banned, priority recovery */
} phx_ctx_role_t;

/* Recovery escalation action returned for a hang or fault event. */
typedef enum phx_recovery_action {
    PHX_RECOVERY_NONE        = 0, /* No hardware recovery needed */
    PHX_RECOVERY_QUEUE_RESET = 1, /* Stage 1: per-queue / single-VMID wave kill or MES queue reset */
    PHX_RECOVERY_SOFT_RESET  = 2, /* Stage 2: GFX/compute soft reset (ring wedged / queue reset failed) */
    PHX_RECOVERY_CTX_BAN     = 3, /* Stage 3: ban guilty non-compositor context (fast-reject submits) */
    PHX_RECOVERY_FAIL_CLOSED = 4  /* Stage 4: soft-reset storm safety valve; disable GFXOFF & native opt-in */
} phx_recovery_action_t;

/* Fault / hang trigger kind fed into the state machine. */
typedef enum phx_hang_event_kind {
    PHX_HANG_EVENT_TIMEOUT        = 0, /* Watchdog detected stalled fence on queue */
    PHX_HANG_EVENT_QUEUE_RESET_OK = 1, /* Stage 1 queue/VMID reset freed the queue */
    PHX_HANG_EVENT_QUEUE_RESET_FAIL = 2, /* Stage 1 failed; queue still wedged -> escalate */
    PHX_HANG_EVENT_SOFT_RESET_DONE  = 3, /* Stage 2 soft reset completed */
    PHX_HANG_EVENT_PAGE_FAULT     = 4  /* GPUVM page fault (GCVM / MMHUB) attributed to context */
} phx_hang_event_kind_t;

/* Fast-path submission admission verdict (returned on every submit check). */
typedef enum phx_submit_verdict {
    PHX_SUBMIT_ALLOW             = 0, /* Context is healthy; admit submission */
    PHX_SUBMIT_REJECT_BANNED     = 1, /* Context banned (return EIO / VK_ERROR_DEVICE_LOST) */
    PHX_SUBMIT_REJECT_FAIL_CLOSED = 2, /* Device in fail-closed valve (non-compositor refused) */
    PHX_SUBMIT_ALLOW_DEGRADED    = 3  /* Compositor allowed during fail-closed (display preserved) */
} phx_submit_verdict_t;

/* Attribution verdict for each in-flight submission in a wedged queue batch. */
typedef enum phx_batch_blame {
    PHX_BLAME_COMPLETED = 0, /* seq <= hw_fence: already retired before hang */
    PHX_BLAME_GUILTY    = 1, /* Oldest unfinished submission (or same ctx/VMID as guilty head) */
    PHX_BLAME_INNOCENT  = 2  /* Queued behind guilty submission on a different context */
} phx_batch_blame_t;

/* Return status for state-machine API calls. */
typedef enum phx_ctx_rec_status {
    PHX_CTX_REC_OK           = 0,
    PHX_CTX_REC_ERR_INVALID  = 1, /* NULL pointer or invalid argument */
    PHX_CTX_REC_ERR_FULL     = 2, /* Context table exhausted (96 active contexts) */
    PHX_CTX_REC_ERR_NOTFOUND = 3, /* Context not registered */
    PHX_CTX_REC_ERR_EXISTS   = 4  /* Duplicate active ctx_id */
} phx_ctx_rec_status_t;

/* Per-context lifecycle state. */
typedef enum phx_ctx_state {
    PHX_CTX_STATE_FREE    = 0,
    PHX_CTX_STATE_HEALTHY = 1,
    PHX_CTX_STATE_WARNED  = 2, /* Experienced hang(s) within window, below ban threshold */
    PHX_CTX_STATE_BANNED  = 3  /* Banned from further submissions until cooldown/restart */
} phx_ctx_state_t;

/* Policy configuration. Zero-initialized or populated by phx_ctx_recovery_default_config(). */
typedef struct phx_ctx_recovery_config {
    uint64_t hang_window_ns;           /* Sliding window for hang/fault counting */
    uint64_t ban_cooldown_ns;          /* Cooldown before banned context may unban (0 = until exit) */
    uint64_t storm_window_ns;          /* Sliding window for multi-context soft-reset storm detection */
    uint32_t app_ban_hang_threshold;   /* Hangs in window to ban APP / COMPUTE_MEDIA */
    uint32_t app_ban_fault_threshold;  /* GPUVM page faults in window to ban APP / COMPUTE_MEDIA */
    uint32_t system_ban_multiplier;    /* Threshold multiplier for PHX_CTX_ROLE_SYSTEM (>= 1) */
    uint32_t storm_soft_reset_limit;   /* Soft resets in storm_window_ns to trigger FAIL_CLOSED */
    uint32_t storm_distinct_ctx_min;   /* Minimum independent guilty contexts to qualify as storm */
    bool     allow_cooldown_unban;     /* True: expired cooldown allows clean unban; false: sticky until exit */
} phx_ctx_recovery_config_t;

/* Per-context tracking entry (fixed size, no pointers, zero heap). */
typedef struct phx_ctx_entry {
    uint32_t       ctx_id;             /* Kernel GPUVM ctx (1..96) or userspace context handle */
    int32_t        pid;                /* Owning process PID */
    uint32_t       pid_gen;            /* Monotonic generation tag to prevent PID reuse aliasing */
    uint32_t       vmid;               /* Last bound hardware VMID (8..15, or 0 if unbound) */
    phx_ctx_role_t role;               /* Context criticality class */
    phx_ctx_state_t state;             /* Current health/ban state */

    uint32_t       hang_count;         /* Total hangs attributed to this context (lifetime) */
    uint32_t       page_fault_count;   /* Total GPUVM page faults attributed (lifetime) */
    uint32_t       window_hangs;       /* Hangs currently inside sliding window */
    uint32_t       window_page_faults; /* Page faults currently inside sliding window */
    uint32_t       consecutive_hangs;  /* Consecutive hangs without a healthy completion */
    uint32_t       queue_resets;       /* Successful/attempted queue resets on this context */
    uint32_t       soft_resets;        /* Soft resets caused by this context */
    uint32_t       rejected_submits;   /* Submissions fast-rejected while banned */
    uint32_t       innocent_drops;     /* Submissions dropped innocently due to another ctx's soft reset */
    uint32_t       ban_count;          /* Number of times this context entered BANNED state */
    uint32_t       compositor_graces;  /* Times a compositor context was spared from banning */

    uint64_t       created_ns;         /* Monotonic registration timestamp */
    uint64_t       last_hang_ns;       /* Most recent hang/fault timestamp */
    uint64_t       last_healthy_ns;    /* Most recent clean retirement timestamp */
    uint64_t       banned_at_ns;       /* When ban started (0 if not banned) */
    uint64_t       cooldown_until_ns;  /* When ban cooldown expires (0 if sticky/not banned) */

    /* Fixed ring buffer of recent hang/fault timestamps for exact sliding-window accounting. */
    uint64_t       hang_ts[PHX_CTX_RECOVERY_MAX_FAULT_EVENTS];
    uint32_t       hang_ts_head;
    uint32_t       hang_ts_count;

    uint64_t       fault_ts[PHX_CTX_RECOVERY_MAX_FAULT_EVENTS];
    uint32_t       fault_ts_head;
    uint32_t       fault_ts_count;
} phx_ctx_entry_t;

/* Result of feeding a hang/fault event into the recovery state machine. */
typedef struct phx_recovery_decision {
    phx_recovery_action_t action;              /* Primary recovery action to execute */
    phx_ctx_state_t       ctx_state_after;     /* Context's state after evaluation */
    bool                  context_banned;      /* True if context is now banned */
    bool                  compositor_protected;/* True if ban was suppressed due to COMPOSITOR role */
    bool                  disable_gfxoff;      /* True when FAIL_CLOSED requires forcing GFXOFF off */
    bool                  disable_native_optin;/* True when FAIL_CLOSED requires forcing native opt-in off */
    bool                  preserve_display;    /* Always true on FAIL_CLOSED (keep DCN/compositor alive) */
    uint32_t              guilty_ctx_id;       /* Attributed guilty context */
    int32_t               guilty_pid;          /* Attributed guilty PID */
    uint32_t              guilty_vmid;         /* Attributed guilty VMID */
    uint32_t              window_hangs;        /* Guilty context's in-window hang count */
    uint32_t              window_page_faults;  /* Guilty context's in-window page-fault count */
    uint64_t              cooldown_until_ns;   /* Cooldown expiry if banned (0 otherwise) */
} phx_recovery_decision_t;

/* Single in-flight submission descriptor for batch attribution. */
typedef struct phx_batch_submission {
    uint64_t seq;     /* Monotonic scheduler sequence number */
    uint32_t ctx_id;  /* Submitting context ID */
    int32_t  pid;     /* Submitting PID */
    uint32_t vmid;    /* Hardware VMID used for this submission */
} phx_batch_submission_t;

/* Output summary of phx_ctx_recovery_classify_batch(). */
typedef struct phx_batch_classification {
    bool              found_guilty;     /* True if at least one unfinished submission was found */
    uint64_t          guilty_seq;       /* Sequence of oldest unfinished submission */
    uint32_t          guilty_ctx_id;    /* Context ID of guilty head submission */
    int32_t           guilty_pid;       /* PID of guilty head submission */
    uint32_t          guilty_vmid;      /* VMID of guilty head submission */
    uint32_t          completed_count;  /* Entries with seq <= hw_fence */
    uint32_t          guilty_count;     /* Unfinished entries belonging to guilty ctx/VMID */
    uint32_t          innocent_count;   /* Unfinished entries belonging to innocent peer contexts */
    uint32_t          compositor_innocent_count; /* Innocent entries owned by PHX_CTX_ROLE_COMPOSITOR */
    phx_batch_blame_t blame[PHX_CTX_RECOVERY_MAX_BATCH_ENTRIES]; /* Parallel to input array */
} phx_batch_classification_t;

/* Soft-reset storm record (internal ring entry). */
typedef struct phx_storm_event {
    uint64_t ts_ns;
    uint32_t ctx_id;
    int32_t  pid;
} phx_storm_event_t;

/* Exportable telemetry snapshot suitable for sysctl / ioreg / diagnostics. */
typedef struct phx_ctx_recovery_stats {
    uint32_t active_contexts;         /* Currently registered contexts */
    uint32_t banned_contexts;         /* Currently banned contexts */
    uint32_t peak_contexts;           /* High-water mark of active contexts */
    uint32_t total_hang_events;       /* Total hang timeout events processed */
    uint32_t total_page_faults;       /* Total GPUVM page faults processed */
    uint32_t queue_reset_attempts;    /* Stage 1 queue/VMID resets issued */
    uint32_t queue_reset_successes;   /* Stage 1 queue resets that freed the queue */
    uint32_t queue_reset_failures;    /* Stage 1 queue resets that failed and escalated */
    uint32_t soft_resets;             /* Stage 2 soft resets issued */
    uint32_t ctx_bans;                /* Total Stage 3 ban transitions */
    uint32_t ctx_unbans;              /* Total clean unbans (cooldown expiry or manual) */
    uint32_t fast_rejected_submits;   /* Submissions blocked before hitting hardware rings */
    uint32_t innocent_context_saves;  /* Innocent submissions preserved from false blame */
    uint32_t compositor_graces;       /* Compositor contexts protected from banning */
    uint32_t fail_closed_trips;       /* Stage 4 fail-closed activations */
    bool     fail_closed_active;      /* Current fail-closed safety valve state */
    bool     gfxoff_forced_off;       /* Fail-closed requested GFXOFF disabled */
    bool     native_optin_forced_off; /* Fail-closed requested native compute/render opt-in off */
    uint64_t last_fail_closed_ns;     /* Monotonic timestamp of most recent fail-closed trip */
    uint32_t last_guilty_ctx_id;      /* Last attributed guilty context ID */
    int32_t  last_guilty_pid;         /* Last attributed guilty PID */
    uint32_t last_guilty_vmid;        /* Last attributed guilty VMID */
    uint32_t table_exhaustions;       /* Register attempts refused due to full table */
} phx_ctx_recovery_stats_t;

/* Root state-machine instance (fixed-size struct, embeddable directly in Scheduler or PhxBringup). */
typedef struct phx_ctx_recovery {
    phx_ctx_recovery_config_t cfg;
    phx_ctx_entry_t           entries[PHX_CTX_RECOVERY_MAX_CONTEXTS];
    uint32_t                  next_pid_gen;

    phx_storm_event_t         storm_ring[PHX_CTX_RECOVERY_MAX_STORM_EVENTS];
    uint32_t                  storm_head;
    uint32_t                  storm_count;

    bool                      fail_closed;
    bool                      gfxoff_forced_off;
    bool                      native_optin_forced_off;
    uint64_t                  last_fail_closed_ns;

    phx_ctx_recovery_stats_t  stats;
} phx_ctx_recovery_t;

/* ---- Initialization & configuration --------------------------------------------------------- */

/* Populate config with safe production defaults. */
void phx_ctx_recovery_default_config(phx_ctx_recovery_config_t *cfg);

/* Initialize (or cleanly reset) a recovery state machine. If cfg is NULL, defaults are used. */
phx_ctx_rec_status_t phx_ctx_recovery_init(phx_ctx_recovery_t *rec,
                                           const phx_ctx_recovery_config_t *cfg);

/* ---- Context lifecycle & role classification ------------------------------------------------ */

/*
 * Classify a process name into a context role.
 *   "WindowServer" -> PHX_CTX_ROLE_COMPOSITOR (never hard-banned)
 *   System daemons (e.g. "loginwindow", "CoreDisplay", "Dock", "SystemUIServer",
 *                   "ControlCenter", "kernel_task") -> PHX_CTX_ROLE_SYSTEM
 *   Known compute/media workers ("VTDecoderXPCService", "VTEncoderXPCService",
 *                                "MTLCompilerService", "python3", "llama-cli",
 *                                "ollama", "Comet", "WebContent") -> PHX_CTX_ROLE_COMPUTE_MEDIA
 *   Everything else (or NULL/empty) -> PHX_CTX_ROLE_APP
 */
phx_ctx_role_t phx_ctx_recovery_classify_proc(const char *proc_name);

/*
 * Register an active context. Rejects ctx_id == 0, duplicate active ctx_id,
 * or full table (PHX_CTX_REC_ERR_FULL). Assigns a fresh monotonic pid_gen so
 * subsequent PID reuse never inherits stale strike counts.
 */
phx_ctx_rec_status_t phx_ctx_recovery_register(phx_ctx_recovery_t *rec,
                                               uint32_t ctx_id,
                                               int32_t pid,
                                               phx_ctx_role_t role,
                                               uint64_t now_ns);

/*
 * Unregister a context on client close / process exit. Clears its slot and
 * updates active/banned counters cleanly so PID reuse starts with a clean slate.
 */
phx_ctx_rec_status_t phx_ctx_recovery_unregister(phx_ctx_recovery_t *rec,
                                                 uint32_t ctx_id);

/*
 * Unregister all contexts belonging to a terminating PID (PID reuse hygiene).
 * Returns the number of contexts removed.
 */
uint32_t phx_ctx_recovery_purge_pid(phx_ctx_recovery_t *rec, int32_t pid);

/* Update the hardware VMID currently lent to a context (optional metadata). */
phx_ctx_rec_status_t phx_ctx_recovery_bind_vmid(phx_ctx_recovery_t *rec,
                                                uint32_t ctx_id,
                                                uint32_t vmid);

/* ---- Submission admission & healthy retirement ---------------------------------------------- */

/*
 * Fast-path submission admission gate. Called before emitting packets to the
 * ring. Automatically handles cooldown expiration if allow_cooldown_unban is
 * enabled. Never blocks and never allocates.
 *
 * If ctx_id is not registered, returns PHX_SUBMIT_ALLOW unless fail-closed is
 * active (in which case non-compositor submissions are rejected).
 */
phx_submit_verdict_t phx_ctx_recovery_check_submit(phx_ctx_recovery_t *rec,
                                                   uint32_t ctx_id,
                                                   uint64_t now_ns);

/*
 * Record a clean (healthy) submission completion for ctx_id. Resets
 * consecutive_hangs to 0 and records last_healthy_ns, without erasing active
 * sliding-window strike counts (so intermittent repeat offenders still trigger
 * banning within hang_window_ns).
 */
phx_ctx_rec_status_t phx_ctx_recovery_note_healthy(phx_ctx_recovery_t *rec,
                                                   uint32_t ctx_id,
                                                   uint64_t now_ns);

/* ---- Hang / fault escalation state machine -------------------------------------------------- */

/*
 * Report a hang, queue-reset outcome, soft reset, or GPUVM page fault
 * attributed to ctx_id. Evaluates the 4-stage escalation ladder and writes the
 * resulting action into *out_decision.
 *
 * Escalation semantics:
 *   - PHX_HANG_EVENT_TIMEOUT:
 *       Records hang strike in sliding window. If context already exceeded the
 *       ban threshold (non-compositor), escalates immediately to
 *       PHX_RECOVERY_CTX_BAN (paired with queue reset); otherwise recommends
 *       PHX_RECOVERY_QUEUE_RESET.
 *   - PHX_HANG_EVENT_QUEUE_RESET_OK:
 *       Marks Stage 1 recovery successful. If window strikes reached ban
 *       threshold (non-compositor), transitions context to BANNED and returns
 *       PHX_RECOVERY_CTX_BAN; otherwise returns PHX_RECOVERY_NONE.
 *   - PHX_HANG_EVENT_QUEUE_RESET_FAIL:
 *       Stage 1 failed (ring wedged). Records soft-reset storm sample. If a
 *       multi-context soft-reset storm threshold is met, trips Stage 4
 *       PHX_RECOVERY_FAIL_CLOSED (forcing GFXOFF & native opt-in off while
 *       preserving display). Otherwise escalates to PHX_RECOVERY_SOFT_RESET
 *       (and bans the guilty non-compositor context if at/above threshold).
 *   - PHX_HANG_EVENT_SOFT_RESET_DONE:
 *       Records an externally initiated soft reset against ctx_id (if known)
 *       and checks the storm valve.
 *   - PHX_HANG_EVENT_PAGE_FAULT:
 *       Records a GPUVM page fault strike. If in-window page faults reach the
 *       role-adjusted threshold (non-compositor), bans the context and returns
 *       PHX_RECOVERY_CTX_BAN; otherwise returns PHX_RECOVERY_QUEUE_RESET.
 */
phx_ctx_rec_status_t phx_ctx_recovery_on_event(phx_ctx_recovery_t *rec,
                                               uint32_t ctx_id,
                                               uint32_t vmid,
                                               phx_hang_event_kind_t event_kind,
                                               uint64_t now_ns,
                                               phx_recovery_decision_t *out_decision);

/* ---- Innocent vs. guilty batch attribution -------------------------------------------------- */

/*
 * Classify every in-flight submission in a ring history snapshot against the
 * current hardware fence.
 *
 * Rules:
 *   1. Any submission with seq <= hw_fence is PHX_BLAME_COMPLETED.
 *   2. Among submissions with seq > hw_fence, the entry with the SMALLEST seq
 *      is the guilty head (PHX_BLAME_GUILTY).
 *   3. Any other unfinished entry sharing the same ctx_id (or, if ctx_id == 0,
 *      the same non-zero vmid) as the guilty head is also PHX_BLAME_GUILTY.
 *   4. All other unfinished entries (different ctx_id) are PHX_BLAME_INNOCENT.
 *      If rec != NULL, innocent entries' contexts are credited with
 *      innocent_drops (when credit_innocent_drop is true) and never penalized.
 *      An innocent PHX_CTX_ROLE_COMPOSITOR frame queued behind a wedged app is
 *      explicitly counted in compositor_innocent_count and never blamed.
 */
phx_ctx_rec_status_t phx_ctx_recovery_classify_batch(phx_ctx_recovery_t *rec,
                                                     const phx_batch_submission_t *entries,
                                                     uint32_t count,
                                                     uint64_t hw_fence,
                                                     bool credit_innocent_drop,
                                                     phx_batch_classification_t *out_class);

/* ---- Maintenance, manual recovery & telemetry ----------------------------------------------- */

/*
 * Expire cooldowns for any banned contexts whose cooldown_until_ns <= now_ns
 * (when allow_cooldown_unban is true). Returns the number of contexts unbanned.
 */
uint32_t phx_ctx_recovery_tick(phx_ctx_recovery_t *rec, uint64_t now_ns);

/* Explicitly clear the fail-closed safety valve (e.g., after controlled device recovery/re-init). */
phx_ctx_rec_status_t phx_ctx_recovery_clear_fail_closed(phx_ctx_recovery_t *rec);

/* Copy a read-only snapshot of a context entry (for diagnostics/tests). */
phx_ctx_rec_status_t phx_ctx_recovery_get_entry(const phx_ctx_recovery_t *rec,
                                                uint32_t ctx_id,
                                                phx_ctx_entry_t *out_entry);

/* Copy aggregate telemetry stats for sysctl / ioreg export. */
phx_ctx_rec_status_t phx_ctx_recovery_get_stats(const phx_ctx_recovery_t *rec,
                                                phx_ctx_recovery_stats_t *out_stats);

/* Human-readable names for enums (static strings, never NULL). */
const char *phx_ctx_role_name(phx_ctx_role_t role);
const char *phx_recovery_action_name(phx_recovery_action_t action);
const char *phx_submit_verdict_name(phx_submit_verdict_t verdict);
const char *phx_ctx_state_name(phx_ctx_state_t state);

#ifdef __cplusplus
}
#endif

#endif /* PHX_CTX_RECOVERY_H */
