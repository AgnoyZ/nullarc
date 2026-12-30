/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import "nvmtl_surface_key.h"
#import "nvmtl_app_profile.h"
#import <os/log.h>

@interface NVMTLQueueReservation : NSObject { @public __weak NVMTLCommandBuffer *buffer; } @end
@implementation NVMTLQueueReservation @end
@interface NVMTLSubmissionPart : NSObject {
@public
    nvk_cmdbuf commands;
    NSSet *resources, *surfaces;
    NSArray *scratch;
    id waitEvent, signalEvent;
    uint64_t value;
    unsigned encoders;
    NSArray *signals;
    nvmtl_inflight *inflight;
    nvmtl_ss_receipt ssReceipt; /* exact successful submit identity for this part, if provable */
    NSMutableArray *ssTargets; /* NVMTLFrameTarget objects for exact backing publication */
    int aheadFailed;
    BOOL waitFolded;
    BOOL aheadEmpty;
    BOOL claimed;
    NSArray<NVMTLBuffer *> *copyInputs;
    BOOL copyInputsPrepared, hasHostCopies;
    BOOL nativeRadvSynced;   /* P0 zero-copy: this part entered the native -> RADV coherence boundary */
    /* Wave 18C (Item 273): G2 surface plane RADV-boundary read/write classification snapshot taken at seal
     * time from the CB's G2 plane usage table, encoder sequence and optional explicit marks. */
    nvmtl_g2_plane_usage_rec g2Planes[NVMTL_G2_PLANE_MAX_RECS];
    uint32_t g2PlaneCount;
    BOOL g2HadWriteEncoder;
    NSArray *g2WriteBufs;    /* NSNumber(uintptr_t native_buf) explicitly marked write on the CB */
    NSArray *g2ReadBufs;     /* NSNumber(uintptr_t native_buf) explicitly marked read on the CB */
}
@end

/* Wave 18C (Item 273): optional per-command-buffer G2 plane access classification hooks. Unmarked planes
 * stay fail-closed (treated as written by RADV). NVMTLObjects.m integration may call these while encoding:
 * mark_write for render/resolve attachments, storage images and blit/copy destinations; mark_read for
 * sampled reads. A later mark_write overrides an earlier mark_read (and removes it from the read set). */
