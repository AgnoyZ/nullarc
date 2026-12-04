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
/* Registration epoch, paired with nvmtl_ss_connection(): both identity and epoch are required to prove a receipt
 * belongs to the live registration rather than an earlier connection with the same io_connect_t number. */
uint64_t nvmtl_ss_epoch(void);
/* Offline test hooks only: invoked while g_ss_lock is held at the two publication boundaries. Production leaves
 * both null. They let a fixture switch the borrowed client/registry exactly between validation and ARM, and
 * between ARM and COMPOSITE, without dereferencing a user pointer as a Mach port. */
extern void (*nvmtl_ss_test_after_validate)(uint64_t connection);
extern void (*nvmtl_ss_test_after_arm)(uint64_t connection);
/* Offline seam for a reentrant boundary hook: adopt an already-resolved client without calling back into the
 * process registry while the publication gate is held. Production never uses it. */
struct phx_ss_client;
void *nvmtl_ss_provider_adopt_client(struct phx_ss_client *c, uint64_t connection, int *capable_out);
/* Hook-safe clear for the offline boundary fixture: assumes the publication gate lock is already held. */
void nvmtl_ss_provider_clear_for_test(uint64_t connection);
/* Hook-safe adopt for the offline boundary fixture: assumes the publication gate lock is already held. */
void *nvmtl_ss_provider_adopt_client_for_test(struct phx_ss_client *c, uint64_t connection, int *capable_out);

/* Legacy publish path: looks up a ticket by exact generation in the process ring. Kept for old callers and tests;
 * the production frame path must use nvmtl_ss_publish_receipt() so it also names the submitting connection. */
int nvmtl_ss_publish_frame(uint32_t surfaceID, uint32_t plane, uint32_t generation, uint64_t *seqOut);

// 1 when the service is usable (this process's winsys connection is registered and the plugin is opted in); the
// plugin never opens a connection of its own -- see the CONNECTION note in the .c. Cheap: a cached state read.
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
 * cached export's Shared Bo is this process's writable grant over the canonical backing. The host path nominates
 * that exact Bo (by host pointer + span) to RADV before VK_EXT_external_memory_host imports the surface's pages;
 * RADV then wraps/maps THIS Bo at the render resource's real VA instead of a fresh Host Bo, so a submitted ticket
 * can bind to it. Nomination grants nothing by itself: the kernel still proves the ticket/backing in ARM. */
int nvmtl_surf_share_canonical_bo(uint32_t surfaceID, uint32_t *boOut);
int nvmtl_surf_share_nominate(uint32_t surfaceID, const void *base, uint64_t span);
void nvmtl_surf_share_nominate_clear(const void *base);
/* RELEASE one exact canonical Bo (the buffer wrapping it was destroyed); the matching cache entry is dropped. */
int nvmtl_surf_share_release_bo(uint32_t bo);
// RELEASE the bound Bo for one surface (exactly once; the entry is dropped).
int nvmtl_surf_share_release(uint32_t surfaceID);

// Drop every binding and close the client. The kernel also frees any remaining Shared Bo when the connection closes.
void nvmtl_surf_share_close(void);

#ifdef __cplusplus
}
#endif
