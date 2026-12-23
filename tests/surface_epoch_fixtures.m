/*
 * CPU-only doubles for tests/test_nmplugin_surface_epoch.py.
 *
 * The runner extracts the production registration-epoch cache gate and the production selector-23 binding seed
 * (nvmtl_surface_cache_epoch_sync / nvmtl_surf_share_bind_surface) from src/nmplugin/NVMTLDevice.m and links them
 * against these doubles. No Vulkan, Metal, IOSurface or GPU object is created; nothing here measures hardware.
 *
 * The lazy epoch-upgrade cases additionally extract nvmtl_surface_ensure_shared,
 * nvmtl_surface_upgrade_root_locked and nvmtl_surface_view_resync_locked, so the doubles below must carry every
 * seam those functions touch (IOSurface geometry, the host-import seam, the alias-image seam, the view-build
 * seams and the device cache maps). Each stub counts its calls so the cases can assert the upgrade happened
 * exactly once, rolled back cleanly, or was skipped.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>   /* MTLTextureSwizzleChannels for the NVMTLTexture double */
#import <objc/runtime.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "phx_surf_span.h"
#include "nvmtl_surf_share.h"   /* nvmtl_ss_grant: the import seam's real type */
#include "nvmtl_srgb_storage_compat.h"
#include "nvmtl_surface_keep.h" /* nvmtl_surface_keep_root_bytes / _retired_bytes for the keep-size extract */

/* ---- IOSurface doubles ----
 * Importing <Metal/Metal.h> pulls in the real IOSurfaceRef.h, which declares these functions non-static. The
 * definitions below keep the exact declared signatures (strong-override linkable) and route them to the
 * __IOSurface double; CoreGraphics forward-declares IOSurfaceRef as `struct __IOSurface *`, completed here. */
struct __IOSurface {
    uint32_t sid, pixfmt, w, h, seed;
    size_t row, alloc;
    void *base;   // NULL models an unmappable surface (the upgrade guard refuses it)
};

uint32_t IOSurfaceGetID(IOSurfaceRef s) { return s->sid; }
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s) { return s->pixfmt; }
size_t IOSurfaceGetWidth(IOSurfaceRef s) { return s->w; }
size_t IOSurfaceGetHeight(IOSurfaceRef s) { return s->h; }
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s) { return s->row; }
size_t IOSurfaceGetAllocSize(IOSurfaceRef s) { return s->alloc; }
uint32_t IOSurfaceGetSeed(IOSurfaceRef s) { return s->seed; }
void *IOSurfaceGetBaseAddress(IOSurfaceRef s) { return s->base; }
size_t IOSurfaceGetPlaneCount(IOSurfaceRef s) { (void)s; return 1; }

/* ---- plugin seams the extracted production functions call ---- */
static uint64_t g_epoch = 1;
static int g_bind_ok = 0;
static int g_bind_calls = 0;
static uint32_t g_gen = 0;
static int g_share_on = 0;
static int g_import_fail = 0;   // 1: import_host fails; 2: succeeds but owns == 0 (plain Host Bo)
static int g_alias_fail = 0;    // 1: create_buffer_alias fails
static char g_last_log[512];

/* The canonical binding the production grant seam reports. A successful bind installs it in the current epoch;
 * g_grant_live == 0 models a binding that was retired (or never installed) underneath a long-lived wrapper, which
 * is exactly the case nvmtl_surface_ensure_shared must re-upgrade instead of trusting a stale _ssGeneration. */
static nvmtl_ss_grant g_live_grant;
static int g_grant_live = 1;
static uint32_t g_next_bo = 100;
static uint64_t g_bind_gen = 1;
static void reset_grant_model(void)
{
    memset(&g_live_grant, 0, sizeof g_live_grant);
    g_grant_live = 1;
    __atomic_fetch_add(&g_bind_gen, 1u, __ATOMIC_RELEASE);
}
/* Offline model of the plugin's binding-table generation (bumped on every identity change). */
uint64_t nvmtl_surf_share_bindings_gen(void)
{
    return __atomic_load_n(&g_bind_gen, __ATOMIC_ACQUIRE);
}

/* call counters (the cases assert on them) */
static int g_import_calls, g_alias_calls, g_view_create_calls, g_view_swz_calls;
static int g_img_destroy, g_buf_destroy, g_view_destroy, g_unowned_release_calls;