@interface NVMTLG2PlaneMarks : NSObject {
@public
    NSMutableSet *writes;
    NSMutableSet *reads;
}
@end
@implementation NVMTLG2PlaneMarks @end
static char nvmtl_g2_plane_marks_key;
static NSNumber *nvmtl_g2_plane_mark_key(void *native_buf)
{
    return [NSNumber numberWithUnsignedLongLong:(unsigned long long)(uintptr_t)native_buf];
}
static void nvmtl_cb_g2_plane_mark_common(void *cbp, void *native_buf, BOOL write)
{
    if (!cbp || !native_buf) return;
    id obj = (__bridge id)cbp;
    if (![obj isKindOfClass:[NVMTLCommandBuffer class]]) return;
    NVMTLCommandBuffer *cb = (NVMTLCommandBuffer *)obj;
    NVMTLG2PlaneMarks *m = objc_getAssociatedObject(cb, &nvmtl_g2_plane_marks_key);
    if (!m) {
        m = [NVMTLG2PlaneMarks new];
        m->writes = [NSMutableSet new];
        m->reads = [NSMutableSet new];
        objc_setAssociatedObject(cb, &nvmtl_g2_plane_marks_key, m, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    NSNumber *key = nvmtl_g2_plane_mark_key(native_buf);
    if (write) {
        [m->writes addObject:key];
        [m->reads removeObject:key];
    } else if (![m->writes containsObject:key]) {
        [m->reads addObject:key];
    }
}
void nvmtl_cb_g2_plane_mark_write(void *cb, void *native_buf)
{
    nvmtl_cb_g2_plane_mark_common(cb, native_buf, YES);
}
void nvmtl_cb_g2_plane_mark_read(void *cb, void *native_buf)
{
    nvmtl_cb_g2_plane_mark_common(cb, native_buf, NO);
}

/* 1 iff every texture in this part that references `native_buf` declares positive ShaderRead-only usage:
 * non-zero usage, ShaderRead set, no RenderTarget/ShaderWrite, no storage twin, not framebuffer-only and
 * not a dirty surface write. Anything unknown fails closed (0). */
static int nvmtl_part_g2_plane_readonly_usage(NVMTLSubmissionPart *part, void *native_buf)
{
    if (!part || !native_buf || !part->resources) return 0;
    int refs = 0;
    for (id o in part->resources) {
        if (![o isKindOfClass:[NVMTLTexture class]]) continue;
        NVMTLTexture *t = (NVMTLTexture *)o;
        NVMTLTexture *root = t->_parent ? t->_parent : t;
        int hit = 0;
        if (root->_g2NativeBuf == native_buf || root->_g2StencilNativeBuf == native_buf) hit = 1;
        else if (root->_backBuf && root->_backBuf->_nativeBuf == native_buf) hit = 1;
        else if (t->_backBuf && t->_backBuf->_nativeBuf == native_buf) hit = 1;
        if (!hit) continue;
        refs++;
        if (part->surfaces && [part->surfaces containsObject:root]) return 0;
        if (root->_stex || t->_stex) return 0;
        if (root->_fbo) return 0;
        const NSUInteger usage = root->_usage;
        if (usage == 0u) return 0; /* MTLTextureUsageUnknown: fail closed */
        if ((usage & MTLTextureUsageShaderRead) == 0u) return 0;
        if ((usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0u) return 0;
    }
    return refs > 0 ? 1 : 0;
}

/* Conservative RADV write classification for one G2 surface plane. Returns 0 ONLY on positive proof that
 * the RADV submission only read/sampled the plane; everything else returns 1 (fail-closed). */
static int nvmtl_part_g2_plane_radv_wrote(NVMTLSubmissionPart *part, void *native_buf)
{
    if (!part || !native_buf) return 1;
    uint32_t flags = 0u;
    const int listed = nvmtl_g2_plane_lookup(part->g2Planes, part->g2PlaneCount, native_buf, &flags);
    uint32_t explicit_access = NVMTL_G2_RADV_ACCESS_UNKNOWN;
    NSNumber *key = nvmtl_g2_plane_mark_key(native_buf);
    if (part->g2WriteBufs && [part->g2WriteBufs containsObject:key])
        explicit_access = NVMTL_G2_RADV_ACCESS_WRITE;
    else if (part->g2ReadBufs && [part->g2ReadBufs containsObject:key])
        explicit_access = NVMTL_G2_RADV_ACCESS_READ;
    const int ro = nvmtl_part_g2_plane_readonly_usage(part, native_buf);
    const uint32_t access = nvmtl_g2_radv_plane_access(flags, listed,
                                                       part->g2HadWriteEncoder ? 1 : 0,
                                                       ro, explicit_access);
    return nvmtl_g2_radv_plane_wrote(access);
}
/* P0 zero-copy coherence boundaries for a RADV submission part. Inert unless NVMTL_COMPUTE_BACKEND=native has
 * created native-backed buffers; on the default radv path nvmtl_vk_native_optin_process() is 0 and no part sets
 * nativeRadvSynced. Before the RADV submission, any in-flight native submission touching a buffer is drained and
 * the VMID B copy is synced to VMID A; after the fence the VMID A writes are synced back to VMID B. */
static void nvmtl_native_radv_before(NVMTLSubmissionPart *part)
{
    if (!part || part->nativeRadvSynced) return;
    if (!nvmtl_vk_native_any_optin_process()) return;
    if (part->resources) {
        for (id o in part->resources) {
            if ([o isKindOfClass:[NVMTLBuffer class]]) {
                NVMTLBuffer *b = (NVMTLBuffer *)o;
                if (b->_nativeBuf) nvmtl_vk_native_buf_before_radv(b->_nativeBuf);
            } else if ([o isKindOfClass:[NVMTLTexture class]]) {
                /* A texture whose texels live in a buffer (newTextureWithDescriptor:offset:) reads the RADV copy. */
                NVMTLTexture *t = (NVMTLTexture *)o;
                NVMTLTexture *root = t->_parent ? t->_parent : t;
                NVMTLBuffer *bb = root->_backBuf ? root->_backBuf : t->_backBuf;
                if (bb && bb->_nativeBuf) nvmtl_vk_native_buf_before_radv(bb->_nativeBuf);
                /* Wave 16 W16-NM3: G2 dedicated VMID-B depth/stencil AND color/sampled surface planes cross the
                 * RADV boundary through the same coherency state machine; a dirty B->A transfer without a RADV
                 * alias latches desync so later native G2 commits fail closed to RADV. */
                if (root->_g2NativeBuf) nvmtl_vk_native_buf_before_radv(root->_g2NativeBuf);
                if (root->_g2StencilNativeBuf) nvmtl_vk_native_buf_before_radv(root->_g2StencilNativeBuf);
            }
        }
    }
    part->nativeRadvSynced = YES;
}
static void nvmtl_native_radv_after(NVMTLSubmissionPart *part, int ok)
{
    if (!part || !part->nativeRadvSynced) return;
    if (part->resources) {
        for (id o in part->resources) {
            if ([o isKindOfClass:[NVMTLBuffer class]]) {
                NVMTLBuffer *b = (NVMTLBuffer *)o;
                if (b->_nativeBuf) nvmtl_vk_native_buf_after_radv(b->_nativeBuf, ok);
            } else if ([o isKindOfClass:[NVMTLTexture class]]) {
                NVMTLTexture *t = (NVMTLTexture *)o;
                NVMTLTexture *root = t->_parent ? t->_parent : t;
                NVMTLBuffer *bb = root->_backBuf ? root->_backBuf : t->_backBuf;
                if (bb && bb->_nativeBuf) nvmtl_vk_native_buf_after_radv(bb->_nativeBuf, ok);
                /* Wave 18C (Item 273): G2 surface planes use the conservative read-only vs write classifier;
                 * only a positively proven read-only RADV access may release with gpu_wrote = 0. */
                if (root->_g2NativeBuf)
                    nvmtl_vk_native_buf_after_radv_ex(root->_g2NativeBuf, ok,
                                                      nvmtl_part_g2_plane_radv_wrote(part, root->_g2NativeBuf));
                if (root->_g2StencilNativeBuf)
                    nvmtl_vk_native_buf_after_radv_ex(root->_g2StencilNativeBuf, ok,
                                                      nvmtl_part_g2_plane_radv_wrote(part, root->_g2StencilNativeBuf));
            }
        }
    }
    part->nativeRadvSynced = NO;
}
static void nvmtl_native_radv_abort(NVMTLSubmissionPart *part)
{
    if (!part || !part->nativeRadvSynced) return;
    if (part->resources) {
        for (id o in part->resources) {
            if ([o isKindOfClass:[NVMTLBuffer class]]) {
                NVMTLBuffer *b = (NVMTLBuffer *)o;
                if (b->_nativeBuf) nvmtl_vk_native_buf_abort_radv(b->_nativeBuf);
            } else if ([o isKindOfClass:[NVMTLTexture class]]) {
                NVMTLTexture *t = (NVMTLTexture *)o;
                NVMTLTexture *root = t->_parent ? t->_parent : t;
                NVMTLBuffer *bb = root->_backBuf ? root->_backBuf : t->_backBuf;
                if (bb && bb->_nativeBuf) nvmtl_vk_native_buf_abort_radv(bb->_nativeBuf);
                if (root->_g2NativeBuf) nvmtl_vk_native_buf_abort_radv(root->_g2NativeBuf);
                if (root->_g2StencilNativeBuf) nvmtl_vk_native_buf_abort_radv(root->_g2StencilNativeBuf);
            }
        }
    }
    part->nativeRadvSynced = NO;
}
static _Atomic unsigned gsub_inflight;
static _Atomic unsigned long long gsub_ahead, gsub_peak;
static NSMutableArray *nvmtl_quarantined_parts;
static int nvmtl_gsub_finish(NVMTLSubmissionPart *part) {
    nvmtl_inflight *const f = part->inflight;
    part->inflight = NULL;
    const int r = nvmtl_vk_submit_finish(f);
    nvmtl_native_radv_after(part, r == 0);
    atomic_fetch_sub(&gsub_inflight, 1);
    if (r == 0) nvmtl_vk_inflight_free(f);
    return r;
}
@interface NVMTLPendingSurfaceWrite : NSObject {
@public __weak NVMTLCommandBuffer *buffer; __weak NVMTLTexture *texture; uint32_t seed;
}
@end
@implementation NVMTLPendingSurfaceWrite @end
// The generation a part will publish is snapshotted when the surface is marked dirty, before the part is sealed.
// A texture that has no selector-23 binding keeps _ssGeneration == 0 and no frame target is recorded.
static void nvmtl_ss_mark_generation(NVMTLTexture *t) {
    if (!t) return;
    // The lazy epoch upgrade must run BEFORE the snapshot: WindowServer's boot-time swapchain wrappers never
    // see newTextureWithDescriptor again, so this is their last chance to become a publishable target before
    // this part is sealed (and a no-share-target row is what it would otherwise report).
    nvmtl_surface_ensure_shared(t);
    NVMTLTexture *r = t->_parent ?: t;
    /* Both production backings occlude the surface's own pages: the family-VRAM path and the AMD host-import path.
     * A host-imported texture is bound and gets its generation in nvmtl_surface_image_create; the tag is the
     * producer's own witness (never authority -- the kernel re-checks the bound backing). */
    if (r->_surf && (r->_vramOn || r->_hostOn) && !r->_ssGeneration) r->_ssGeneration = nvmtl_vram_gen(r->_surf, r->_plane);
}
@interface NVMTLFrameTarget : NSObject {
@public uint32_t surfaceID, plane, generation;
}
@end
@implementation NVMTLFrameTarget @end

enum NVMTLSubmitEvidence {
    NVMTLSubmitGPUFailed,
    NVMTLSubmitNoDirtyRecords,
    NVMTLSubmitNoShareTarget,
    NVMTLSubmitManyShareTargets,
    NVMTLSubmitNoReceipt,
    NVMTLSubmitMismatchedReceipt,
    NVMTLSubmitSurfaceOutFailed,
    NVMTLSubmitPublishRefused,
    NVMTLSubmitPublished,
    NVMTLSubmitEvidenceCount,
};

// This diagnostic reports why each existing part did or did not publish a selector-23 ticket. It never changes the
// selected target or invokes the provider. The live publish verdict reads the independent surface-share category and
// still requires the real ARM/READY/COMPOSITE records.
static void nvmtl_ws_submit_evidence(NVMTLSubmissionPart *part, enum NVMTLSubmitEvidence why)
{
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *sampling = getenv("NVMTL_PHX_SS_SAMPLE_MS");
        const char *sharing = getenv("NVMTL_PHX_SURFSHARE");
        const char *process = getprogname();
        if (sampling && !strcmp(sampling, "1000") && sharing && !strcmp(sharing, "1") &&
            process && !strcmp(process, "WindowServer"))
            log = os_log_create("com.phx.PhxBringup", "surface-submit");
    });
    if (!log || !os_log_type_enabled(log, OS_LOG_TYPE_DEBUG)) return;

    static _Atomic uint64_t counts[NVMTLSubmitEvidenceCount], last[NVMTLSubmitEvidenceCount];
    static const char *const names[NVMTLSubmitEvidenceCount] = {
        "gpu-failed", "no-dirty-records", "no-share-target", "many-share-targets", "no-receipt",
        "mismatched-receipt", "surface-out-failed", "publish-refused", "published",
    };
    const uint64_t count = atomic_fetch_add_explicit(&counts[why], 1, memory_order_relaxed) + 1;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    uint64_t prev = atomic_load_explicit(&last[why], memory_order_relaxed);
    if ((prev && now >= prev && now - prev < NSEC_PER_SEC) ||
        !atomic_compare_exchange_strong_explicit(&last[why], &prev, now,
                                                memory_order_relaxed, memory_order_relaxed)) return;
    NVMTLFrameTarget *target = part->ssTargets.count == 1 ? part->ssTargets[0] : nil;
    const nvmtl_ss_receipt receipt = part->ssReceipt;
    // Name the exact backing the seal-time target filter judged, so a no-share-target row says whether a surface
    // was imported at all, which memory path it used, and whether the selector-23 generation was still zero. This
    // reads the same fields nvmtlSealPartWithSignal filters on; it changes no share/seal/allocation state.
    NVMTLTexture *probe = nil;
    for (NVMTLTexture *t in part->surfaces) {
        NVMTLTexture *r = t->_parent ?: t;
        if (!probe && r->_surf) probe = r;
        if (r->_surf && (r->_vramOn || r->_hostOn)) { probe = r; break; }
    }
    const uint32_t probeSurface = probe && probe->_surf ? (uint32_t)IOSurfaceGetID(probe->_surf) : 0;
    os_log_debug(log, "phx submit-evidence: pid=%d outcome=%{public}s n=%llu dirty=%lu targets=%lu "
                 "target_surface=%u target_plane=%u target_gen=%u receipt_surface=%u receipt_plane=%u "
                 "receipt_gen=%u conn=%llu epoch=%llu seq=%llu "
                 "surface=%u _surf=%u _vramOn=%u _hostOn=%u _plane=%lu _ssGeneration=%u",
                 getpid(), names[why], (unsigned long long)count, (unsigned long)part->surfaces.count,
                 (unsigned long)part->ssTargets.count, target ? target->surfaceID : 0,
                 target ? target->plane : 0, target ? target->generation : 0,
                 receipt.surfaceID, receipt.plane, receipt.generation, (unsigned long long)receipt.connection,
                 (unsigned long long)receipt.epoch, (unsigned long long)receipt.seq,
                 probeSurface, probe && probe->_surf ? 1u : 0u, probe && probe->_vramOn ? 1u : 0u,
                 probe && probe->_hostOn ? 1u : 0u, (unsigned long)(probe ? probe->_plane : 0),
                 probe ? probe->_ssGeneration : 0u);
}

// Queue keys and command-buffer references are weak. An abandoned recording is
// never registered; completion removes committed entries without retaining VRAM.
static NSMapTable *nvmtl_surface_writers;
// Compact keys avoid formatting on every surface read/bind and write registration.
// Keep the full-width legacy key for unusual plane values: truncating to eight
// bits would alias plane 256 with plane 0. NSNumber and NSString key spaces are
// disjoint; for planes 0..255, a 32-bit surface ID and eight-bit plane fit in 40 bits.
static id nvmtl_surface_writer_key(NVMTLTexture *t) {
    return nvmtl_surface_key(IOSurfaceGetID(t->_surf), t->_plane);
}
static BOOL nvmtl_surface_pending_write(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    if (!cb || !t || !t->_surf) return NO;
    @synchronized ([NVMTLCommandBuffer class]) {
        id key = nvmtl_surface_writer_key(t);
        for (id queue in nvmtl_surface_writers.keyEnumerator) {
            NSDictionary *writes = [nvmtl_surface_writers objectForKey:queue];
            NVMTLPendingSurfaceWrite *write = writes[key];
            NVMTLCommandBuffer *writer = write ? write->buffer : nil;
            NVMTLTexture *backing = write ? write->texture : nil;
            const BOOL sameBacking = backing && (backing == t || (backing->_vramOn && t->_vramOn));
            if (writer && writer != cb && sameBacking && write->seed == IOSurfaceGetSeed(t->_surf)) return YES;
        }
        return NO;
    }
}
static void nvmtl_surface_register_writes(NVMTLCommandBuffer *cb) {
    // The same lock as pending_write and finish_writes, taken here too: the map is shared with the completion thread, and
    // its one caller holding this (recursive) lock today must not be what keeps WindowServer's heap intact.
    @synchronized ([NVMTLCommandBuffer class]) {
        if (!nvmtl_surface_writers) nvmtl_surface_writers = [NSMapTable weakToStrongObjectsMapTable];
        NSMutableDictionary *writes = [nvmtl_surface_writers objectForKey:cb->_queue];
        for (NVMTLSubmissionPart *part in cb->_parts) for (NVMTLTexture *t in part->surfaces) {
            if (!t->_surf) continue;
            if (!writes) { writes = [NSMutableDictionary new]; [nvmtl_surface_writers setObject:writes forKey:cb->_queue]; }
            NVMTLPendingSurfaceWrite *write = [NVMTLPendingSurfaceWrite new];
            write->buffer = cb; write->texture = t; write->seed = IOSurfaceGetSeed(t->_surf);
            writes[nvmtl_surface_writer_key(t)] = write;
        }
    }
}
// WindowServer frame completion, with NVAccel's nvSurfGpuEscape: each surface a WindowServer command buffer renders is
// marked pending when it commits and ready when the GPU has finished it, and the swap waits for that in the kernel, off
// WindowServer's thread (NVIDIA completes flips on the display's flip event, never in the compositor). The marks go
// through NVK's surface escape because WindowServer's sandbox denies sysctl writes. A mark the kernel does not take (an
// older NVAccel, debug.nvaccel_surface_gpu_on=0) keeps WindowServer's own wait; that answer is re-read every second.
static _Atomic int nvmtl_ws_marks_on = -1;
static _Atomic uint64_t nvmtl_ws_marks_checked;
static BOOL nvmtl_ws_kernel_waits(void) {
    static int ws = -1;
    if (ws < 0) ws = getprogname() && !strcmp(getprogname(), "WindowServer") && !getenv("NVMTL_WS_WAIT_COMPLETION");
    if (!ws) return NO;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (atomic_load(&nvmtl_ws_marks_on) < 0 || now - atomic_load(&nvmtl_ws_marks_checked) > 1000000000ull) {
        const int on = nvmtl_vk_surface_gpu_mark(0, 0) == 0;   // surface 0: a probe the kernel answers and ignores
        if (on != atomic_exchange(&nvmtl_ws_marks_on, on))
            nvlog("WindowServer frame completion: %s", on ? "the swap waits in NVAccel (no composite wait here)" : "waiting for each composite here");
        atomic_store(&nvmtl_ws_marks_checked, now);
    }
    return atomic_load(&nvmtl_ws_marks_on) == 1;
}
static const void *const nvmtl_ws_marks_key = &nvmtl_ws_marks_key;
static void nvmtl_ws_mark(uint32_t sid, BOOL pending) { (void)nvmtl_vk_surface_gpu_mark(sid, pending); }
// Marking WindowServer's surfaces newest in VRAM at commit is only safe when NVAccel's page-off waits for a pending
// surface (NVAccelSurfaceWait). Without that wait a CPU lock or a copied present pages the surface off while the GPU
// is still drawing it: blank window panes, a torn band, a Dock without its icons. Such an accelerator (a package that
// pairs this plugin with an older one) keeps the ordering it was built for: the surface is marked newest after the GPU
// has finished, and the pending marks are released when the whole command buffer has. Read once per process.
static BOOL nvmtl_ws_surface_wait(void) {
    static int on = -1;
    if (on < 0) {
        on = nvmtl_vk_accel_surface_wait() ? 1 : 0;
        nvlog("WindowServer surfaces: %s", on ? "marked newest in VRAM at commit (NVAccel's page-off waits for the GPU)"
                                              : "marked newest after the GPU finishes (NVAccel's page-off does not wait)");
    }
    return on == 1;
}
// What one WindowServer command buffer holds: the surfaces it marked pending in the kernel, and the textures whose shared
// VRAM its commit marked newest. early is fixed at commit (nvmtl_ws_surface_wait): the marks are released part by part.
@interface NVMTLSurfaceHolds : NSObject { @public NSMutableSet *ids; NSSet *dirtied; BOOL early; } @end
@implementation NVMTLSurfaceHolds @end
// A texture whose part has landed while its surface is still held, published by the holder that releases it last.
// dirtied: the commit marked its VRAM newest, so publication is bookkeeping only (nvmtlSurfaceOutDirtied:).
@interface NVMTLDeferredPublication : NSObject { @public NVMTLTexture *texture; BOOL dirtied; __weak NVMTLCommandBuffer *owner; } @end
@implementation NVMTLDeferredPublication @end
// The kernel keeps one pending bit per surface, with no owner. WindowServer commits overlapping command buffers that
// write the same surface, so the holders are counted here and the kernel mark is released only when the last of them has
// finished with it; an older command buffer finishing first would otherwise release a surface the newer one still writes.
// With the early ordering nothing is published while its surface is still held. A dirtied texture's bookkeeping would
// call the surface current with another write in flight; a full publication (a private copy, or a texture whose commit
// mark was refused) locks the surface, and that lock's page-off would wait for a mark only this completion thread can
// release. Those textures wait in nvmtl_ws_deferred for the holder that releases the surface last.
// The lock is its own, never the command-buffer class lock, and nothing that can wait for the accelerator runs under it:
// a page-off waiting for a mark holds the accelerator lock, and the release it waits for must always get through.
static NSCountedSet *nvmtl_ws_pending_holds;
static NSMutableDictionary<NSNumber *, NSMutableArray<NVMTLDeferredPublication *> *> *nvmtl_ws_deferred;
static NSObject *nvmtl_ws_lock(void) {
    static NSObject *lock; static dispatch_once_t once;
    dispatch_once(&once, ^{ lock = [NSObject new]; });
    return lock;
}
static void nvmtl_ws_defer(NVMTLCommandBuffer *owner, NVMTLTexture *t, BOOL dirtied, uint32_t sid) {
    @synchronized (nvmtl_ws_lock()) {
        if (!nvmtl_ws_deferred) nvmtl_ws_deferred = [NSMutableDictionary new];
        NSMutableArray *waiting = nvmtl_ws_deferred[@(sid)];
        if (!waiting) nvmtl_ws_deferred[@(sid)] = waiting = [NSMutableArray new];
        // a texture written again keeps only its latest place in the order: published at its earlier place, a private
        // copy written between the two would be copied out after it and leave the older pixels current
        for (NSUInteger i = 0; i < waiting.count; i++) if (((NVMTLDeferredPublication *)waiting[i])->texture == t) { [waiting removeObjectAtIndex:i]; break; }
        NVMTLDeferredPublication *d = [NVMTLDeferredPublication new];
        d->texture = t; d->dirtied = dirtied; d->owner = owner;
        [waiting addObject:d];
    }
}
// One holder lets go of a surface. The last one releases the kernel mark and moves the textures waiting for it to settled.
static void nvmtl_ws_release(NVMTLSurfaceHolds *holds, uint32_t sid, NSMutableArray *settled) {
    NSNumber *n = @(sid);
    @synchronized (nvmtl_ws_lock()) {
        if (![holds->ids containsObject:n]) return;
        [holds->ids removeObject:n];
        [nvmtl_ws_pending_holds removeObject:n];
        if ([nvmtl_ws_pending_holds countForObject:n]) return;
        nvmtl_ws_mark(sid, NO);
        NSArray *waiting = nvmtl_ws_deferred[n];
        if (waiting) { [settled addObjectsFromArray:waiting]; [nvmtl_ws_deferred removeObjectForKey:n]; }
    }
}
// Publishes what was waiting, after the marks are released. Returns NO when one of cb's own textures could not be
// published (its command buffer fails, as before); another command buffer's has already completed, so that is logged.
static BOOL nvmtl_ws_publish_settled(NSArray *settled, NVMTLCommandBuffer *cb) {
    BOOL ok = YES;
    for (NVMTLDeferredPublication *d in settled) {
        if (d->dirtied ? [d->texture nvmtlSurfaceOutDirtied:YES] : [d->texture nvmtlSurfaceOut]) continue;
        if (cb && d->owner == cb) ok = NO;
        else nvlog("WindowServer surface %u: publication after its last write refused", (unsigned)IOSurfaceGetID(d->texture->_surf));
    }
    return ok;
}
// Commit, OUTSIDE the command-buffer class lock and before the pending-write records are stamped: the surfaces this
// command buffer writes are marked pending in the kernel before commit returns, so WindowServer's swap that follows finds
// the marks; with the early ordering their shared VRAM is first marked newest.
// A normal IOSurfaceLock waits for GPU work still in flight on the surface (only kIOSurfaceLockAvoidSync skips that),
// and WindowServer relies on it: a window capture locks the surface it is still drawing (SkyLight's
// do_finish_and_clear_capture_state). The VRAM copy was marked newest only after the GPU finished, so a lock that came
// first found the system copy current and read zeros (black screenshots, blank Dock thumbnails, black lock screen).
// Marked here, the lock pages the surface off, and the page-off waits for the pending mark to clear.
// The VRAM mark takes the accelerator lock, which a page-off waiting for a pending surface holds until the completion
// thread releases that surface. So it runs outside the class lock (the completion thread takes that one between command
// buffers), and before this command buffer's own pending marks: with those in first, a page-off of a surface this
// command buffer writes would wait for it, and it cannot complete while its commit waits here. Either way only the
// kernel's 100 ms bound would end the wait, and the page-off would then copy unfinished pixels.
// The VRAM mark moves the IOSurface seed, so the pending-write records are stamped after it
// (nvmtl_surface_register_writes): a record stamped before the move matched nothing, every frame's read of the surface
// still in flight took the CPU path (page-off, wait, 8 MB upload) on the compositor's thread, and a 144 Hz desktop ran
// at 90 frames a second.
// Early per-part release is safe only when every surface texture publishes without taking the surface lock or copying
// pixels: host-backed (_hostOn: the GPU wrote the IOSurface pages directly) or shared VRAM whose commit mark succeeded
// ([holds->dirtied containsObject:t] -> nvmtlSurfaceOutDirtied:YES, no copy). A private per-process copy on AMD/RADV
// (_hostOn == NO, _vramOn == NO, pnvk_surface_dirty == NULL) or a refused mark needs nvmtlSurfaceOut() to lock and read
// the surface back; releasing the kernel ready mark first would let a waiting display or page-off waiter wake against
// stale system memory (blank pane / torn band). Fail closed to the legacy whole-command-buffer ordering instead.
static BOOL nvmtl_ws_early_possible(NVMTLCommandBuffer *cb) {
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *t in part->surfaces) if (t->_surf) {
            NVMTLTexture *r = t->_parent ? t->_parent : t;
            if (r->_hostOn) continue;
            if (r->_vramOn && t->_vramOn) continue;
            return NO;
        }
    }
    return YES;
}
static BOOL nvmtl_ws_early_dirtied_ok(NVMTLCommandBuffer *cb, NSSet *dirtied) {
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *t in part->surfaces) if (t->_surf) {
            NVMTLTexture *r = t->_parent ? t->_parent : t;
            if (r->_hostOn) continue;
            if (r->_vramOn && dirtied && [dirtied containsObject:t]) continue;
            return NO;
        }
    }
    return YES;
}
// Publish one part's exact receipt. Called before nvmtl_ws_part_landed when the early ordering is active so a
// per-part ready mark's legacy surf-share arm cannot run before this exact ticket is consumed (and possibly advance
// the surface's newest ticket past it). Returns NO on any refusal; the caller keeps the legacy copy/mark path.
static BOOL nvmtl_ws_publish_part_receipt(NVMTLSubmissionPart *part, NVMTLFrameTarget *target) {
    nvmtl_ss_publish_receipt_t publishReceipt = {0};
    publishReceipt.connection = part->ssReceipt.connection;
    publishReceipt.epoch = part->ssReceipt.epoch;
    publishReceipt.seq = part->ssReceipt.seq;
    publishReceipt.surfaceID = part->ssReceipt.surfaceID;
    publishReceipt.plane = part->ssReceipt.plane;
    publishReceipt.generation = part->ssReceipt.generation;
    uint64_t acked = 0;
    return nvmtl_ss_note_submit_transaction(part->ssReceipt.seq, target->surfaceID, target->plane,
                                            target->generation) &&
           nvmtl_ss_publish_receipt(&publishReceipt, &acked) == 0 &&
           acked == part->ssReceipt.seq;
}
static void nvmtl_ws_mark_pending(NVMTLCommandBuffer *cb) {
    if (!nvmtl_ws_kernel_waits()) return;
    NSMutableSet *ids = nil;
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *t in part->surfaces) if (t->_surf) {
            if (!ids) ids = [NSMutableSet new];
            [ids addObject:@(IOSurfaceGetID(t->_surf))];
        }
    }
    if (!ids) return;
    NVMTLSurfaceHolds *holds = [NVMTLSurfaceHolds new];
    holds->ids = ids; holds->early = nvmtl_ws_surface_wait() && nvmtl_ws_early_possible(cb);
    if (holds->early) {
        NSMutableSet *dirtied = [NSMutableSet new];
        NSMutableDictionary<NSNumber *, NSNumber *> *marked = [NSMutableDictionary new];
        for (NVMTLSubmissionPart *part in cb->_parts) {
            if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            for (NVMTLTexture *t in part->surfaces) {
                if (!t->_surf || !t->_vramOn) continue;
                const uint32_t sid = (uint32_t)IOSurfaceGetID(t->_surf), plane = (uint32_t)t->_plane;
                NSNumber *key = @(((uint64_t)sid << 8) | (plane & 0xffu));
                NSNumber *done = marked[key];
                if (!done) {
                    done = @(nvmtl_vk_surface_dirty(sid, plane));
                    marked[key] = done;
                }
                if (!done.intValue) [dirtied addObject:t];
            }
        }
        holds->dirtied = dirtied;
    }
    if (holds->early && !nvmtl_ws_early_dirtied_ok(cb, holds->dirtied)) holds->early = NO;
    @synchronized (nvmtl_ws_lock()) {
        if (!nvmtl_ws_pending_holds) nvmtl_ws_pending_holds = [NSCountedSet new];
        for (NSNumber *n in ids) { [nvmtl_ws_pending_holds addObject:n]; nvmtl_ws_mark(n.unsignedIntValue, YES); }
    }
    objc_setAssociatedObject(cb, nvmtl_ws_marks_key, holds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
// The GPU has finished part index of cb. Without the early ordering, returns every texture of the part for nvmtlSurfaceOut
// and keeps the marks until the end of the command buffer (nvmtl_ws_mark_ready), as before. With it, returns nothing:
// this command buffer's mark on a surface is released after the last of its parts that writes the surface, and settled
// receives what the releases freed, to be published after them (a CPU lock waiting in the page-off for a mark holds the
// surface's lock, which publication takes). Released earlier, the swap or a capture would read the surface with a later
// part's write still in flight.
static NSArray *nvmtl_ws_part_landed(NVMTLCommandBuffer *cb, NSUInteger index, NSMutableArray *settled) {
    NVMTLSubmissionPart *part = cb->_parts[index];
    NVMTLSurfaceHolds *holds = objc_getAssociatedObject(cb, nvmtl_ws_marks_key);
    NSMutableArray *publish = [NSMutableArray new];
    if (!holds || !holds->early) { for (NVMTLTexture *t in part->surfaces) [publish addObject:t]; return publish; }
    NSMutableArray *last = [NSMutableArray new];
    for (NVMTLTexture *t in part->surfaces) {
        if (!t->_surf) { [publish addObject:t]; continue; }
        const uint32_t sid = (uint32_t)IOSurfaceGetID(t->_surf);
        // deferred before the release below, so the release that turns out to be the last one publishes it
        nvmtl_ws_defer(cb, t, [holds->dirtied containsObject:t], sid);
        BOOL later = NO;
        for (NSUInteger i = index + 1; i < cb->_parts.count && !later; i++) {
            NVMTLSubmissionPart *next = cb->_parts[i];
            if (![next isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            for (NVMTLTexture *other in next->surfaces) if (other->_surf && (uint32_t)IOSurfaceGetID(other->_surf) == sid) { later = YES; break; }
        }
        if (!later) [last addObject:@(sid)];
    }
    for (NSNumber *n in last) nvmtl_ws_release(holds, n.unsignedIntValue, settled);
    return publish;
}
// The command buffer has finished (or failed): every hold it still has is released, and what was waiting is published.
static void nvmtl_ws_mark_ready(NVMTLCommandBuffer *cb) {
    NVMTLSurfaceHolds *holds = objc_getAssociatedObject(cb, nvmtl_ws_marks_key);
    if (!holds) return;
    NSArray *ids; @synchronized (nvmtl_ws_lock()) { ids = holds->ids.allObjects; }
    NSMutableArray *settled = [NSMutableArray new];
    for (NSNumber *n in ids) nvmtl_ws_release(holds, n.unsignedIntValue, settled);
    objc_setAssociatedObject(cb, nvmtl_ws_marks_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    (void)nvmtl_ws_publish_settled(settled, nil);
}
static void nvmtl_surface_finish_writes(NVMTLCommandBuffer *cb) {
    nvmtl_ws_mark_ready(cb);
    @synchronized ([NVMTLCommandBuffer class]) {
        NSMutableDictionary *writes = [nvmtl_surface_writers objectForKey:cb->_queue];
        for (id key in [writes.allKeys copy]) {
            NVMTLPendingSurfaceWrite *write = writes[key];
            if (!write->buffer || write->buffer == cb) [writes removeObjectForKey:key];
        }
        if (!writes.count) [nvmtl_surface_writers removeObjectForKey:cb->_queue];
    }
}

@implementation NVMTLSubmissionPart
- (void)dealloc {
    if (inflight) {
        nvlog("commit: G-SUB BUG - a part submitted ahead reached dealloc unfinished; finishing it now");
        if (nvmtl_gsub_finish(self) != 0) {
            (void)CFBridgingRetain(resources); (void)CFBridgingRetain(surfaces); (void)CFBridgingRetain(scratch);
            memset(&commands, 0, sizeof commands);
            return;
        }
    }
    if (commands.cb) nvmtl_vk_cmd_abandon(&commands);
}
@end

static NSMutableArray<NVMTLCommandBuffer *> *nvmtl_pending_buffers;
static BOOL nvmtl_pumping;
static void nvmtl_pump_buffers(void);
static BOOL nvmtl_async_commit_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_ASYNC_COMMIT"); on = !(e && e[0] == '0');
        nvlog("commit: %s (NVMTL_ASYNC_COMMIT=%s)", on ? "ASYNC (default) - execution worker, submit ahead, queue capacity enforced" : "synchronous (NVMTL_ASYNC_COMMIT=0)", e ? e : "unset"); }
    return on;
}
static _Atomic unsigned long long gSkipEmpty;
static int nvmtl_skip_empty_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SKIP_EMPTY"); on = !(e && e[0] == '0');
        nvlog("commit: empty submission parts %s (NVMTL_SKIP_EMPTY=%s)", on ? "are NOT submitted" : "are submitted as before b78", e ? e : "unset"); }
    return on;
}

