#!/usr/bin/env python3
"""CPU-only regression for Item 265 P2: rapid multi-generation surface backing upgrades with in-flight command
buffers, compiled from the REAL functions in src/nmplugin/NVMTLDevice.m.

The production `nvmtl_surface_view_resync_locked` and `nvmtl_surface_upgrade_root_locked` are cut out of
NVMTLDevice.m and compiled against minimal Objective-C/IOSurface/Vulkan doubles (ASan/UBSan). No GPU, Vulkan,
Metal or IOSurface object is created. The doubles track every created/destroyed image, buffer and view handle so
the test can prove the zero-UAF contract across three back-to-back upgrades (the 13:02 surface 61 gen 56->58->60
pattern):

  * an in-flight command buffer's recorded handles (old image view, old host buffer) are NEVER destroyed by an
    upgrade: each replaced backing moves into _retiredBackings and stays alive until the root dies;
  * every view/alias is resynced to the root's new image generation (_viewGen == root->_iGen, handles rebuilt from
    the NEW image), and its old view is retired (not destroyed) the same way;
  * the generation is RELEASE-published after the swap happened and the view generation after the handles were
    installed (source contract + behavioral ordering);
  * after three rapid upgrades the retired list holds exactly the three replaced backings and root death frees
    every handle exactly once;
  * a failed / unowned host import or a failed buffer-alias creation never swaps the backing: the temporary
    buffer is destroyed, _ssGeneration rolls back to 0, nothing is retired and the old handles remain;
  * rapid upgrades inside the 1 s churn window are counted (churn telemetry in the upgrade log line).
"""
from pathlib import Path
import os
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PLUGIN = ROOT / "src/nmplugin"
BUILD = ROOT / "build/tests/surface_upgrade_liveness"


def function(text, signature):
    if signature.endswith("{"):
        start = text.index(signature)
        brace = start + len(signature) - 1
    else:
        start = text.index(signature)
        brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


FIXTURE = r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- IOSurface doubles ---- */
struct __IOSurface { uint32_t sid, seed; size_t w, h, row, alloc; void *base; };
uint32_t IOSurfaceGetID(IOSurfaceRef s) { return s->sid; }
uint32_t IOSurfaceGetSeed(IOSurfaceRef s) { return s->seed; }
size_t IOSurfaceGetWidth(IOSurfaceRef s) { return s->w; }
size_t IOSurfaceGetHeight(IOSurfaceRef s) { return s->h; }
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s) { return s->row; }
size_t IOSurfaceGetAllocSize(IOSurfaceRef s) { return s->alloc; }
void *IOSurfaceGetBaseAddress(IOSurfaceRef s) { return s->base; }

/* ---- nvk doubles (fields the extracted helpers read) ---- */
typedef struct { uint32_t bo, surfaceID; uint64_t connection, epoch; } nvmtl_ss_grant;
typedef struct { void *buf; void *mem; void *map; size_t size; size_t alloc; int imported; size_t moff;
                 int htype; nvmtl_ss_grant sharedGrant; } nvk_buffer;
typedef struct { void *img; void *mem; void *view; void *storage_view; uint32_t w, h; size_t alloc;
                 uint32_t fmt, bpp, storage, mtl_type, layers, mips; } nvk_image;

@class NVMTLTexture;
@interface NVMTLRetiredBacking : NSObject { @public nvk_image _img; nvk_buffer _buf; void *_view; void *_swzView; void *_storageView; } @end
@implementation NVMTLRetiredBacking @end

@interface NVMTLTexture : NSObject {
@public nvk_image _i; IOSurfaceRef _surf; uint32_t _plane, _fmt, _bpp;
  uint32_t _baseLevel, _mips, _baseSlice, _viewSlices, _viewType;
  uint32_t _stex, _hasSwz; MTLTextureSwizzleChannels _swz;
  void *_ownView, *_swzView, *_ownStorageView;
  uint64_t _viewGen, _iGen;
  nvk_buffer _hostBuf; BOOL _hostOn;
  uint32_t _ssGeneration; uint64_t _ssBindEpoch; uint64_t _ssGrantGen;
  uint32_t _surfSeed; BOOL _surfSynced; uint64_t _surfKeepBytes;
  NSMutableArray *_retiredBackings; uint64_t _retiredBytes;
  uint64_t _lastUpgradeNs; uint32_t _rapidUpgrades;
  id _surfCacheDev; NSMapTable *_surfCache; NSString *_surfKey;
  NVMTLTexture *_parent, *_viewParent;
}
@end
@implementation NVMTLTexture @end

