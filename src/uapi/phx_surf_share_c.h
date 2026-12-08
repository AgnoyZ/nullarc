//
//  phx_surf_share_c.h — a plain-C door to the selector-23 client, for the Metal plugin (src/nmplugin is C/ObjC).
//
// The C++ Client in phx_surf_share_client.h stays the one implementation; this is a thin shim over it so the plugin
// and the RADV winsys share the same state machine and the same process-wide submit-ticket record.
//
// One connection per process, and it is the SUBMITTING side's: selector 23 binds a ticket to the connection that
// submitted it. The winsys opens and registers it (phx_ss_adopt_process_client); a client that only arms (the
// plugin) borrows it with phx_ss_process_client. Opening a second connection and arming there would be refused by
// the kernel, correctly. Every call is explicit: with no service, no capability, or no registered connection the
// functions return PHX_SS_C_NO_CAPABILITY and the caller keeps its old path. No operation is retried here; the one
// exception is phx_ss_renegotiate(), which the plugin rate-limits itself and which only re-sends Hello on the
// connection it already holds.
//
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct phx_ss_client phx_ss_client;

enum {
    PHX_SS_C_OK             = 0,
    PHX_SS_C_NO_CAPABILITY  = -1,   /* no PhxBringup, no capability, an older kext, or no registered connection */
    PHX_SS_C_REFUSED        = -2,   /* the kernel's phx::Status != 0 (see phx_ss_kernel_status) */
    PHX_SS_C_BAD_ARGUMENT   = -3,
    PHX_SS_C_IO_ERROR       = -4,
};

/* The permission bits, mirrored here because PhxNativeABI.h is C++ (its static_asserts do not compile as C).
 * phx_surf_share_c.cpp static_asserts these equal PHXN_SS_PERM_* so the mirror cannot drift. */
#define PHX_SS_C_PERM_READ   (1u << 0)
#define PHX_SS_C_PERM_WRITE  (1u << 1)

/* Opens PhxBringup 'N48N', performs Hello asking for PHXN_HELLO_F_SURFSHARE, and returns a client only when the
 * capability was granted. Returns NULL otherwise; `*capableOut` (optional) says whether the service was reached. */
phx_ss_client *phx_ss_open(int *capableOut);
void phx_ss_close(phx_ss_client *c);
int  phx_ss_kernel_status(const phx_ss_client *c);

/* Production: adopt the RADV/Darwin winsys's ALREADY-OPEN N48N io_connect_t as this process's ONE shared-surface
 * connection. No second IOServiceOpen: the kernel records submit tickets on that connection, so a ticket from RADV
 * cannot be armed over a connection opened separately by the plugin. The caller owns `connection` and must keep it
 * alive until phx_ss_adopt_process_client(NULL) is called; the borrowed client never closes it.
 *
 * When the connection answered a well-formed Hello but the runtime gate withheld SURFSHARE, this still returns a
 * registered client with `*capableOut = 0`: every selector-23 op refuses (NoCapability), and phx_ss_renegotiate()
 * can ask the SAME connection again after the gate opens. It returns NULL only for a null/dead connection or an
 * older/foreign ABI — those are never retried. */
phx_ss_client *phx_ss_adopt_n48n_connection(uint64_t connection, int *capableOut);

/* Re-send Hello on the client's existing connection (never opens or closes one). Returns 1 only when SURFSHARE is
 * granted now; 0 leaves the caller on the old path. The kernel's Hello is idempotent: it updates the advertised
 * capability from the live gate and nothing else, so this cannot alter the connection's submit tickets or BOs. */
int phx_ss_renegotiate(phx_ss_client *c);
/* 1 when the last Hello on this client's connection granted SURFSHARE. Cheap; no I/O. */
int phx_ss_capable(const phx_ss_client *c);
/* 1 only when that same Hello granted PHXN_HELLO_F_LIVEDIAG. A live= value on an export refusal is meaningful only
 * with this grant; without it, reserved[3]=0 is "not reported", not "zero live entries". */
int phx_ss_has_livediag(const phx_ss_client *c);

/* Registers `c` as this process's shared-surface connection (`c` may be NULL to clear). The caller keeps
 * ownership. Returns the previous registration. */
phx_ss_client *phx_ss_adopt_process_client(phx_ss_client *c);
/* The registered connection, or NULL. A borrowed connection must NOT be closed by the borrower. */
phx_ss_client *phx_ss_process_client(void);

/* The kernel's own answer is copied into *statusOut (a phx::Status) / *stateOut (PHXN_SS_STATE_*) when given. */
int phx_ss_export(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint32_t format, uint32_t width,
                  uint32_t height, uint32_t pitch, uint64_t offset, uint64_t length, uint32_t perm,
                  uint64_t *cookieOut, uint32_t *boOut, uint32_t *statusOut);
int phx_ss_import(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t cookie, uint32_t perm,
                  uint32_t *boOut, uint32_t *pitchOut, uint64_t *lengthOut, uint32_t *statusOut);
int phx_ss_release(phx_ss_client *c, uint32_t bo);
/* `seq` must be a submit sequence this same process's N48N connection actually returned (see phx_ss_note_submit). */
int phx_ss_arm(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
               uint32_t *statusOut);
/* Same call, but also returns the ticket seq the kernel ACKed (0 only on refusal). A caller that publishes a
 * produced version must COMPOSITE this exact seq, never a seq guessed from its own counter. */
int phx_ss_arm_acked(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                     uint32_t *statusOut, uint64_t *seqOut);
int phx_ss_ready(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                 uint32_t *statusOut);
int phx_ss_composite(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut,
                     uint32_t *statusOut);
int phx_ss_cancel(phx_ss_client *c, uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *statusOut);

/* One word of the LAST selector-23 reply, index 0..3, else 0. ARM fills these ONLY when the kernel refused Busy:
 * [0] reason (1 per-surface pending quota, 2 global record capacity), [1] live version records, [2] in-flight
 * versions for this key, [3] kSrSlots. Counts only — no handle, address or content. Read it immediately after the
 * ARM call; any later call replaces the reply. Every other op leaves zeros. */
uint32_t phx_ss_last_reserved(const phx_ss_client *c, unsigned index);

/* Process-wide record of successful submits; the plugin arms with the newest one. Not authority by itself: the
 * kernel re-checks that the calling connection submitted that sequence, so a ticket from another connection is
 * refused rather than accepted. */
void     phx_ss_note_submit(uint64_t seq, uint32_t generation);
/* Production: record a successful N48N submit under its surface/plane. A publisher must use this, not the global
 * newest, so a frame for one backing is never fenced with another surface's ticket. */
void     phx_ss_note_submit_for_surface(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation);
uint64_t phx_ss_last_submit(uint32_t *generationOut);
uint64_t phx_ss_last_submit_for_surface(uint32_t surfaceID, uint32_t plane, uint32_t *generationOut);
/* Exact-generation lookup: returns the newest ticket recorded for THIS surface/plane when its recorded generation
 * equals `generation`, else 0. A publisher that knows which backing generation it wrote must use this, not the
 * newest ticket, so an old-generation ticket can never fence a newer backing. */
uint64_t phx_ss_submit_for_surface_generation(uint32_t surfaceID, uint32_t plane, uint32_t generation);
/* Exact-ticket membership test: is THIS seq still recorded for this surface/plane/generation? A publisher holding
 * a submit receipt uses this to reject a different (even newer) ticket for the same generation. */
int      phx_ss_submit_recorded(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation);
void     phx_ss_clear_submits(void);

#ifdef __cplusplus
}
#endif