// PR28's publication wait remains opt-in on build34 until a scoped GPU trial.
// A queue-specific key follows target queues too; a label is not queue identity.
static char nvmtl_execution_queue_key;
static char nvmtl_callback_queue_key;
static _Atomic unsigned nvmtl_commits_marking;
static BOOL nvmtl_cb_writes_surfaces(NVMTLCommandBuffer *cb);
static BOOL nvmtl_surface_commit_wait_on(void) {
    static BOOL on; static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *e = getenv("NVMTL_SURFACE_COMMIT_WAIT"), *me = getprogname();
        const nvmtl_app_profile *profile = nvmtl_app_profile_this_process();
        const int profileOn = profile ? profile->runtime.surface_commit_wait : NVMTL_RUNTIME_INHERIT;
        const int killSwitch = getenv("NVMTL_NO_SURFACE_COMMIT_WAIT") != NULL;
        const int isWindowServer = me && !strcmp(me, "WindowServer");
        on = nvmtl_surface_commit_wait_effective(profileOn, e && !strcmp(e, "1"), killSwitch, isWindowServer);
    });
    return on;
}
static unsigned nvmtl_surface_commit_wait_ms(void) {
    static unsigned ms = 250; static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *e = getenv("NVMTL_SURFACE_COMMIT_WAIT_MS");
        int envValid = 0; unsigned long envMs = 0;
        if (e) {
            char *end; unsigned long n = strtoul(e, &end, 10);
            if (*e >= '0' && *e <= '9' && !*end && n >= 1 && n <= 2000) { envValid = 1; envMs = n; }
            else nvlog("surface commit wait: invalid budget; using 250 ms (allowed 1..2000)");
        }
        const nvmtl_app_profile *profile = nvmtl_app_profile_this_process();
        const int profileMs = profile ? profile->runtime.surface_commit_wait_ms : NVMTL_RUNTIME_INHERIT;
        ms = (unsigned)nvmtl_runtime_wait_ms_resolve(profileMs, envValid, envMs);
    });
    return ms;
}
static void nvmtl_surface_commit_prepare(NVMTLCommandBuffer *cb) {
    // Called after sealing, before dispatch, under the submission lock. The
    // worker replaces/removes _parts; never enumerate them after submission.
    if (!nvmtl_surface_commit_wait_on() || !nvmtl_cb_writes_surfaces(cb)) return;
    cb->_surfaceCommitGroup = dispatch_group_create();
    dispatch_group_enter(cb->_surfaceCommitGroup);
}
static BOOL nvmtl_surface_commit_wait(NVMTLCommandBuffer *cb) {
    if (!cb->_surfaceCommitGroup || dispatch_get_specific(&nvmtl_execution_queue_key)) return NO;
    const unsigned ms = nvmtl_surface_commit_wait_ms();
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const long pending = dispatch_group_wait(cb->_surfaceCommitGroup,
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC));
    const uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    if (pending) {
        static _Atomic unsigned long timeouts;
        const unsigned long n = atomic_fetch_add(&timeouts, 1) + 1;
        if (n <= 4 || !(n & (n - 1)))
            nvlog("surface commit wait: deadline expired after %llu us (budget %u ms, #%lu); publication unconfirmed, retaining pending work",
                (unsigned long long)(elapsed / 1000), ms, n);
    }
    nvtrace("surface commit wait: %s after %llu us (budget %u ms)", pending ? "deadline expired" : "ready",
        (unsigned long long)(elapsed / 1000), ms);
    // Timeout is not GPU completion: leave status, resources and reservations
    // to the existing execution path. No successful publication is inferred.
    return !pending;
}