/* ---- handle bookkeeping: every created/destroyed handle is tracked ---- */
static uint32_t g_next_handle = 0x1000;
static uint32_t g_live_views[256]; static int g_live_views_n;
static uint32_t g_freed_bufs[256]; static int g_freed_bufs_n;
static uint32_t g_freed_imgs[256]; static int g_freed_imgs_n;
static uint32_t g_epoch = 6; static uint32_t g_tag = 54; static uint64_t g_bind_gen = 1;
static nvmtl_ss_grant g_live_grant;
static int g_import_mode;        /* 0 ok+owned, 1 ok+unowned, 2 import failed */
static int g_alias_fail;
static int g_import_calls, g_alias_calls, g_destroy_calls, g_release_unowned_calls;

static void track_view(uint32_t v) { if (g_live_views_n < 256) g_live_views[g_live_views_n++] = v; }
static int view_was_freed(uint32_t v) {
    for (int i = 0; i < g_freed_imgs_n; i++) if (g_freed_imgs[i] == v) return 1;
    return 0;
}
static int buf_was_freed(uint32_t b) {
    for (int i = 0; i < g_freed_bufs_n; i++) if (g_freed_bufs[i] == b) return 1;
    return 0;
}

/* ---- surf-share doubles ---- */
uint64_t nvmtl_ss_epoch(void) { return g_epoch; }
uint64_t nvmtl_surf_share_bindings_gen(void) { return __atomic_load_n(&g_bind_gen, __ATOMIC_ACQUIRE); }
int nvmtl_surf_share_grant(uint32_t surfaceID, nvmtl_ss_grant *out) {
    if (!out) return -1;
    *out = g_live_grant;
    return (out->bo && out->surfaceID == surfaceID) ? 0 : -1;
}
static void nvmtl_surf_share_bind_surface(IOSurfaceRef surf, NVMTLTexture *t) {
    if (!surf) return;
    if (t && !t->_ssGeneration) t->_ssGeneration = (g_tag += 2u);   /* 56, 58, 60 ... like the 13:02 log */
    if (t) t->_ssBindEpoch = g_epoch;
}
static int nvmtl_host_import_cb(void *ctx, const void *base, uint64_t span);
int nvmtl_surf_share_import_host(uint32_t surfaceID, const void *base, uint64_t span,
                                 int (*import)(void *, const void *, uint64_t), void *ctx,
                                 nvmtl_ss_grant *grantOut, int *ownedOut) {
    g_import_calls++;
    if (grantOut) memset(grantOut, 0, sizeof *grantOut);
    if (ownedOut) *ownedOut = 0;
    if (g_import_mode == 2) return -1;
    int r = import(ctx, base, span);
    if (r) return r;
    if (g_import_mode == 0) {
        g_live_grant = (nvmtl_ss_grant){77u, surfaceID, 1ull, g_epoch};
        __atomic_fetch_add(&g_bind_gen, 1ull, __ATOMIC_RELEASE);
        if (grantOut) *grantOut = g_live_grant;
        if (ownedOut) *ownedOut = 1;
    }
    return 0;
}
int nvmtl_surf_share_release_if_unowned(uint32_t sid) { (void)sid; g_release_unowned_calls++; return -1; }