uint64_t nvmtl_ss_epoch(void) { return g_epoch; }
int nvmtl_surf_share_on(void) { return g_share_on; }
size_t nvmtl_vk_host_import_align(void) { return 16384; }
uint32_t nvmtl_surf_share_fourcc(uint32_t f) { return f == 0x42475241u ? 1u : 0u; }
int nvmtl_surf_share_bind(uint32_t surfaceID, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                          uint32_t pitch, uint64_t length)
{
    (void)plane; (void)format; (void)width; (void)height; (void)pitch; (void)length;
    g_bind_calls++;
    if (!g_bind_ok) return -1;
    /* A successful bind installs (or re-installs) this registration's live binding for the surface. A binding that
     * was lost hands out a fresh handle; a re-bind of a still-live one keeps its identity. */
    if (!g_grant_live || !g_live_grant.bo || g_live_grant.surfaceID != surfaceID) {
        g_live_grant.bo = ++g_next_bo;
        g_live_grant.surfaceID = surfaceID;
        __atomic_fetch_add(&g_bind_gen, 1u, __ATOMIC_RELEASE);
    }
    g_live_grant.connection = 1;
    g_live_grant.epoch = g_epoch;
    g_grant_live = 1;
    return 0;
}

/* The live cached grant the production ensure path checks before accepting a stale _ssGeneration. */
int nvmtl_surf_share_grant(uint32_t surfaceID, nvmtl_ss_grant *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!out || !g_grant_live || !g_live_grant.bo || g_live_grant.surfaceID != surfaceID) return -1;
    *out = g_live_grant;
    return 0;
}
int nvmtl_surf_share_release_if_unowned(uint32_t surfaceID)
{
    if (!surfaceID || !g_grant_live || !g_live_grant.bo || g_live_grant.surfaceID != surfaceID) return -1;
    g_unowned_release_calls++;
    memset(&g_live_grant, 0, sizeof g_live_grant);
    g_grant_live = 0;
    __atomic_fetch_add(&g_bind_gen, 1u, __ATOMIC_RELEASE);
    return 0;
}
static uint32_t nvmtl_vram_tag_bump(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    (void)surf; (void)plane; (void)seed;
    return ++g_gen;   /* production bumps the IOSurface tag on a successful bind */
}

/* ---- nvk helpers (declared before the import seam that uses them) ---- */
/* Field-exact doubles of the real nvmtl_vk.h structs: the extracted production code is compiled against these
 * layouts, so a field the production reads that the double lacks is a compile error, not a silent mismatch. */
typedef struct { void *buf; void *mem; void *map; size_t size; size_t alloc; int placed; void *pool; size_t poff; int imported; int bar1; size_t moff; int sparse, sysmem; int htype; nvmtl_ss_grant sharedGrant; } nvk_buffer;
typedef struct { void *img; void *mem; void *view; void *storage_view; uint32_t w, h; size_t alloc; uint32_t layout; uint32_t mips; uint32_t fmt, bpp; uint32_t storage, mtl_type, layers; int placed; uint32_t bw, bh; uint32_t samples; uint32_t sysmem; uint32_t vkflags, usage; uint32_t vpair; uint64_t up_token; } nvk_image;

int nvmtl_surf_share_import_host(uint32_t surfaceID, const void *base, uint64_t span,
                                 nvmtl_ss_host_import_fn import, void *ctx,
                                 nvmtl_ss_grant *grantOut, int *ownedOut)
{
    (void)base;
    if (!import) return -1;   // the production contract: a caller with no import callback is refused
    g_import_calls++;
    if (grantOut) memset(grantOut, 0, sizeof *grantOut);
    if (ownedOut) *ownedOut = 0;
    if (g_import_fail == 1) return -1;
    nvk_buffer *b = (nvk_buffer *)ctx;
    memset(b, 0, sizeof *b);
    b->buf = (void *)0x1000; b->size = span;
    /* The nominated identity the import consumed (zero when the surface has no live binding). */
    if (grantOut) (void)nvmtl_surf_share_grant(surfaceID, grantOut);
    if (ownedOut) *ownedOut = g_import_fail == 0;   // mode 2: the import succeeded but owns nothing
    return 0;
}

/* The host import seam the extracted nvmtl_host_import_cb forwards to. */
int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out)
{
    (void)ptr;
    memset(out, 0, sizeof *out);
    out->buf = (void *)0x1000; out->size = size;
    return 0;
}
/* The pixel-format seam the extracted view resync calls. */
int nvmtl_pixfmt_public(uint32_t f, uint32_t *vk, uint32_t *bpp, int *a8)
{
    (void)f;
    if (vk) *vk = 1;
    if (bpp) *bpp = 4;
    if (a8) *a8 = 0;
    return 0;
}

int nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage,
                                       int render, const nvk_buffer *b, size_t offset, size_t row_pitch,
                                       nvk_image *out)
{
    (void)a8; (void)storage; (void)render; (void)offset; (void)row_pitch; (void)b;
    g_alias_calls++;
    if (g_alias_fail) return -1;
    memset(out, 0, sizeof *out);
    out->img = (void *)0x2000; out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = bpp; out->mtl_type = 2;
    out->layers = 1; out->mips = 1;
    return 0;
}
int nvmtl_vk_image_view_create_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount,
                                     uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
    (void)img; (void)vkfmt; (void)a8; (void)baseLevel; (void)levelCount; (void)baseLayer; (void)layerCount; (void)mtl_view_type;
    g_view_create_calls++;
    if (g_view_create_calls % 7 == 0) return -1;   // deterministic failure path (case 7 drives it)
    *out_view = (void *)0x3000;
    return 0;
}
int nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount,
                                         uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type,
                                         const uint8_t *swz, void **out_view)
{
    (void)img; (void)vkfmt; (void)a8; (void)baseLevel; (void)levelCount; (void)baseLayer; (void)layerCount; (void)mtl_view_type; (void)swz;
    g_view_swz_calls++;
    *out_view = (void *)0x4000;
    return 0;
}
void nvmtl_vk_image_view_destroy(void *view) { if (view) g_view_destroy++; }
void nvmtl_vk_image_destroy(nvk_image *i) { if (i && i->img) g_img_destroy++; }
void nvmtl_vk_buffer_destroy(nvk_buffer *b) { if (b && b->buf) g_buf_destroy++; memset(b, 0, sizeof *b); }

static void nvlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof g_last_log, fmt, ap);
    va_end(ap);
}

/* ---- the production associated-object keys (the runner checks the declarations still agree) ---- */
static char nvmtl_surface_cache_key, nvmtl_surface_keep_key, nvmtl_surface_epoch_key, nvmtl_surface_roots_key;

/* ---- the retired-backing carrier (production: NVMTLRetiredBacking in NVMTLObjects.m) ----
 * The production implementation is an @implementation that calls nvmtl_vk_* on dealloc; here the same shape is
 * a class whose fields match exactly, and the extraction compiles the production dealloc logic inline in the
 * root cases. The extracted production functions only construct it and read its fields. */
@interface NVMTLRetiredBacking : NSObject { @public nvk_image _img; nvk_buffer _buf; void *_view; void *_swzView; void *_storageView; } @end
@implementation NVMTLRetiredBacking @end

/* ---- NVMTLTexture double with exactly the fields the extracted code touches ---- */
static _Atomic int g_alive;
@interface NVMTLTexture : NSObject {
@public
    uint32_t _ssGeneration;
    uint64_t _ssBindEpoch;
    uint64_t _ssAttemptEpoch;
    uint64_t _ssGrantGen;
    BOOL _ssWantShare;
    BOOL _ownDesc, _fbo, _drawable;
    NSUInteger _usage;
    uint64_t _iGen;
    uint64_t _viewGen;
    uint32_t _plane;
    BOOL _hostOn, _hostCopy;
    BOOL _surfOwned, _surfSynced, _hasSwz;
    uint32_t _surfSeed, _surfGen, _stex;
    IOSurfaceRef _surf;
    nvk_image _i;
    nvk_buffer _hostBuf;
    nvk_buffer _vramBuf;
    void *_ownView, *_ownStorageView, *_swzView, *_sampledDepthView;
    NSMutableArray *_retiredBackings;
    uint64_t _retiredBytes;
    uint64_t _lastUpgradeNs;   /* Item 265 P2: upgrade churn telemetry */
    uint32_t _rapidUpgrades;
    uint64_t _surfKeepBytes;
    id _surfCacheDev;
    NSMapTable *_surfCache;
    NSString *_surfKey;
    uint32_t _fmt, _mips, _baseLevel, _baseSlice, _viewType, _viewSlices;
    MTLTextureSwizzleChannels _swz;
    NVMTLTexture *_parent, *_viewParent;
}
@end
@implementation NVMTLTexture
- (instancetype)init { if ((self = [super init])) atomic_fetch_add(&g_alive, 1); return self; }
- (void)dealloc { atomic_fetch_sub(&g_alive, 1); }
@end