@implementation NVMTLCommandBuffer (EventSubmission)
- (void)nvmtlReserveQueue {
    if (_reservation) return;
    NVMTLQueueReservation *r = [NVMTLQueueReservation new]; r->buffer = self;
    _reservation = r;
    if (!_queue->_reservations) _queue->_reservations = [NSMutableArray new];
    [_queue->_reservations addObject:r];
}
- (void)nvmtlReleaseReservation {
    if (_reservation) [_queue->_reservations removeObjectIdenticalTo:_reservation];
    _reservation = nil;
}
- (void)nvmtlSealPartWithSignal:(id)event value:(uint64_t)value restart:(BOOL)restart {
    if (!_parts) _parts = [NSMutableArray new];
    nvmtl_g79_flush(self);
    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    part->commands = _c;
    memset(&_c, 0, sizeof(_c));
    part->resources = [(NVMTLResSet *)_resources nvmtlTakeAll]; part->surfaces = [_surfDirty copy];
    /* Wave 18C (Item 273): snapshot the G2 plane usage table, encoder classification and explicit plane
     * marks for the RADV-boundary read/write classifier. Unclassified encoders fail closed. */
    memcpy(part->g2Planes, _g2Planes, sizeof part->g2Planes);
    part->g2PlaneCount = _g2PlaneCount > NVMTL_G2_PLANE_MAX_RECS ? NVMTL_G2_PLANE_MAX_RECS : _g2PlaneCount;
    {
        int write_enc = 1;
        if (_encSeqN != 0xFFFFFFFFu && (unsigned)_encSeqN == _nEnc) {
            write_enc = 0;
            for (unsigned si = 0u; si < _encSeqN; si++)
                if (_encSeq[si] != NVMTL_MIXED_ENC_KIND_RENDER) { write_enc = 1; break; }
        }
        part->g2HadWriteEncoder = write_enc ? YES : NO;
    }
    {
        NVMTLG2PlaneMarks *m = objc_getAssociatedObject(self, &nvmtl_g2_plane_marks_key);
        if (m) {
            part->g2WriteBufs = m->writes.count ? [m->writes.allObjects copy] : nil;
            part->g2ReadBufs = m->reads.count ? [m->reads.allObjects copy] : nil;
        }
    }
    // Snapshot the exact backing identity at seal time: the surface's seed/tag can move before this part reaches
    // the GPU, and a later frame must not borrow this part's ticket. No surface target records nothing.
    for (NVMTLTexture *t in part->surfaces) {
        NVMTLTexture *r = t->_parent ?: t;
        nvmtl_ss_mark_generation(t);
        if (!r->_surf || !(r->_vramOn || r->_hostOn) || r->_plane != 0 || !r->_ssGeneration) continue;
        NVMTLFrameTarget *target = [NVMTLFrameTarget new];
        target->surfaceID = (uint32_t)IOSurfaceGetID(r->_surf);
        target->plane = (uint32_t)r->_plane;
        target->generation = r->_ssGeneration;
        if (!part->ssTargets) part->ssTargets = [NSMutableArray new];
        [part->ssTargets addObject:target];
    }
    part->ssReceipt = (nvmtl_ss_receipt){0};
    // Another process may read an IOSurface once its writer is scheduled, and nothing orders its queue after ours.
    // Wave 8B RC1 (Item 221): that deferral is required for non-WindowServer strict_sync producers (camera, VT,
    // UURemote, screen capture) and for the legacy path where kernel completion marks are unavailable. When
    // WindowServer's display ordering is already provided by kernel marks (nvmtl_ws_kernel_waits()), deferring here
    // turns waitUntilScheduled into a full GPU-completion wait on the compositor main thread, so
    // nvmtl_ws_schedule_after_writes_resolve() publishes Scheduled at submit instead. The kernel probe is
    // re-evaluated every seal and never baked into `static`: it re-reads the mark state at most once a second and
    // drops to NO while NVMTL_WS_WAIT_COMPLETION is set.
    static int profileAfter = -2, envAfter = 0;
    if (profileAfter == -2) {
        const char *e = getenv("NVMTL_SCHEDULE_AFTER_SURFACE_WRITES");
        const nvmtl_app_profile *profile = nvmtl_app_profile_this_process();
        profileAfter = profile ? profile->runtime.schedule_after_surface_writes : NVMTL_RUNTIME_INHERIT;
        envAfter = e && e[0] == '1';
    }
    static int forceAfter = -1;
    if (forceAfter < 0) {
        const char *f = getenv("NVMTL_WS_FORCE_SCHEDULE_AFTER_WRITES");
        forceAfter = f && f[0] == '1';
    }
    const char *pn = getprogname();
    const int isWS = pn && !strcmp(pn, "WindowServer");
    const int waitCompletion = getenv("NVMTL_WS_WAIT_COMPLETION") != NULL;
    const int after = nvmtl_ws_schedule_after_writes_resolve(profileAfter, envAfter, isWS,
                                                             nvmtl_ws_kernel_waits(), waitCompletion, forceAfter);
    NVMTLTexture *drawable = _present ? (_present->_parent ?: _present) : nil;
    for (NVMTLTexture *s in part->surfaces) if (after && s != drawable) _scheduleAfterPublish = YES;
    part->scratch = [_scratch copy]; part->signalEvent = event; part->value = value;
    part->encoders = _nEnc - _nEncSealed; _nEncSealed = _nEnc;
    if (_g79Sig.count) { part->signals = [_g79Sig copy]; [_g79Sig removeAllObjects]; }
    [_parts addObject:part];
    [_surfDirty removeAllObjects]; [_scratch removeAllObjects];
    // The repeated-setBytes cache points at ring chunks without owning them; the part now owns those chunks and frees
    // them when it completes, which can happen while this command buffer is still being encoded. A cache entry that
    // outlived its chunk was bound and retained again by the next identical setBytes, and the compute encoder's binding
    // table later released a freed object (mediaanalysisd under MPS convolution, endEncoding / .cxx_destruct).
    memset(_g79BRing, 0, sizeof _g79BRing); memset(_g79BLen, 0, sizeof _g79BLen);
    // Recording goes on after this seal, and the encoders' binding tables still name these resources by raw Vulkan
    // handle: a later dispatch snapshots them again without rebinding. The command buffer keeps holding them until it
    // completes, as Metal's do. WAS: only the part held them, so a texture the app had released died when that part
    // completed and the next dispatch wrote its destroyed image view (NVK abort in get_sampled_image_view_desc under
    // nvk_UpdateDescriptorSets: mediaanalysisd, Safari, wallpapers).
    if (restart) for (id o in (NVMTLResSet *)part->resources) [(NVMTLResSet *)_resources addObject:o];
    if (restart && nvmtl_vk_cmd_begin(&_queue->_q, &_c)) {
        [self nvmtlRecordEncodingError:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory
            userInfo:@{NSLocalizedDescriptionKey:@"Could not allocate recording after event boundary"}]];
    }
}
- (void)nvmtlRecordWait:(id)event value:(uint64_t)value {
    if (!event || _committed) return;
    if (nvmtl_vk_native_optin_process() && !_nativeIneligible) {
        /* Create the record HERE when this is the command buffer's first native-relevant op: a wait recorded before
         * the compute encoder must still be part of the native record, or the commit would silently skip it. */
        if (!_native) _native = nvmtl_vk_native_rec_new();
        if (_native) {
            int have = 0; uint64_t cur = 0;
            if ([event respondsToSelector:@selector(signaledValue)]) {
                cur = ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)); have = 1;
            }
            nvmtl_vk_native_rec_note_event(_native, 0, (__bridge void *)event, value, have, cur);
        }
    }
    if (nvmtl_vk_native_blit_optin_process() && !_nativeBlitIneligible) {
        if (!_nativeBlit) _nativeBlit = nvmtl_vk_native_blit_rec_new();
        if (_nativeBlit) {
            int have = 0; uint64_t cur = 0;
            if ([event respondsToSelector:@selector(signaledValue)]) {
                cur = ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)); have = 1;
            }
            nvmtl_vk_native_blit_rec_note_event(_nativeBlit, 0, (__bridge void *)event, value, have, cur);
        }
    }
    if (nvmtl_g79_on(NVMTL_G79_EV)) {
        BOOL self_ = NO;
        for (NSArray *p in _g79Promised) if (p[0] == event && [p[1] unsignedLongLongValue] >= value) { self_ = YES; break; }
        BOOL held = !self_ && [event respondsToSelector:@selector(signaledValue)]
            && ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)) >= value;
        if (self_ || held) {
            if (_g79C2C && nvmtl_g79_on(NVMTL_G79_WFOLD)) { _g79Owed = YES; nvmtl_g79_count(G79C_WAITFOLD); }
            else if (_c.cb) { nvmtl_vk_cmd_barrier(&_c); _g79Owed = NO; _g79C2C = NO; }
            nvmtl_g79_count(self_ ? G79C_WAITSELF : G79C_WAITHELD);
            return;
        }
        nvmtl_g79_count(G79C_WAITSPLIT);
    }
    [self nvmtlSealPartWithSignal:nil value:0 restart:YES];
    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    part->waitEvent = event; part->value = value; [_parts addObject:part];
}
- (void)nvmtlRecordSignal:(id)event value:(uint64_t)value {
    if (!event || _committed) return;
    if (nvmtl_vk_native_optin_process() && !_nativeIneligible) {
        if (!_native) _native = nvmtl_vk_native_rec_new();
        if (_native) {
            int have = 0; uint64_t cur = 0;
            if ([event respondsToSelector:@selector(signaledValue)]) {
                cur = ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)); have = 1;
            }
            nvmtl_vk_native_rec_note_event(_native, 1, (__bridge void *)event, value, have, cur);
        }
    }
    if (nvmtl_vk_native_blit_optin_process() && !_nativeBlitIneligible) {
        if (!_nativeBlit) _nativeBlit = nvmtl_vk_native_blit_rec_new();
        if (_nativeBlit) {
            int have = 0; uint64_t cur = 0;
            if ([event respondsToSelector:@selector(signaledValue)]) {
                cur = ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)); have = 1;
            }
            nvmtl_vk_native_blit_rec_note_event(_nativeBlit, 1, (__bridge void *)event, value, have, cur);
        }
    }
    if (nvmtl_g79_on(NVMTL_G79_EV)) {
        if (!_g79Sig) _g79Sig = [NSMutableArray new];
        if (!_g79Promised) _g79Promised = [NSMutableArray new];
        [_g79Sig addObject:@[event, @(value)]]; [_g79Promised addObject:@[event, @(value)]];
        nvmtl_g79_count(G79C_SIGRIDE);
        return;
    }
    [self nvmtlSealPartWithSignal:event value:value restart:YES];
}
- (void)nvmtlDispatchHandlers:(NSArray *)handlers scheduled:(BOOL)scheduled {
    if (!handlers.count) return;
    dispatch_queue_t order;
    dispatch_queue_t customTarget;
    // the class, not the queue: apps may hold @synchronized(queue) while they wait for this command buffer.
    // Keep scheduledHandlers on their own serial queue separate from completedHandlers so an in-flight
    // completedHandler waiting on an app mutex (e.g. Dawn/SkiaGraphite DeviceBase::mMutex) can never block a later
    // command buffer's scheduledHandler or -[MTLCommandBuffer waitUntilScheduled].
    @synchronized ([NVMTLCommandQueue class]) {
        dispatch_queue_attr_t qosAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        if (scheduled) {
            if (!_queue->_scheduledOrderQueue) {
                _queue->_scheduledOrderQueue = dispatch_queue_create("com.nvmtl.scheduled-callbacks", qosAttr);
                dispatch_queue_set_specific(_queue->_scheduledOrderQueue, &nvmtl_callback_queue_key, &nvmtl_callback_queue_key, NULL);
            }
            order = _queue->_scheduledOrderQueue;
        } else {
            if (!_queue->_callbackOrderQueue) {
                _queue->_callbackOrderQueue = dispatch_queue_create("com.nvmtl.command-callbacks", qosAttr);
                dispatch_queue_set_specific(_queue->_callbackOrderQueue, &nvmtl_callback_queue_key, &nvmtl_callback_queue_key, NULL);
            }
            order = _queue->_callbackOrderQueue;
        }
        customTarget = _queue->_completionQueue;
    }
    dispatch_group_t grp = scheduled ? _scheduledGroup : _callbackGroup;
    for (NSUInteger i = 0; i < handlers.count; ++i) {
        dispatch_group_enter(grp);
    }
    dispatch_async(order, ^{
        dispatch_block_t run = ^{
            for (MTLCommandBufferHandler handler in handlers) {
                handler(self);
                dispatch_group_leave(grp);
            }
        };
        if (customTarget) dispatch_sync(customTarget, run);
        else run();
    });
}
- (void)nvmtlMarkScheduled {
    if (_scheduleAfterPublish) return;
    [_completionCondition lock];
    /* A command buffer that already reached a terminal state (a fast native retirement can complete before the
     * committing thread gets here) keeps Completed/Error: Scheduled is never published over it. */
    if (!_wasScheduled && !_executionDone) {
        _wasScheduled = YES; _cbstatus = MTLCommandBufferStatusScheduled;
        NSArray *handlers = [_scheduledHandlers copy]; [_scheduledHandlers removeAllObjects];
        [self nvmtlDispatchHandlers:handlers scheduled:YES];
        [_completionCondition broadcast];
    }
    [_completionCondition unlock];
}
- (void)nvmtlCollectDeviceTiming:(nvk_cmdbuf *)commands {
    if (!commands->timing.valid) { _gpuTimingInvalid = YES; return; }
    if (!_gpuTimingSeen) { _gpuTiming = commands->timing; _gpuTimingSeen = YES; }
    else {
        _gpuTiming.end_tick = commands->timing.end_tick;
        _gpuTiming.host_after_ns = commands->timing.host_after_ns;
    }
}
// NVMTL_WS_GPUTIME=1 (WindowServer only): where a command buffer's time goes, averaged over 2000 at a time: from its
// submission to the GPU starting it, the GPU running it, and from the GPU finishing to the plugin seeing that.
static void nvmtl_ws_gputime(double submitted, double start, double end, double seen)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_WS_GPUTIME"); on = e && e[0] == '1' && getprogname() && !strcmp(getprogname(), "WindowServer"); }
    if (!on || !submitted || !start || end < start) return;
    static double q, run, done, runMax; static unsigned n;
    q += start - submitted; run += end - start; done += seen - end; if (end - start > runMax) runMax = end - start;
    if (++n < 2000) return;
    nvlog("WS GPU time over %u command buffers: queued %.0f us, running %.0f us (max %.0f), finished-to-seen %.0f us",
          n, q / n * 1e6, run / n * 1e6, runMax * 1e6, done / n * 1e6);
    q = run = done = runMax = 0; n = 0;
}
- (void)nvmtlFinishExecution:(NSError *)error {
    // First error wins. An encoding refusal recorded earlier is the cause even when the queue submit that follows
    // reports a lost device; a device loss recorded first is not replaced by a later publication failure.
    if (error && !_cbError) {
        (void)[self nvmtlNoteFault:nvmtl_cb_fault_from_metal_error((int)error.code)
                          vkResult:0 detail:error.localizedDescription];
    }
    if (!_cbError && nvmtl_cb_recorded(&_fault)) {
        [_completionCondition lock];
        if (!_cbError) _cbError = [self nvmtlErrorFromFirstFault];
        [_completionCondition unlock];
    }
    error = _cbError;
    // Exactly once: the synchronous pump and the asynchronous execution worker can both reach a finished command
    // buffer, and a device loss can race both. Only the winner releases parts, publishes surfaces and fires handlers.
    // nvmtl_cb_finalize and nvmtl_cb_note_fault share one serialization point: a fault accepted before this call
    // turns the outcome into ERROR even when the local error was still nil, and a fault accepted after it is
    // refused. So COMPLETED is published only if no fault was accepted at or before the transition.
    int finalized = nvmtl_cb_finalize(&_fault, error ? NVMTL_CB_OUTCOME_ERROR : NVMTL_CB_OUTCOME_COMPLETED);
    if (finalized == NVMTL_CB_FINALIZE_DUPLICATE) {
        nvtrace("COMPLETE cb %p already finalized - duplicate completion ignored", (__bridge void *)self);
        return;
    }
    if (finalized == NVMTL_CB_FINALIZE_ERROR && !error) {
        [_completionCondition lock];
        if (!_cbError) _cbError = [self nvmtlErrorFromFirstFault];
        error = _cbError;
        [_completionCondition unlock];
    }
    if (error)
        nvlog("vk: command buffer %p%s finished with error %ld: %s (first cause retained; %u late handler%s)",
              (__bridge void *)self, _label.length ? [NSString stringWithFormat:@" (%@)", _label].UTF8String : "",
              (long)error.code, error.localizedDescription.UTF8String,
              atomic_load(&_fault.late_callbacks), atomic_load(&_fault.late_callbacks) == 1 ? "" : "s");
    if (_scheduleAfterPublish) { _scheduleAfterPublish = NO; [self nvmtlMarkScheduled]; }
    for (NSUInteger i = _nextPart; i < _parts.count; i++) {
        NVMTLSubmissionPart *p = _parts[i];
        if (![p isKindOfClass:[NVMTLSubmissionPart class]] || !p->inflight) continue;
        int result = nvmtl_gsub_finish(p);
        if (!result) [self nvmtlCollectDeviceTiming:&p->commands];
        else _gpuTimingInvalid = YES;
        if (result == -2) {
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            [nvmtl_quarantined_parts addObject:p];
        }
    }
    // Collect any unretired MTLEvent / MTLSharedEvent signals on parts that never reached normal per-part
    // retirement (early abort / error / abandoned recording) so Dawn / WebGPU / Electron MTLSharedEvent
    // listeners and waiters never stall forever on an orphaned serial.
    NSMutableArray *orphanedSignals = nil;
    for (NSUInteger i = _nextPart; i < _parts.count; i++) {
        NVMTLSubmissionPart *p = _parts[i];
        if (![p isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        if (p->signalEvent) {
            if (!orphanedSignals) orphanedSignals = [NSMutableArray new];
            [orphanedSignals addObject:@[p->signalEvent, @(p->value)]];
        }
        for (NSArray *s in p->signals) {
            if (!orphanedSignals) orphanedSignals = [NSMutableArray new];
            [orphanedSignals addObject:s];
        }
    }
    if (_g79Sig.count) {
        if (!orphanedSignals) orphanedSignals = [NSMutableArray new];
        [orphanedSignals addObjectsFromArray:_g79Sig];
        [_g79Sig removeAllObjects];
    }
    if (!error) {
        for (dispatch_block_t action in _presentations) action();
    }
    [_presentations removeAllObjects]; _present = nil;
    _presentWindowAttached = NO; _presentDrawableLayer = nil;
    double deviceStart = 0, deviceEnd = 0;
    if (!error && _gpuTimingSeen && !_gpuTimingInvalid)
        (void)nvmtl_vk_interval_seconds(&_gpuTiming, &deviceStart, &deviceEnd);
    nvmtl_surface_finish_writes(self);
    [_completionCondition lock];
    _gpuStart = deviceStart; _gpuEnd = deviceEnd;
    _legacyKernelEnd = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
    nvmtl_ws_gputime(_legacyKernelStart, deviceStart, deviceEnd, _legacyKernelEnd);
    _cbError = error; _cbstatus = error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    _executionDone = YES;
    /* Item 210/Issue #63: wake waitUntilScheduled/waitUntilCompleted here,
     * before the callbacks run.  A bounded fence give-up now reaches this
     * transition; without the broadcast a waiter could sleep through it. */
    [_completionCondition broadcast];
    [_completionCondition unlock];
    [_parts removeAllObjects];
    for (NSArray *s in orphanedSignals) {
        id ev = s[0];
        if ([ev respondsToSelector:@selector(setSignaledValue:)])
            ((void(*)(id,SEL,uint64_t))objc_msgSend)(ev, @selector(setSignaledValue:), [s[1] unsignedLongLongValue]);
    }
    // A finished command buffer lets go of everything only its GPU work needed: the setBytes ring and the scratch
    // buffers it filled, and any resources still listed on it. Apple's command buffers do the same. An app's
    // autorelease pool can keep thousands of finished command buffers alive during a long loop (Geekbench 7 does),
    // and holding these until the command buffer itself died filled VRAM until allocations were refused.
    [_scratch removeAllObjects]; _e78Ring = nil; _e78RingOff = 0; memset(_g79BRing, 0, sizeof _g79BRing);
    [(NVMTLResSet *)_resources removeAllObjects]; [_stTwins removeAllObjects];
    nvmtl_bus_iosurf_leases_clear(self);
    // Applications may retain completed command buffers. Pending overwrite
    // bookkeeping must not keep their IOSurfaces and VRAM alive indefinitely.
    [_surfOverwrites removeAllObjects]; _surfOverwrites = nil;
    if (!error) nvmtl_res2_cb_done(self);
    [self nvmtlReleaseCapacity];
}
- (void)nvmtlFinishCallbacks {
    // A second completion path must not run the handler list again.
    if (!nvmtl_cb_take_callbacks(&_fault)) return;
    [_completionCondition lock];
    NSArray *handlers = [_handlers copy]; [_handlers removeAllObjects];
    [self nvmtlDispatchHandlers:handlers scheduled:NO];
    _completionReady = YES;
    [_completionCondition broadcast]; [_completionCondition unlock];
    if (_surfaceCommitGroup) dispatch_group_leave(_surfaceCommitGroup);
}
static unsigned nvmtl_gsub_cap(void) {
    static int cap = -1;
    if (cap < 0) { const char *e = getenv("NVMTL_GSUB_INFLIGHT"); int v = e ? atoi(e) : 16;
        cap = v < 1 ? 1 : v > 32 ? 32 : v;
        nvlog("commit: G-SUB submit-ahead %s, at most %d parts in flight (NVMTL_GSUB_INFLIGHT=%s)",
              nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) ? "ON" : "off", cap, e ? e : "unset"); }
    return (unsigned)cap;
}
static BOOL nvmtl_gsub_ahead_on(void) { return nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) && nvmtl_gsub_cap(); }
static NSMapTable *nvmtl_evfold_submitted;
static _Atomic unsigned long long gEvFold, gEvFoldEmpty;
static BOOL nvmtl_evfold_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_EVFOLD"); on = !(e && e[0] == '0');
        nvlog("commit: sub1 EVFOLD %s - an event wait whose signal is already in the channel %s (NVMTL_EVFOLD=%s)",
              on ? "ON" : "off", on ? "is ordered by the channel, no CPU hold" : "is held until the CPU reads the signal", e ? e : "unset"); }
    return on;
}
static uint64_t nvmtl_evfold_promised(id event) {
    return event ? [[nvmtl_evfold_submitted objectForKey:event] unsignedLongLongValue] : 0;
}
static void nvmtl_evfold_promise(id event, uint64_t value) {
    if (!event || !nvmtl_evfold_on()) return;
    if (!nvmtl_evfold_submitted) nvmtl_evfold_submitted = [NSMapTable weakToStrongObjectsMapTable];
    if (value > nvmtl_evfold_promised(event)) [nvmtl_evfold_submitted setObject:@(value) forKey:event];
}
static void nvmtl_evfold_promise_part(NVMTLSubmissionPart *part) {
    if (part->signalEvent) nvmtl_evfold_promise(part->signalEvent, part->value);
    for (NSArray *s in part->signals) nvmtl_evfold_promise(s[0], [s[1] unsignedLongLongValue]);
}
static void nvmtl_evfold_census(_Atomic unsigned long long *c, const char *what) {
    const unsigned long long k = atomic_fetch_add(c, 1) + 1;
    if (!(k & (k - 1))) nvlog("commit: sub1 EVFOLD %llu %s", k, what);
}
static void nvmtl_gsub_census(void) {
    const unsigned long long k = atomic_load(&gsub_ahead);
    if (k & (k - 1)) return;
    uint64_t s[9]; nvmtl_vk_gsub_nvk_stats(s, 9);
    nvlog("commit: G-SUB %llu parts submitted ahead, peak %llu in flight | NVK %s submits %llu acquires %llu cpuwaits %llu slotwaits %llu fifowaits %llu deferred %llu reaped %llu waits %llu",
          k, (unsigned long long)atomic_load(&gsub_peak), s[0] == ~0ull ? "G-SUB ABSENT" : s[0] ? "async" : "SYNC (NVRM_ASYNC=0)",
          (unsigned long long)s[1], (unsigned long long)s[2], (unsigned long long)s[3], (unsigned long long)s[4],
          (unsigned long long)s[5], (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[8]);
}
// A texture over a copy-backed buffer must refresh the same bytes as a direct
// buffer binding. Keep direct managed-buffer writeback and copy each backing once.
static NSArray<NVMTLBuffer *> *nvmtl_submission_copies(NSSet *resources, BOOL writtenOnly) {
    NSMutableSet<NVMTLBuffer *> *copies = nil;
    for (id resource in resources) {
        NVMTLBuffer *buffer = nil;
        if ([resource isKindOfClass:[NVMTLBuffer class]]) buffer = resource;
        else if ([resource isKindOfClass:[NVMTLTexture class]]) {
            NVMTLTexture *texture = resource;
            if (writtenOnly && texture->_usage != MTLTextureUsageUnknown &&
                !(texture->_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) continue;
            buffer = texture->_backBuf ?: (texture->_parent ? texture->_parent->_backBuf : nil);
        }
        if (!buffer || (!buffer->_hostPtr && !buffer->_shadow.map)) continue;
        if (!copies) copies = [NSMutableSet new];
        [copies addObject:buffer];
    }
    return copies.allObjects;
}
static void nvmtl_prepare_submission_copies(NVMTLSubmissionPart *part) {
    if (part->copyInputsPrepared) return;
    // A sealed part's membership and its buffers' backing modes do not change.
    // The ahead pass can retry a held part many times: discover its upload
    // backings once, but refresh their bytes only when it actually submits.
    part->copyInputs = nvmtl_submission_copies(part->resources, NO);
    for (NVMTLBuffer *buffer in part->copyInputs) {
        if (buffer->_hostPtr) { part->hasHostCopies = YES; break; }
    }
    part->copyInputsPrepared = YES;
}
- (BOOL)nvmtlSubmitAhead {
    // a commit still putting its kernel marks in (nvmtlSubmitWithEvents) must not reach the GPU before them
    if (_executionDone || _cbError || !_committed || _commitMarking) return NO;
    if (_nextSubmit < _nextPart) _nextSubmit = _nextPart;
    while (_nextSubmit < _parts.count) {
        if (atomic_load(&gsub_inflight) >= nvmtl_gsub_cap()) return NO;
        NVMTLSubmissionPart *part = _parts[_nextSubmit];
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) return NO;
        if (part->claimed) return NO;
        if (part->waitEvent) {
            if (!nvmtl_evfold_on() || nvmtl_evfold_promised(part->waitEvent) < part->value) return NO;
            part->waitFolded = YES; _nextSubmit++; nvmtl_evfold_census(&gEvFold, "event waits ordered by the channel (no CPU hold)");
            continue;
        }
        if (!part->commands.cb) return NO;
        if (!part->encoders && !part->resources.count && !part->surfaces.count && !part->scratch.count && nvmtl_skip_empty_on()) {
            if (!nvmtl_evfold_on() || _nextSubmit + 1 >= _parts.count) return NO;
            [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
            nvmtl_vk_cmd_abandon(&part->commands);
            part->aheadEmpty = YES; _nextSubmit++;
            nvmtl_evfold_promise_part(part);
            nvmtl_evfold_census(&gEvFoldEmpty, "empty split parts retired by the ahead pass");
            continue;
        }
        nvmtl_prepare_submission_copies(part);
        {
            static int hold = -1;
            if (hold < 0) { const char *e = getenv("NVMTL_GSUB_HOSTPTR_LIFT"); hold = (e && *e && *e != '0') ? 0 : 1; }
            if (hold && part->hasHostCopies) return NO;
        }
        nvmtl_inflight *f = nvmtl_vk_inflight_new();
        if (!f) return NO;
        for (NVMTLBuffer *buffer in part->copyInputs) nvmtl_buffer_sync_in(buffer);
        [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        NVMTLFrameTarget *submitTarget = part->ssTargets.count == 1 ? part->ssTargets[0] : nil;
        nvmtl_native_radv_before(part);
        const int r = nvmtl_vk_submit_begin(&part->commands, f,
                                            submitTarget ? submitTarget->surfaceID : 0,
                                            submitTarget ? submitTarget->plane : 0,
                                            submitTarget ? submitTarget->generation : 0);
        _nextSubmit++;
        if (r) {
            nvmtl_native_radv_abort(part);
            nvmtl_vk_inflight_free(f);
            part->aheadFailed = r;
            return NO;
        }
        part->inflight = f;
        nvmtl_ss_inflight_receipt(f, &part->ssReceipt);
        nvmtl_evfold_promise_part(part);
        const unsigned long long n = atomic_fetch_add(&gsub_inflight, 1) + 1;
        if (n > atomic_load(&gsub_peak)) atomic_store(&gsub_peak, n);
        atomic_fetch_add(&gsub_ahead, 1);
        nvmtl_gsub_census();
    }
    return YES;
}
static void nvmtl_gsub_ahead_pass1(void);
static void nvmtl_gsub_ahead_pass(void) {
    for (int round = 0; round < 64; round++) {
        const unsigned long long before = atomic_load(&gEvFold);
        nvmtl_gsub_ahead_pass1();
        if (atomic_load(&gEvFold) == before) break;
    }
}
static void nvmtl_gsub_ahead_pass1(void) {
    NSMutableSet *queues = [NSMutableSet new];
    for (NVMTLCommandBuffer *cb in nvmtl_pending_buffers) {
        id q = cb->_queue;
        if (!q || [queues containsObject:q]) continue;
        [queues addObject:q];
        for (NVMTLQueueReservation *r in [cb->_queue->_reservations copy]) {
            NVMTLCommandBuffer *b = r->buffer;
            if (!b) continue;
            if (![b nvmtlSubmitAhead]) break;
        }
    }
}
- (BOOL)nvmtlAdvancePart {
    if (_executionDone) return NO;
    if (_cbError) { [self nvmtlFinishExecution:_cbError]; return YES; }
    if (_nextPart >= _parts.count) { [self nvmtlFinishExecution:nil]; return YES; }
    NVMTLSubmissionPart *part = _parts[_nextPart];
    BOOL ahead;   // claimed under the class lock: the commit-time pass stops at a claimed part
    @synchronized ([NVMTLCommandBuffer class]) { ahead = part->inflight || part->aheadFailed; part->claimed = YES; }
    if (part->waitEvent && !ahead && !part->waitFolded) {
        if (![part->waitEvent respondsToSelector:@selector(signaledValue)]) {
            [self nvmtlFinishExecution:[self nvmtlErrorForFault:NVMTL_CB_FAULT_EVENT vkResult:0
                detail:@"Cannot wait on an event from another backend"]];
            return YES;
        }
        uint64_t have = ((uint64_t(*)(id,SEL))objc_msgSend)(part->waitEvent,@selector(signaledValue));
        if (have < part->value) { @synchronized ([NVMTLCommandBuffer class]) { part->claimed = NO; } return NO; }
    }
    if (!ahead && part->commands.cb && !part->encoders && !part->resources.count && !part->surfaces.count && !part->scratch.count && nvmtl_skip_empty_on()) {
        [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        nvmtl_vk_cmd_abandon(&part->commands);
        const unsigned long long k = atomic_fetch_add(&gSkipEmpty, 1);
        if (!k || ((k + 1) & 0xFFF) == 0) nvlog("commit: %llu empty submission parts NOT submitted (no encoder, no resources) - each WAS a full submit + wait", k + 1);
    }
    if (part->commands.cb || ahead) {
        int result;
        if (part->inflight) {
            [self nvmtlMarkScheduled];
            if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
            result = nvmtl_gsub_finish(part);
        } else if (part->aheadFailed) {
            [self nvmtlMarkScheduled];
            if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
            result = part->aheadFailed;
        } else {
            /* Sync host-copy input buffers BEFORE publishing MTLCommandBufferStatusScheduled
             * (matching nvmtlSubmitAhead), so scheduled handlers never unmap client pages mid-copy. */
            nvmtl_prepare_submission_copies(part);
            for (NVMTLBuffer *buffer in part->copyInputs) nvmtl_buffer_sync_in(buffer);
            [self nvmtlMarkScheduled];
            if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
            nvmtl_inflight *inlinePart = nvmtl_vk_inflight_new();
            if (!inlinePart) result = -1;
            else {
                NVMTLFrameTarget *submitTarget = part->ssTargets.count == 1 ? part->ssTargets[0] : nil;
                nvmtl_native_radv_before(part);
                result = nvmtl_vk_submit_begin(&part->commands, inlinePart,
                                               submitTarget ? submitTarget->surfaceID : 0,
                                               submitTarget ? submitTarget->plane : 0,
                                               submitTarget ? submitTarget->generation : 0);
                if (!result) {
                    nvmtl_ss_inflight_receipt(inlinePart, &part->ssReceipt);
                    result = nvmtl_vk_submit_finish(inlinePart);
                }
                nvmtl_native_radv_after(part, result == 0);
                nvmtl_vk_inflight_free(inlinePart);
            }
        }
        if (result == -2) {
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            [nvmtl_quarantined_parts addObject:part];
        }
        if (result == 0) [self nvmtlCollectDeviceTiming:&part->commands];
        BOOL published = result == 0;
        // Publish only for a provable single-target single-submit on this connection. The receipt carries the exact
        // identity back from Mesa; never use a global newest ticket or write the same seq to every target. If the
        // receipt is absent or does not name exactly one sealed target, keep the copy/mark path and publish nothing.
        NVMTLFrameTarget *receiptTarget = nil;
        enum NVMTLSubmitEvidence evidence = NVMTLSubmitGPUFailed;
        if (published) {
            if (!part->surfaces.count) evidence = NVMTLSubmitNoDirtyRecords;
            else if (!part->ssTargets.count) evidence = NVMTLSubmitNoShareTarget;
            else if (part->ssTargets.count > 1) evidence = NVMTLSubmitManyShareTargets;
            else if (!part->ssReceipt.seq) evidence = NVMTLSubmitNoReceipt;
            else evidence = NVMTLSubmitMismatchedReceipt;
        }
        if (published && part->ssReceipt.seq && part->ssTargets.count == 1) {
            NVMTLFrameTarget *target = part->ssTargets[0];
            if (target->surfaceID == part->ssReceipt.surfaceID && target->plane == part->ssReceipt.plane &&
                target->generation == part->ssReceipt.generation)
                receiptTarget = target;
        }
        if (published) {
            // the GPU has finished this part: its surfaces' kernel marks are released (nvmtl_ws_part_landed) before the
            // surface work below, which takes the surface's own lock
            NSMutableArray *settled = [NSMutableArray new];
            NVMTLSurfaceHolds *holds = objc_getAssociatedObject(self, nvmtl_ws_marks_key);
            const BOOL early = holds && holds->early;
            // Optional bridge. The submit receipt is captured under the same mutex as QueueSubmit and contains the
            // connection identity as well as the exact seq. Consume that receipt directly: no newest-ticket lookup and
            // no COMPOSITE until ARM ACKs the caller's seq. Any refusal (gate off, missing provider, wrong ACK,
            // closed/reopened connection) falls back to the copy/mark path that already succeeded; it never fails an
            // already completed command buffer.
            // With the early ordering nvmtl_ws_part_landed releases the kernel ready mark per part, and on a real
            // surface that release calls the legacy newest-ticket surf-share arm. Publish the exact receipt before
            // that release so the legacy arm cannot consume or supersede the ticket this command buffer names (the
            // non-early path already publishes the exact receipt before its end-of-command-buffer ready mark/arm).
            if (early && receiptTarget && published && result == 0) {
                if (nvmtl_ws_publish_part_receipt(part, receiptTarget)) evidence = NVMTLSubmitPublished;
                else { evidence = NVMTLSubmitPublishRefused; receiptTarget = nil; }
            }
            for (NVMTLTexture *texture in nvmtl_ws_part_landed(self, _nextPart, settled)) if (![texture nvmtlSurfaceOut]) published = NO;
            if (!published) evidence = NVMTLSubmitSurfaceOutFailed;
            if (!early && receiptTarget && published && result == 0) {
                if (nvmtl_ws_publish_part_receipt(part, receiptTarget)) evidence = NVMTLSubmitPublished;
                else { evidence = NVMTLSubmitPublishRefused; receiptTarget = nil; }
            }
            if (!nvmtl_ws_publish_settled(settled, self)) published = NO;
            for (NVMTLBuffer *buffer in nvmtl_submission_copies(part->resources, YES)) nvmtl_buffer_sync_out(buffer);
        }
        nvmtl_ws_submit_evidence(part, evidence);
        if (!published) {
            // Carry the backend's first failure into the Metal error. -2 is the backend's device-loss answer
            // (nvmtl_vk_submit_begin/finish); a later command buffer that reaches the disabled backend gets the
            // same first cause, not a fresh generic message.
            int fault = result == -2 ? NVMTL_CB_FAULT_LOST : (result ? NVMTL_CB_FAULT_SUBMIT : NVMTL_CB_FAULT_PUBLISH);
            int vk = 0;
            const char *stage = result == -2 ? "vkQueueSubmit" : NULL;
            if (result == -2) (void)nvmtl_vk_first_fault(&vk, &stage);
            NSString *detail = result == -2 ? [NSString stringWithFormat:@"%s", stage ?: "vkQueueSubmit"]
                             : result       ? @"command buffer submission failed"
                                            : @"surface write not published";
            [self nvmtlFinishExecution:[self nvmtlErrorForFault:fault vkResult:vk detail:detail]];
            return YES;
        }
    }
    if (part->signalEvent) {
        if (![part->signalEvent respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[self nvmtlErrorForFault:NVMTL_CB_FAULT_EVENT vkResult:0
                detail:@"Cannot signal an event from another backend"]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(part->signalEvent,@selector(setSignaledValue:),part->value);
    }
    for (NSArray *s in part->signals) {
        id event = s[0];
        if (![event respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[self nvmtlErrorForFault:NVMTL_CB_FAULT_EVENT vkResult:0
                detail:@"Cannot signal an event from another backend"]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(event, @selector(setSignaledValue:), [s[1] unsignedLongLongValue]);
    }
    _parts[_nextPart++] = [NSNull null];
    if (_nextPart == _parts.count) { nvtrace("COMPLETE cb %p t=%llu", (__bridge void *)self, (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000));
        [self nvmtlFinishExecution:nil]; }
    return YES;
}
- (void)nvmtlSubmitWithEvents {
    if (!_committed && [self nvmtlTryNativeCommit]) return;
    @synchronized ([NVMTLCommandBuffer class]) {
        if (_committed) return;
        [self nvmtlReserveQueue];
        _committed = YES; _commitMarking = YES;
        atomic_fetch_add(&nvmtl_commits_marking, 1u);
        if (!__atomic_load_n(&_rep, __ATOMIC_ACQUIRE)) __atomic_store_n(&_rep, nvmtl_ep_enter(), __ATOMIC_RELEASE);
        [_completionCondition lock]; _cbstatus = MTLCommandBufferStatusCommitted; [_completionCondition unlock];
        [self nvmtlSealPartWithSignal:nil value:0 restart:NO];
        nvmtl_surface_commit_prepare(self);
        /* Fallback snapshot: if any no-copy buffer could not acquire a private mach_vm_remap alias,
         * snapshot its live client bytes synchronously on the committing thread before [cb commit] returns. */
        for (id p in _parts) {
            if (![p isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            NVMTLSubmissionPart *part = (NVMTLSubmissionPart *)p;
            if (part->waitEvent) break;
            nvmtl_prepare_submission_copies(part);
            for (NVMTLBuffer *buffer in part->copyInputs) {
                if (buffer->_hostPtr && !buffer->_hostSyncPtr) nvmtl_buffer_sync_in(buffer);
            }
        }
    }
    // the commit's kernel marks can wait for the accelerator lock, so they go in outside the class lock (see
    // nvmtl_ws_mark_pending). This command buffer is committed and holds its queue reservation, but nothing submits it
    // (_commitMarking stops the submit-ahead pass) or completes it (it is not pending yet) before its marks are in.
    nvmtl_ws_mark_pending(self);
    @synchronized ([NVMTLCommandBuffer class]) {
        _commitMarking = NO;
        atomic_fetch_sub(&nvmtl_commits_marking, 1u);
        nvmtl_surface_register_writes(self);
        if (!nvmtl_pending_buffers) nvmtl_pending_buffers = [NSMutableArray new];
        [nvmtl_pending_buffers addObject:self];
        nvmtl_pump_buffers();
    }
}
@end

static uint64_t nvmtl_pump_generation;
/* Synchronous pump.  Like the async worker, it must NEVER hold
 * @synchronized([NVMTLCommandBuffer class]) across -[cb nvmtlAdvancePart]:
 * that call can block in nvmtl_vk_submit_finish (now bounded, but still up to
 * the give-up), and every commit/enqueue/dealloc on another thread needs the
 * same lock.  Work out the batch and eligibility under the lock, advance
 * outside it, then reacquire to retire the command buffer.  The generation
 * counter catches a commit that arrived while the lock was dropped. */
static void nvmtl_pump_buffers_sync(void) {
    uint64_t gen;
    @synchronized ([NVMTLCommandBuffer class]) {
        ++nvmtl_pump_generation;
        gen = nvmtl_pump_generation;
        if (nvmtl_pumping) return;
        nvmtl_pumping = YES;
    }
    for (;;) {
        NSArray *batch;
        @synchronized ([NVMTLCommandBuffer class]) { batch = [nvmtl_pending_buffers copy]; }
        BOOL progress = NO;
        for (NVMTLCommandBuffer *cb in batch) {
            BOOL eligible;
            @synchronized ([NVMTLCommandBuffer class]) {
                NSMutableArray *reservations = cb->_queue->_reservations;
                while (reservations.count && !((NVMTLQueueReservation *)reservations.firstObject)->buffer)
                    [reservations removeObjectAtIndex:0];
                eligible = reservations.firstObject == cb->_reservation;
            }
            if (!eligible) continue;
            if ([cb nvmtlAdvancePart]) progress = YES;
            @synchronized ([NVMTLCommandBuffer class]) {
                if (cb->_executionDone) {
                    [cb nvmtlReleaseReservation];
                    [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                    [cb nvmtlFinishCallbacks];
                }
            }
        }
        @synchronized ([NVMTLCommandBuffer class]) {
            if (!progress && gen == nvmtl_pump_generation) { nvmtl_pumping = NO; return; }
            gen = nvmtl_pump_generation;
        }
    }
}

static BOOL nvmtl_commit_ahead_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_COMMIT_AHEAD"); on = !(e && e[0] == '0');
        nvlog("commit: submit-ahead %s (NVMTL_COMMIT_AHEAD=%s)", on ? "also runs at commit while the worker waits" : "runs on the worker only", e ? e : "unset"); }
    return on;
}
static void nvmtl_pump_buffers(void) {
    static dispatch_once_t once; static dispatch_queue_t worker;
    const BOOL async = nvmtl_async_commit_on();
    if (async) dispatch_once(&once, ^{
        worker = dispatch_queue_create("nvmtl.execution", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(worker, &nvmtl_execution_queue_key, &nvmtl_execution_queue_key, NULL);
    });
    if (!async) { nvmtl_vk_clock_refresh(); nvmtl_pump_buffers_sync(); return; }
    @synchronized ([NVMTLCommandBuffer class]) {
        if (!nvmtl_pending_buffers.count) return;
        ++nvmtl_pump_generation;
        if (nvmtl_pumping) {
            // the worker may be blocked on an earlier part; without this the commit is scheduled only after that wait
            if (nvmtl_commit_ahead_on() && nvmtl_gsub_ahead_on()) nvmtl_gsub_ahead_pass();
            return;
        }
        nvmtl_pumping = YES;
        dispatch_async(worker, ^{
            for (;;) { @autoreleasepool {
                nvmtl_vk_clock_refresh();
                NSArray *batch; uint64_t generation;
                @synchronized ([NVMTLCommandBuffer class]) {
                    if (nvmtl_gsub_ahead_on()) nvmtl_gsub_ahead_pass();
                    batch = [nvmtl_pending_buffers copy]; generation = nvmtl_pump_generation;
                }
                BOOL progress = NO;
                for (NVMTLCommandBuffer *cb in batch) {
                    BOOL eligible;
                    @synchronized ([NVMTLCommandBuffer class]) {
                        NSMutableArray *reservations = cb->_queue->_reservations;
                        while (reservations.count && !((NVMTLQueueReservation *)reservations.firstObject)->buffer)
                            [reservations removeObjectAtIndex:0];
                        eligible = reservations.firstObject == cb->_reservation;
                    }
                    if (!eligible) continue;
                    if ([cb nvmtlAdvancePart]) progress = YES;
                    @synchronized ([NVMTLCommandBuffer class]) {
                        if (cb->_executionDone) {
                            [cb nvmtlReleaseReservation];
                            [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                            [cb nvmtlFinishCallbacks];
                        }
                    }
                }
                @synchronized ([NVMTLCommandBuffer class]) {
                    if (!progress && generation == nvmtl_pump_generation) {
                        nvmtl_pumping = NO; return;
                    }
                }
            } }
        });
    }
}

static uint64_t nvmtl_event_read(NSCondition *condition, uint64_t *storage) {
    [condition lock]; uint64_t value = *storage; [condition unlock]; return value;
}
static void nvmtl_event_signal(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, uint64_t value) {
    NSMutableArray *ready = [NSMutableArray new];
    [condition lock];
    if (value > *storage) *storage = value;
    value = *storage;
    for (NSArray *notification in notifications)
        if ([notification[1] unsignedLongLongValue] <= value) [ready addObject:notification];
    [notifications removeObjectsInArray:ready];
    [condition broadcast]; [condition unlock];
    for (NSArray *notification in ready) {
        MTLSharedEventListener *listener = notification[0];
        MTLSharedEventNotificationBlock block = notification[2];
        dispatch_queue_t dq = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        dispatch_async(dq, ^{ block(event, value); });
    }
    nvmtl_pump_buffers();
}
static void nvmtl_event_notify(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, MTLSharedEventListener *listener,
                              uint64_t wanted, MTLSharedEventNotificationBlock block) {
    if (!listener || !block) return;
    [condition lock]; uint64_t value = *storage;
    if (value < wanted) [notifications addObject:@[listener, @(wanted), [block copy]]];
    [condition unlock];
    if (value >= wanted) {
        dispatch_queue_t dq = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        dispatch_async(dq, ^{ block(event, value); });
    }
}
static BOOL nvmtl_event_wait(NSCondition *condition, uint64_t *storage, uint64_t wanted, uint64_t milliseconds) {
    [condition lock];
    if (*storage >= wanted || !milliseconds) {
        BOOL immediate = *storage >= wanted;
        [condition unlock];
        return immediate;
    }
    uint64_t lastVal = *storage;
    [condition unlock];

    nvmtl_pump_buffers();

    const BOOL unbounded = (milliseconds == UINT64_MAX);
    const uint64_t startNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t budgetNs = unbounded ? UINT64_MAX : (milliseconds > (UINT64_MAX / 1000000ull) ? UINT64_MAX : milliseconds * 1000000ull);
    unsigned idleSlices = 0;

    [condition lock];
    while (*storage < wanted) {
        const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t sliceMs = 25;
        if (!unbounded) {
            const uint64_t elapsedNs = nowNs >= startNs ? (nowNs - startNs) : 0;
            if (elapsedNs >= budgetNs) break;
            const uint64_t remMs = (budgetNs - elapsedNs + 999999ull) / 1000000ull;
            if (remMs < sliceMs) sliceMs = remMs ? remMs : 1;
        }
        [condition waitUntilDate:[NSDate dateWithTimeIntervalSinceNow:(double)sliceMs / 1000.0]];
        if (*storage >= wanted) break;
        if (*storage != lastVal) {
            lastVal = *storage;
            idleSlices = 0;
            continue;
        }
        if (unbounded) {
            // NVMTLSharedEvent is strictly intra-process. If zero command buffers are committing, pending, pumping,
            // or in flight in this process across 60 consecutive 25 ms slices (1.5 s) with zero event progress, no
            // GPU work in this process can ever signal `wanted`; break the deadlock instead of freezing the UI.
            [condition unlock];
            BOOL queueIdle = NO;
            @synchronized ([NVMTLCommandBuffer class]) {
                queueIdle = (nvmtl_pending_buffers.count == 0 && !nvmtl_pumping &&
                             atomic_load(&gsub_inflight) == 0 && atomic_load(&nvmtl_commits_marking) == 0);
            }
            if (!queueIdle) {
                idleSlices = 0;
                nvmtl_pump_buffers();
                [condition lock];
                continue;
            }
            nvmtl_pump_buffers();
            [condition lock];
            if (*storage >= wanted) break;
            if (++idleSlices >= 60) {
                static _Atomic unsigned long broke;
                const unsigned long n = atomic_fetch_add(&broke, 1) + 1;
                if (n <= 4 || !(n & (n - 1)))
                    nvlog("event wait: intra-process shared event stalled at %llu < %llu for 1500 ms with 0 GPU work in flight (#%lu); breaking deadlock",
                          (unsigned long long)*storage, (unsigned long long)wanted, n);
                *storage = wanted;
                [condition broadcast];
                break;
            }
        }
    }
    BOOL done = *storage >= wanted;
    [condition unlock];
    return done;
}