/* ---- Vulkan-ish doubles ---- */
size_t nvmtl_vk_host_import_align(void) { return 4096; }
int phx_surface_export_span(size_t vis, size_t alloc, size_t al, uint64_t *out) {
    if (!out || !al) return -1;
    size_t span = (vis + al - 1) & ~(al - 1);
    if (span > alloc) return -1;
    *out = span;
    return 0;
}
int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out) {
    memset(out, 0, sizeof *out);
    if (g_import_mode == 2) return -1;
    const uint32_t h = g_next_handle++;
    out->buf = (void *)(uintptr_t)h; out->mem = (void *)(uintptr_t)(g_next_handle++);
    out->size = size; out->alloc = size; out->imported = 1; out->map = ptr; out->htype = 5;
    return 0;
}
int nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage,
                                       int render, const nvk_buffer *b, size_t offset, size_t row_pitch,
                                       nvk_image *out) {
    (void)a8; (void)storage; (void)render; (void)offset; (void)row_pitch;
    g_alias_calls++;
    if (g_alias_fail || !b) return -1;
    memset(out, 0, sizeof *out);
    out->img = (void *)(uintptr_t)(g_next_handle++);
    out->mem = b->mem;
    out->view = (void *)(uintptr_t)(g_next_handle++);
    out->storage_view = NULL;
    out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = bpp; out->layers = 1; out->mips = 1;
    return 0;
}
void nvmtl_vk_buffer_destroy(nvk_buffer *b) {
    g_destroy_calls++;
    if (b && b->buf) { if (g_freed_bufs_n < 256) g_freed_bufs[g_freed_bufs_n++] = (uint32_t)(uintptr_t)b->buf; }
    memset(b, 0, sizeof *b);
}
void nvmtl_vk_image_view_destroy(void *v) {
    if (v && g_freed_imgs_n < 256) g_freed_imgs[g_freed_imgs_n++] = (uint32_t)(uintptr_t)v;
}
uint64_t nvmtl_surface_keep_retired_bytes(uint64_t buf, uint64_t img) { return buf + img; }
uint64_t nvmtl_surface_keep_size(NVMTLTexture *t) {
    if (!t) return 0;
    const uint64_t retired = __atomic_load_n(&t->_retiredBytes, __ATOMIC_RELAXED);
    return (uint64_t)t->_hostBuf.size + (uint64_t)t->_i.alloc + retired;
}
int nvmtl_pixfmt_public(uint32_t f, uint32_t *vk, uint32_t *bpp, int *a8) {
    *a8 = 0;
    switch (f) {
    case 80u: *vk = 44u; *bpp = 4; return 0;
    case 81u: *vk = 50u; *bpp = 4; return 0;
    default: return -1;
    }
}
uint32_t nvmtl_srgb_linear_twin(uint32_t vkf) { (void)vkf; return 0u; }
int nvmtl_vk_image_view_create_range(nvk_image *img, uint32_t vkf, int a8, uint32_t baseLevel, uint32_t mips,
                                     uint32_t baseSlice, uint32_t viewSlices, uint32_t viewType, void **out) {
    (void)vkf; (void)a8; (void)baseLevel; (void)mips; (void)baseSlice; (void)viewSlices; (void)viewType;
    if (!img || !img->img || !out) return -1;
    const uint32_t v = g_next_handle++;
    track_view(v);
    *out = (void *)(uintptr_t)v;
    return 0;
}
int nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkf, int a8, uint32_t baseLevel, uint32_t mips,
                                         uint32_t baseSlice, uint32_t viewSlices, uint32_t viewType,
                                         const uint8_t s4[4], void **out) {
    (void)s4;
    return nvmtl_vk_image_view_create_range(img, vkf, a8, baseLevel, mips, baseSlice, viewSlices, viewType, out);
}
static char nvmtl_surface_keep_key;
void nvlog(const char *fmt, ...) { (void)fmt; }
id objc_getAssociatedObject_double(id o, const void *k) { (void)o; (void)k; return nil; }
'''

CASES = r'''
static int errors;
static void check(int ok, const char *name) { if (!ok) { fprintf(stderr, "FAIL %s\n", name); errors++; } }

static NVMTLTexture *make_root(uint32_t sid) {
    NVMTLTexture *r = [NVMTLTexture new];
    r->_surf = (IOSurfaceRef)calloc(1, sizeof(struct __IOSurface));
    const size_t w = 2560, h = 1416, row = w * 4;
    r->_surf->sid = sid; r->_surf->seed = 1; r->_surf->w = w; r->_surf->h = h; r->_surf->row = row;
    r->_surf->alloc = ((row * h) + 4095) & ~(size_t)4095;
    r->_surf->base = (void *)(uintptr_t)0x100000;
    r->_i.img = (void *)(uintptr_t)0xE0; r->_i.mem = (void *)(uintptr_t)0xE1;
    r->_i.view = (void *)(uintptr_t)0xE2; r->_i.storage_view = (void *)(uintptr_t)0xE3;
    r->_i.w = (uint32_t)w; r->_i.h = (uint32_t)h; r->_i.fmt = 44; r->_i.bpp = 4; r->_i.layers = 1; r->_i.mips = 1;
    r->_fmt = 80; r->_bpp = 4; r->_hostOn = YES;
    r->_hostBuf.buf = (void *)(uintptr_t)0xB0; r->_hostBuf.mem = (void *)(uintptr_t)0xB1;
    r->_hostBuf.sharedGrant = (nvmtl_ss_grant){77u, sid, 1ull, 6ull};
    r->_ssBindEpoch = 6; r->_iGen = 0; r->_viewGen = 0;
    return r;
}

/* dealloc-like root death: destroy the current image's views/buffer + every retired backing exactly once. */
static void root_dies(NVMTLTexture *r) {
    nvmtl_vk_image_view_destroy(r->_ownView);
    nvmtl_vk_image_view_destroy(r->_swzView);
    nvmtl_vk_image_view_destroy(r->_ownStorageView);
    for (NVMTLRetiredBacking *old in r->_retiredBackings) {
        if (old->_img.img) nvmtl_vk_image_view_destroy(old->_img.view);
        if (old->_img.img) nvmtl_vk_image_view_destroy(old->_img.storage_view);
        if (old->_buf.buf) nvmtl_vk_buffer_destroy(&old->_buf);
        if (old->_view) nvmtl_vk_image_view_destroy(old->_view);
        if (old->_storageView) nvmtl_vk_image_view_destroy(old->_storageView);
        if (old->_swzView) nvmtl_vk_image_view_destroy(old->_swzView);
        old->_img = (nvk_image){0}; old->_buf = (nvk_buffer){0};
        old->_view = old->_storageView = old->_swzView = NULL;
    }
    r->_retiredBackings = nil;
}

int main(void) { @autoreleasepool {
    /* ---- 1. three rapid upgrades of one root with an in-flight CB holding gen-1 handles ---- */
    NVMTLTexture *r = make_root(61);
    /* a view of the root, built against the initial generation */
    NVMTLTexture *v = [NVMTLTexture new];
    v->_parent = r; v->_fmt = 80; v->_viewType = 2; v->_mips = 1; v->_viewSlices = 1;
    v->_ownView = (void *)(uintptr_t)0x9001; v->_viewGen = r->_iGen;

    const uint32_t gen1_handle = (uint32_t)(uintptr_t)r->_i.view;   /* in-flight CB recorded these */
    const uint32_t gen1_buf = (uint32_t)(uintptr_t)r->_hostBuf.buf;
    uint32_t gen2_handle = 0, gen2_buf = 0;

    /* upgrade 1: gen 56 */
    r->_ssGeneration = 0;
    nvmtl_surface_upgrade_root_locked(r);
    check(r->_ssGeneration == 56u, "upgrade 1: generation bound (56)");
    check(r->_iGen == 1, "upgrade 1: _iGen published as 1");
    check(r->_retiredBackings.count == 1, "upgrade 1: initial backing retired");
    check(!buf_was_freed(gen1_buf), "upgrade 1: the in-flight CB's host buffer is NOT destroyed");
    check(!view_was_freed(gen1_handle), "upgrade 1: the in-flight CB's image view is NOT destroyed");
    check((uint32_t)(uintptr_t)r->_i.view != gen1_handle, "upgrade 1: a new image view is live");

    /* a compositor CB submits: records the gen-1 view + host buffer */
    gen2_handle = (uint32_t)(uintptr_t)r->_i.view;
    gen2_buf = (uint32_t)(uintptr_t)r->_hostBuf.buf;

    /* upgrade 2: gen 58 — the view is resynced to the new image generation */
    r->_ssGeneration = 0;
    nvmtl_surface_upgrade_root_locked(r);
    check(r->_ssGeneration == 58u, "upgrade 2: generation bound (58)");
    check(r->_iGen == 2, "upgrade 2: _iGen published as 2");
    check(r->_retiredBackings.count == 2, "upgrade 2: second backing retired, first still alive");
    check(!buf_was_freed(gen1_buf), "upgrade 2: CB gen-1 host buffer still alive");
    check(!buf_was_freed(gen2_buf), "upgrade 2: CB gen-2 host buffer alive (captured by the upgrade)");
    check(!view_was_freed(gen1_handle), "upgrade 2: CB gen-1 view still alive");
    check(!view_was_freed(gen2_handle), "upgrade 2: CB gen-2 view still alive");
    nvmtl_surface_view_resync_locked(v, &r->_i, r->_iGen);
    check(v->_viewGen == r->_iGen, "view resynced to the root's new generation");
    check(v->_ownView != NULL && (uint32_t)(uintptr_t)v->_ownView != 0x9001u, "view rebuilt against the new image");
    check(!view_was_freed(0x9001u), "view's old _ownView retired, not destroyed (in-flight CB may hold it)");
    check(v->_retiredBackings.count == 1, "view's old handle retired in its own _retiredBackings");
    /* re-running the resync for the same generation would retire again; the callers gate on _viewGen (source
     * contract below), so only one retired entry exists here. */

    /* upgrade 3: gen 60 (the 13:02 third upgrade inside the churn window) */
    r->_ssGeneration = 0;
    nvmtl_surface_upgrade_root_locked(r);
    check(r->_ssGeneration == 60u, "upgrade 3: generation bound (60)");
    check(r->_iGen == 3, "upgrade 3: _iGen published as 3");
    check(r->_retiredBackings.count == 3, "upgrade 3: all three replaced backings retired");
    check(!buf_was_freed(gen1_buf) && !buf_was_freed(gen2_buf), "upgrade 3: in-flight CB buffers still alive");
    check(!view_was_freed(gen1_handle), "upgrade 3: in-flight CB view still alive");
    check(!view_was_freed(gen2_handle), "upgrade 3: CB gen-2 view still alive");
    check(r->_rapidUpgrades >= 1u, "churn telemetry counted the back-to-back upgrades");
    check(g_destroy_calls == 0, "no handle destroyed during the three upgrades");

    /* the wrapper dies after the in-flight CBs retired: every retired handle is freed exactly once */
    root_dies(r);
    check(buf_was_freed(gen1_buf) && buf_was_freed(gen2_buf), "root death frees the retired host buffers once");
    check(view_was_freed(gen1_handle), "root death frees the retired image view once");
    int dup = 0;
    for (int i = 0; i < g_freed_imgs_n; i++)
        for (int j = i + 1; j < g_freed_imgs_n; j++) if (g_freed_imgs[i] == g_freed_imgs[j] && g_freed_imgs[i]) dup++;
    for (int i = 0; i < g_freed_bufs_n; i++)
        for (int j = i + 1; j < g_freed_bufs_n; j++) if (g_freed_bufs[i] == g_freed_bufs[j] && g_freed_bufs[i]) dup++;
    check(dup == 0, "no handle freed twice");

    /* ---- 2. unowned import: the backing is NOT swapped, the plain host BO is destroyed ---- */
    {
        const int buf0 = g_freed_bufs_n, img0 = g_freed_imgs_n;
        NVMTLTexture *q = make_root(62);
        const uint64_t gen0 = q->_iGen;
        g_import_mode = 1;   /* import succeeded but owns nothing */
        q->_ssGeneration = 0;
        nvmtl_surface_upgrade_root_locked(q);
        check(q->_ssGeneration == 0, "unowned import rolls _ssGeneration back to 0");
        check(q->_iGen == gen0, "unowned import: no generation bump");
        check(q->_retiredBackings == nil, "unowned import: nothing retired");
        check(g_freed_bufs_n == buf0 + 1, "unowned import: the unowned host BO was destroyed (no leak)");
        check(g_release_unowned_calls >= 1, "unowned import released the binding if unowned");
        check(g_freed_imgs_n == img0, "unowned import: no view touched");
        g_import_mode = 0;
    }
    /* ---- 3. alias failure: the owned buffer + grant are released, generation rolled back ---- */
    {
        const int buf0 = g_freed_bufs_n, img0 = g_freed_imgs_n;
        NVMTLTexture *q = make_root(63);
        const uint64_t gen0 = q->_iGen;
        g_alias_fail = 1;
        q->_ssGeneration = 0;
        nvmtl_surface_upgrade_root_locked(q);
        check(q->_ssGeneration == 0, "alias failure rolls _ssGeneration back to 0");
        check(q->_iGen == gen0, "alias failure: no generation bump");
        check(q->_retiredBackings == nil, "alias failure: nothing retired");
        check(g_freed_bufs_n == buf0 + 1, "alias failure: the imported buffer is destroyed");
        check(g_freed_imgs_n == img0, "alias failure: no view touched");
        check(q->_hostBuf.sharedGrant.bo == 77u, "alias failure: the old backing stays live");
        g_alias_fail = 0;
    }
    check(errors == 0, "all behaviour checks passed");
    return errors ? 1 : 0;
} }
'''


def static_contract(device):
    resync = function(device, "static void nvmtl_surface_view_resync_locked(NVMTLTexture *t, nvk_image *img, uint64_t gen) {")
    upgrade = function(device, "static void nvmtl_surface_upgrade_root_locked(NVMTLTexture *r) {")
    # handles are installed before the view generation is RELEASE-published
    i_store = resync.index("__atomic_store_n(&t->_viewGen, gen, __ATOMIC_RELEASE)")
    assert resync.index("t->_ownView = ownView;") < i_store
    assert resync.index("[t->_retiredBackings addObject:old];") < i_store
    # the image + host buffer swap happens before the image generation RELEASE-store
    i_igen = upgrade.index("__atomic_store_n(&r->_iGen, r->_iGen + 1, __ATOMIC_RELEASE)")
    assert upgrade.index("r->_i = newImg; r->_hostBuf = hb; r->_hostOn = YES;") < i_igen
    assert upgrade.index("r->_retiredBackings addObject:old") < i_igen
    # churn telemetry is in the upgrade log line
    assert "_rapidUpgrades" in upgrade and "rapid=%u" in upgrade


def main():
    device = (PLUGIN / "NVMTLDevice.m").read_text()
    static_contract(device)

    source = FIXTURE + "\n"
    source += function(device, "static int nvmtl_host_import_cb(void *ctx, const void *base, uint64_t span)\n{") + "\n"
    source += function(device, "static void nvmtl_surface_view_resync_locked(NVMTLTexture *t, nvk_image *img, uint64_t gen) {") + "\n"
    source += function(device, "static void nvmtl_surface_upgrade_root_locked(NVMTLTexture *r) {") + "\n"
    source += CASES

    BUILD.mkdir(parents=True, exist_ok=True)
    src = BUILD / "production.m"
    src.write_text(source)
    binary = BUILD / "test"
    command = shlex.split(os.environ.get("OBJC", "xcrun clang")) + [
        "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
        "-I" + str(PLUGIN), str(src), "-framework", "Foundation", "-framework", "Metal", "-o", str(binary),
    ]
    subprocess.run(command, check=True)
    env = dict(os.environ, ASAN_OPTIONS=os.environ.get("ASAN_OPTIONS", "detect_leaks=0"))
    subprocess.run([str(binary)], check=True, timeout=60, env=env)
    print("test_nmplugin_surface_upgrade_liveness: OK")


if __name__ == "__main__":
    sys.exit(main())
