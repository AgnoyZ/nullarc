#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Offline ASan/UBSan regression for Wave 11 W11-NM1 surf-share lifecycle in NVMTLDevice.m & NVMTLObjects.m.

Extracts the real production functions from src/nmplugin/NVMTLDevice.m and src/nmplugin/NVMTLObjects.m and
compiles them with -fsanitize=address,undefined -fno-sanitize-recover=all against minimal Objective-C /
IOSurface / 64-entry SurfaceShare doubles. Strictly CPU-only and offline: no GPU, Metal, Vulkan or IOKit
object is created.

Pinned behaviour:
  1. Static contracts on NVMTLObjects.m / NVMTLDevice.m wiring (conf-default notification, _usage set before
     nvmtl_surface_image_create, nvmtl_surf_dirty / G1 / G2 / present / bus promotion, dealloc guard).
  2. Read-only sampled IOSurfaces (MTLTextureUsageShaderRead / ShaderRead|PixelFormatView) keep 100% zero-copy
     Host BO (_hostOn == YES) with 0 selector-23 bind calls and 0 global SurfaceShare slots consumed across 100
     distinct surfaces (including through nvmtl_surface_ensure_shared).
  3. On-demand promotion via nvmtl_surf_dirty, G1/G2/present _ssWantShare, and W9-WS writable descriptor-variant
     aliases exports cleanly once; a normal newTextureViewWithPixelFormat view (_ownDesc == NO, _usage == 0)
     does NOT spuriously promote a read-only root.
  4. Unowned/failed host import, VRAM direct grant, and failed upgrade (owns == 0) clean up unclaimed bindings
     AND temporary plain Host BOs with 0 leaks and 0 double-releases.
  5. Burst churn of 160 writable surfaces within the 500 ms keep grace window (alongside 4 active swapchain
     surfaces) reclaims dead shared-grant entries via nvmtl_surface_keep_reclaim_dead_shared with 0 NoResources
     refusals against a strict 64-entry table while keeping active surfaces pinned.
  6. W9-WS shared root backing refcounting regression: 1 root + 4 descriptor-variant aliases + epoch upgrade
     (_retiredBackings) + mixed-order release + root dealloc -> 1 export per epoch, 0 UAF, 0 leaks, 0 double
     releases.
"""
import os
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/tests/surfshare_lifecycle"


def function(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def static_contracts(device, objects):
    conf = function(objects, "__attribute__((constructor)) static void nvmtl_conf_knobs(void)")
    assert 'if (!strcmp(key, "NVMTL_PHX_SURFSHARE")) nvmtl_surf_share_note_conf_default(1);' in conf, \
        "nvmtl_conf_knobs must mark global conf-loaded NVMTL_PHX_SURFSHARE"

    make_root = function(device, "static NVMTLTexture *nvmtl_surface_make_root(")
    assert make_root.index("t->_usage = d.usage;") < make_root.index("nvmtl_surface_image_create("), \
        "t->_usage must be populated before nvmtl_surface_image_create inspects usage eligibility"

    new_surf = function(device, "- (id<MTLTexture>)nvmtlNewSurfaceTexture:")
    assert "nvmtl_surface_keep_reclaim_dead_shared(self);" in new_surf, \
        "cold miss path must proactively reclaim dead shared-grant keep entries before binding"
    assert new_surf.index("nvmtl_surface_keep_reclaim_dead_shared(self);") < new_surf.index(
        "nvmtl_surface_make_root(self,"), "reclaim must run outside @synchronized(self) before make_root"

    dirty = function(objects, "static void nvmtl_surf_dirty(NVMTLCommandBuffer *cb, NVMTLTexture *t)")
    assert "r->_ssWantShare = YES;" in dirty, "nvmtl_surf_dirty must promote the root for on-demand sharing"
    assert dirty.index("r->_ssWantShare = YES;") < dirty.index("nvmtl_surface_ensure_shared(t);"), \
        "nvmtl_surf_dirty must set _ssWantShare before nvmtl_surface_ensure_shared"

    # Every G1/G2/present/bus IOSurface capture site must promote _ssWantShare and ensure_shared before
    # prepare_import or cookie lookup so lazily-skipped read-only inputs bind on demand.
    assert objects.count("nvmtl_vk_native_iosurface_prepare_import(") == 5, \
        "unexpected number of nvmtl_vk_native_iosurface_prepare_import sites; audit promotion coverage"
    for needle in ("c0Root->_ssWantShare = YES;", "g2rt->_ssWantShare = YES;", "fRoot->_ssWantShare = YES;",
                   "root->_ssWantShare = YES;"):
        assert needle in objects, f"missing on-demand promotion {needle} in NVMTLObjects.m"

    tex_dealloc_at = objects.index("@implementation NVMTLTexture")
    dealloc = function(objects[tex_dealloc_at:], "- (void)dealloc {")
    assert "nvmtl_surf_share_release_if_unowned(" in dealloc, \
        "NVMTLTexture -dealloc must guard against any lingering unowned binding"

    retired_at = objects.index("@implementation NVMTLRetiredBacking")
    retired_dealloc = function(objects[retired_at:], "- (void)dealloc {")
    assert "_storageView" in retired_dealloc, "NVMTLRetiredBacking -dealloc must destroy _storageView"


HARNESS_HEAD = r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <limits.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "phx_surf_span.h"
#include "nvmtl_surf_share.h"
#include "nvmtl_srgb_storage_compat.h"
#include "nvmtl_surface_keep.h"
#include "nvmtl_ws_hotpath.h"

typedef struct nvmtl_surface_keep_limits { uint64_t max_entries; uint64_t max_bytes; } nvmtl_surface_keep_limits;

/* ---- IOSurface doubles with explicit retain count to model external vs dead owners ---- */
struct __IOSurface {
    uint32_t sid, pixfmt, w, h, seed;
    size_t row, alloc;
    void *base;
    int refcount;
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

/* Override CFGetRetainCount / CFRetain / CFRelease ONLY for our local struct __IOSurface pointers via
 * macros in the extracted functions (safe: nothing in the extracted code passes real CF objects to these). */
static CFIndex test_surf_retain_count(IOSurfaceRef s) { return s ? (CFIndex)s->refcount : 0; }
static IOSurfaceRef test_surf_retain(IOSurfaceRef s) { if (s) s->refcount++; return s; }
static void test_surf_release(IOSurfaceRef s) { if (s && s->refcount > 0) s->refcount--; }
#define CFGetRetainCount(x) test_surf_retain_count((IOSurfaceRef)(x))
#define CFRetain(x) test_surf_retain((IOSurfaceRef)(x))
#define CFRelease(x) test_surf_release((IOSurfaceRef)(x))

/* ---- Strict 64-entry SurfaceShare mock mirroring phx::mm::kShareMaxEntries = 64 ---- */
#define MOCK_SHARE_CAP 64u
typedef struct {
    uint32_t sid;
    uint32_t bo;
    uint64_t epoch;
    unsigned refs;
} mock_ss_slot;

static mock_ss_slot g_slots[MOCK_SHARE_CAP];
static uint32_t g_next_bo = 1000u;
static uint64_t g_epoch = 1ull;
static uint64_t g_bind_gen = 1ull;
static int g_share_on = 1;
static int g_import_mode = 0;   /* 0=wrap(owns=1), 1=import_fail, 2=fallback(owns=0) */
static int g_vram_mode = 0;     /* 1=force host import fail so VRAM path runs */
static int g_bind_calls = 0;
static int g_no_resources_calls = 0;
static int g_release_calls = 0;
static int g_invalid_releases = 0;
static int g_host_import_cb_calls = 0;
static int g_buf_destroy_calls = 0;
static int g_img_destroy_calls = 0;
static int g_view_destroy_calls = 0;
static uint32_t g_vram_gen = 0;
static uint64_t g_surf_vram = 0, g_surf_private = 0;
static uint64_t g_now_ns = 1000000000ull;

static void reset_mock_world(void) {
    memset(g_slots, 0, sizeof g_slots);
    g_next_bo = 1000u;
    g_epoch = 1ull;
    g_bind_gen = 1ull;
    g_share_on = 1;
    g_import_mode = 0;
    g_vram_mode = 0;
    g_bind_calls = 0;
    g_no_resources_calls = 0;
    g_release_calls = 0;
    g_invalid_releases = 0;
    g_host_import_cb_calls = 0;
    g_buf_destroy_calls = 0;
    g_img_destroy_calls = 0;
    g_view_destroy_calls = 0;
    g_vram_gen = 0;
    g_now_ns = 1000000000ull;
}

static unsigned mock_live_slots(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < MOCK_SHARE_CAP; i++)
        if (g_slots[i].sid && g_slots[i].bo && g_slots[i].epoch == g_epoch) n++;
    return n;
}

static mock_ss_slot *mock_find_slot(uint32_t sid) {
    for (unsigned i = 0; i < MOCK_SHARE_CAP; i++)
        if (g_slots[i].sid == sid && g_slots[i].bo && g_slots[i].epoch == g_epoch) return &g_slots[i];
    return NULL;
}

uint64_t nvmtl_ss_epoch(void) { return g_epoch; }
int nvmtl_surf_share_on(void) { return g_share_on; }
uint64_t nvmtl_surf_share_bindings_gen(void) { return __atomic_load_n(&g_bind_gen, __ATOMIC_ACQUIRE); }
unsigned nvmtl_surf_share_live_count(void) { return mock_live_slots(); }
uint32_t nvmtl_surf_share_fourcc(uint32_t f) { return f == 0x42475241u ? 1u : 0u; }

int nvmtl_surf_share_bind(uint32_t surfaceID, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                          uint32_t pitch, uint64_t length)
{
    (void)plane; (void)format; (void)width; (void)height; (void)pitch; (void)length;
    if (!g_share_on || !surfaceID) return -1;
    g_bind_calls++;
    if (mock_find_slot(surfaceID)) return 0;
    mock_ss_slot *free_slot = NULL;
    for (unsigned i = 0; i < MOCK_SHARE_CAP; i++) {
        if (!g_slots[i].sid || g_slots[i].epoch != g_epoch) { free_slot = &g_slots[i]; break; }
    }
    if (!free_slot) {
        g_no_resources_calls++;
        return -1;
    }
    free_slot->sid = surfaceID;
    free_slot->bo = ++g_next_bo;
    free_slot->epoch = g_epoch;
    free_slot->refs = 0;
    __atomic_fetch_add(&g_bind_gen, 1u, __ATOMIC_RELEASE);
    return 0;
}

int nvmtl_surf_share_grant(uint32_t surfaceID, nvmtl_ss_grant *out)
{
    if (out) memset(out, 0, sizeof *out);
    mock_ss_slot *s = mock_find_slot(surfaceID);
    if (!s || !out) return -1;
    out->bo = s->bo; out->surfaceID = s->sid; out->connection = 1; out->epoch = s->epoch;
    return 0;
}

int nvmtl_surf_share_acquire_direct_grant(uint32_t surfaceID, nvmtl_ss_grant *out)
{
    if (out) memset(out, 0, sizeof *out);
    mock_ss_slot *s = mock_find_slot(surfaceID);
    if (!s || !out) return -1;
    s->refs++;
    out->bo = s->bo; out->surfaceID = s->sid; out->connection = 1; out->epoch = s->epoch;
    return 0;
}

int nvmtl_surf_share_release_if_unowned(uint32_t surfaceID)
{
    mock_ss_slot *s = mock_find_slot(surfaceID);
    if (!s || s->refs > 0) return -1;
    *s = (mock_ss_slot){0};
    g_release_calls++;
    __atomic_fetch_add(&g_bind_gen, 1u, __ATOMIC_RELEASE);
    return 0;
}

int nvmtl_surf_share_retire_grant(const nvmtl_ss_grant *grant)
{
    if (!grant || !grant->bo) return -1;
    if (grant->epoch != g_epoch) return -1;
    for (unsigned i = 0; i < MOCK_SHARE_CAP; i++) {
        mock_ss_slot *s = &g_slots[i];
        if (s->sid == grant->surfaceID && s->bo == grant->bo && s->epoch == grant->epoch) {
            if (s->refs > 1) { s->refs--; return 0; }
            *s = (mock_ss_slot){0};
            g_release_calls++;
            __atomic_fetch_add(&g_bind_gen, 1u, __ATOMIC_RELEASE);
            return 0;
        }
    }
    g_invalid_releases++;
    return -1;
}

/* ---- Vulkan & plugin seams ---- */
typedef struct { void *buf; void *mem; void *map; size_t size; size_t alloc; int placed; void *pool; size_t poff; int imported; int bar1; size_t moff; int sparse, sysmem; int htype; nvmtl_ss_grant sharedGrant; } nvk_buffer;
typedef struct { void *img; void *mem; void *view; void *storage_view; uint32_t w, h; size_t alloc; uint32_t layout; uint32_t mips; uint32_t fmt, bpp; uint32_t storage, mtl_type, layers; int placed; uint32_t bw, bh; uint32_t samples; uint32_t sysmem; uint32_t vkflags, usage; uint32_t vpair; uint64_t up_token; } nvk_image;

int nvmtl_vk_vendor(void) { return 0x1002; }
size_t nvmtl_vk_host_import_align(void) { return 16384; }
int nvmtl_vk_surface_share_on(void) { return g_vram_mode; }
int nvmtl_vk_format_is_storage(uint32_t vkf) { (void)vkf; return 1; }
int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out)
{
    (void)ptr;
    g_host_import_cb_calls++;
    memset(out, 0, sizeof *out);
    if (g_vram_mode || g_import_mode == 1) return -1;
    out->buf = (void *)0x1100; out->size = size;
    return 0;
}
int nvmtl_vk_surface_vram(uint32_t sid, uint32_t plane, size_t sz, nvk_buffer *out)
{
    (void)sid; (void)plane;
    memset(out, 0, sizeof *out);
    if (!g_vram_mode) return -1;
    out->buf = (void *)0x1200; out->size = sz;
    return 0;
}
int nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage,
                                       int render, const nvk_buffer *b, size_t offset, size_t row_pitch,
                                       nvk_image *out)
{
    (void)a8; (void)render; (void)b; (void)offset; (void)row_pitch;
    memset(out, 0, sizeof *out);
    out->img = (void *)0x2100; out->view = (void *)0x2200;
    out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = bpp;
    out->storage = (uint32_t)storage; out->mtl_type = 2; out->layers = 1; out->mips = 1;
    return 0;
}
int nvmtl_vk_image_create_typed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips,
                                int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    (void)a8;
    memset(out, 0, sizeof *out);
    out->img = (void *)0x2300; out->view = (void *)0x2400;
    out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = bpp;
    out->storage = (uint32_t)storage; out->mtl_type = mtl_type; out->layers = layers; out->mips = mips;
    return 0;
}
int nvmtl_vk_image_view_create_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t bl, uint32_t lc,
                                     uint32_t bs, uint32_t lyc, uint32_t vt, void **out_view)
{
    (void)img; (void)vkfmt; (void)a8; (void)bl; (void)lc; (void)bs; (void)lyc; (void)vt;
    *out_view = (void *)0x3100;
    return 0;
}
int nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t bl, uint32_t lc,
                                         uint32_t bs, uint32_t lyc, uint32_t vt, const uint8_t *swz, void **out_view)
{
    (void)img; (void)vkfmt; (void)a8; (void)bl; (void)lc; (void)bs; (void)lyc; (void)vt; (void)swz;
    *out_view = (void *)0x3200;
    return 0;
}
void nvmtl_vk_image_view_destroy(void *v) { if (v) g_view_destroy_calls++; }
void nvmtl_vk_image_destroy(nvk_image *i) { if (i && i->img) g_img_destroy_calls++; if (i) memset(i, 0, sizeof *i); }
void nvmtl_vk_buffer_destroy(nvk_buffer *b)
{
    if (!b) return;
    if (b->buf) g_buf_destroy_calls++;
    if (b->sharedGrant.bo) (void)nvmtl_surf_share_retire_grant(&b->sharedGrant);
    memset(b, 0, sizeof *b);
}
int nvmtl_pixfmt_public(uint32_t f, uint32_t *vk, uint32_t *bpp, int *a8)
{
    (void)f;
    if (vk) *vk = 44u;
    if (bpp) *bpp = 4u;
    if (a8) *a8 = 0;
    return 0;
}

int nvmtl_surf_share_import_host(uint32_t surfaceID, const void *base, uint64_t span,
                                 nvmtl_ss_host_import_fn import, void *ctx,
                                 nvmtl_ss_grant *grantOut, int *ownedOut)
{
    if (grantOut) memset(grantOut, 0, sizeof *grantOut);
    if (ownedOut) *ownedOut = 0;
    if (!import) return -1;
    int rc = import(ctx, base, span);
    if (rc != 0) return rc;
    mock_ss_slot *s = mock_find_slot(surfaceID);
    if (s && g_import_mode == 0) {
        s->refs++;
        if (grantOut) { grantOut->bo = s->bo; grantOut->surfaceID = s->sid; grantOut->connection = 1; grantOut->epoch = s->epoch; }
        if (ownedOut) *ownedOut = 1;
    } else if (s && grantOut) {
        grantOut->bo = s->bo; grantOut->surfaceID = s->sid; grantOut->connection = 1; grantOut->epoch = s->epoch;
    }
    return 0;
}

static uint32_t nvmtl_vram_tag_bump(IOSurfaceRef s, NSUInteger p, uint32_t seed) { (void)s; (void)p; (void)seed; return ++g_vram_gen; }
static int nvmtl_vram_tag_current(IOSurfaceRef s, NSUInteger p, uint32_t seed) { (void)s; (void)p; (void)seed; return 0; }
static uint64_t nvmtl_surface_keep_now(void) { return g_now_ns; }
static uint64_t nvmtl_surface_keep_grace(void) { return 500000000ull; }
static void nvlog(const char *fmt, ...) { (void)fmt; }

static char nvmtl_surface_cache_key, nvmtl_surface_keep_key;

@interface NVMTLRetiredBacking : NSObject { @public nvk_image _img; nvk_buffer _buf; void *_view; void *_swzView; void *_storageView; } @end
@implementation NVMTLRetiredBacking
- (void)dealloc {
    if (_view) nvmtl_vk_image_view_destroy(_view);
    if (_storageView) nvmtl_vk_image_view_destroy(_storageView);
    if (_swzView) nvmtl_vk_image_view_destroy(_swzView);
    if (_img.img) nvmtl_vk_image_destroy(&_img);
    if (_buf.buf) nvmtl_vk_buffer_destroy(&_buf);
}
@end

static _Atomic int g_alive;
@interface NVMTLTexture : NSObject {
@public
    uint32_t _ssGeneration;
    uint64_t _ssBindEpoch;
    uint64_t _ssAttemptEpoch;
    uint64_t _ssGrantGen;
    BOOL _ssWantShare;
    BOOL _ownDesc, _fbo, _drawable, _vramOn, _hostOn, _hostCopy, _bufCopy, _surfOwned, _surfSynced, _hasSwz;
    size_t _hostRow;
    NSUInteger _usage, _ropt;
    uint64_t _iGen, _viewGen;
    uint64_t _surfKeepStamp, _surfKeepUsed, _surfKeepBytes, _retiredBytes;
    uint64_t _lastUpgradeNs;
    uint32_t _rapidUpgrades;
    uint32_t _plane, _surfSeed, _surfGen, _stex, _fmt, _mips, _baseLevel, _baseSlice, _viewType, _viewSlices;
    int _nviews;
    IOSurfaceRef _surf;
    id _q;
    nvk_image _i;
    nvk_buffer _hostBuf, _vramBuf;
    void *_ownView, *_ownStorageView, *_swzView, *_sampledDepthView;
    NSMutableArray *_retiredBackings;
    id _surfCacheDev;
    NSMapTable *_surfCache;
    NSString *_surfKey;
    MTLTextureSwizzleChannels _swz;
    NVMTLTexture *_parent, *_viewParent;
}
- (NVMTLTexture *)newTextureViewWithPixelFormat:(MTLPixelFormat)f;
@end
@implementation NVMTLTexture
- (instancetype)init { if ((self = [super init])) atomic_fetch_add(&g_alive, 1); return self; }
- (NVMTLTexture *)newTextureViewWithPixelFormat:(MTLPixelFormat)f {
    NVMTLTexture *v = [NVMTLTexture new];
    v->_parent = self; v->_viewParent = self; v->_fmt = (uint32_t)f; v->_surf = _surf; v->_plane = _plane;
    v->_mips = 1; v->_viewType = 2; v->_viewSlices = 1; v->_ownView = (void *)0x9100; v->_viewGen = _iGen;
    v->_vramOn = _vramOn;
    return v;
}
- (void)dealloc {
    if (_ownView) nvmtl_vk_image_view_destroy(_ownView);
    if (_ownStorageView) nvmtl_vk_image_view_destroy(_ownStorageView);
    if (_swzView) nvmtl_vk_image_view_destroy(_swzView);
    if (!_parent) nvmtl_vk_image_destroy(&_i);
    if (!_parent && _vramOn) { nvmtl_vk_buffer_destroy(&_vramBuf); _vramOn = NO; }
    if (!_parent && (_hostOn || _hostCopy)) { nvmtl_vk_buffer_destroy(&_hostBuf); _hostOn = _hostCopy = NO; }
    if (_retiredBackings) {
        for (NVMTLRetiredBacking *old in _retiredBackings) {
            if (old->_img.img) nvmtl_vk_image_destroy(&old->_img);
            if (old->_buf.buf) nvmtl_vk_buffer_destroy(&old->_buf);
            if (old->_view) nvmtl_vk_image_view_destroy(old->_view);
            if (old->_storageView) nvmtl_vk_image_view_destroy(old->_storageView);
            if (old->_swzView) nvmtl_vk_image_view_destroy(old->_swzView);
        }
        _retiredBackings = nil;
    }
    if (!_parent && _surf && _ssGeneration) {
        (void)nvmtl_surf_share_release_if_unowned((uint32_t)IOSurfaceGetID(_surf));
    }
    if (_surfOwned && _surf) CFRelease(_surf);
    atomic_fetch_sub(&g_alive, 1);
}
@end

@interface NVMTLCommandBuffer : NSObject { @public NSMutableSet *_surfDirty; } @end
@implementation NVMTLCommandBuffer @end

void nvmtl_texture_desc_swizzle(NVMTLTexture *t, MTLTextureDescriptor *d) { (void)t; (void)d; }
static void nvmtl_ss_mark_generation(NVMTLTexture *t) { (void)t; }
void nvmtl_surface_ensure_shared(NVMTLTexture *t);
'''

HARNESS_CASES = r'''
static int g_errors = 0;
static void check(int ok, const char *msg) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", msg); g_errors++; }
}

static struct __IOSurface make_surf(uint32_t sid) {
    struct __IOSurface s;
    memset(&s, 0, sizeof s);
    s.sid = sid;
    s.pixfmt = 0x42475241u; /* 'BGRA' */
    s.w = 640; s.h = 360;
    s.row = 640 * 4;
    s.alloc = (size_t)(((s.row * s.h) + 16383u) & ~16383u);
    s.base = (void *)0x40000;
    s.seed = 1;
    s.refcount = 1;
    return s;
}

static NVMTLTexture *make_root_tex(struct __IOSurface *sf, NSUInteger usage, BOOL fbo, BOOL drawable) {
    NVMTLTexture *t = [NVMTLTexture new];
    t->_usage = usage;
    t->_fbo = fbo;
    t->_drawable = drawable;
    int rc = nvmtl_surface_image_create(t, (IOSurfaceRef)sf, 0, sf->w, sf->h, 44u, 4u, 0, 0);
    check(rc == 0, "nvmtl_surface_image_create succeeded");
    t->_surf = (IOSurfaceRef)sf;
    CFRetain((IOSurfaceRef)sf);
    t->_surfOwned = YES;
    t->_fmt = (uint32_t)MTLPixelFormatBGRA8Unorm;
    return t;
}

int main(void) {
    /* 1. Read-only sampled IOSurfaces skip selector-23 export while keeping zero-copy Host BO. */
    {
        struct __IOSurface surfs[100];
        @autoreleasepool {
        reset_mock_world();
        NSMutableArray *roots = [NSMutableArray new];
        for (unsigned i = 0; i < 100; i++) {
            surfs[i] = make_surf(100u + i);
            NSUInteger u = (i % 2 == 0) ? MTLTextureUsageShaderRead
                                        : (MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
            NVMTLTexture *t = make_root_tex(&surfs[i], u, NO, NO);
            check(t->_hostOn == YES, "read-only surface keeps zero-copy Host BO");
            check(t->_ssGeneration == 0 && t->_hostBuf.sharedGrant.bo == 0, "read-only surface has no grant");
            nvmtl_surface_ensure_shared(t);   /* simulates nvsampleview / nvview */
            [roots addObject:t];
        }
        check(g_bind_calls == 0, "100 read-only surfaces made 0 selector-23 bind calls");
        check(mock_live_slots() == 0, "100 read-only surfaces consume 0 global SurfaceShare slots");
        check(g_no_resources_calls == 0, "0 NoResources refusals");

        /* Normal newTextureViewWithPixelFormat (_ownDesc == NO, _usage == 0) must NOT spuriously promote. */
        NVMTLTexture *roRoot = roots[0];
        NVMTLTexture *roView = [roRoot newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
        check(!roView->_ownDesc && roView->_usage == 0, "normal texture view starts with _ownDesc=NO, _usage=0");
        nvmtl_surface_ensure_shared(roView);
        check(g_bind_calls == 0 && mock_live_slots() == 0, "normal view of read-only root does not spuriously export");

        /* On-demand promotion via nvmtl_surf_dirty exports cleanly once. */
        NVMTLCommandBuffer *cb = [NVMTLCommandBuffer new];
        nvmtl_surf_dirty(cb, roRoot);
        check(roRoot->_ssWantShare == YES, "nvmtl_surf_dirty marks _ssWantShare");
        check(g_bind_calls == 1 && mock_live_slots() == 1 && roRoot->_ssGeneration != 0,
              "nvmtl_surf_dirty lazily upgrades and binds once");

        /* On-demand promotion via G2/present _ssWantShare flag exports cleanly once. */
        NVMTLTexture *g2Input = roots[1];
        g2Input->_ssWantShare = YES;
        nvmtl_surface_ensure_shared(g2Input);
        check(g_bind_calls == 2 && mock_live_slots() == 2 && g2Input->_ssGeneration != 0,
              "G2/present on-demand promotion exports read-only input once");

        /* On-demand promotion via W9-WS writable descriptor-variant alias exports root once. */
        NVMTLTexture *roForAlias = roots[2];
        MTLTextureDescriptor *wd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:640 height:360 mipmapped:NO];
        wd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        NVMTLTexture *wAlias = nvmtl_ws_make_surface_alias(roForAlias, wd, MTLPixelFormatBGRA8Unorm, 0, YES, NO, nil, nil, nil);
        check(wAlias != nil && roForAlias->_ssWantShare == YES && mock_live_slots() == 3,
              "writable W9-WS alias promotes read-only root on demand");

        roView = nil; wAlias = nil; cb = nil;
        [roots removeAllObjects];
        roots = nil;
        }
    }
    check(atomic_load(&g_alive) == 0, "case 1 textures deallocated");
    check(mock_live_slots() == 0 && g_invalid_releases == 0, "case 1 released all promoted slots cleanly");

    /* 2. Unowned / failed import, VRAM direct grant, and failed upgrade (owns == 0) clean up with 0 leaks. */
    {
        struct __IOSurface sf1 = make_surf(201u);
        struct __IOSurface sf2 = make_surf(202u);
        struct __IOSurface sf3 = make_surf(203u);
        struct __IOSurface sf4 = make_surf(204u);
        @autoreleasepool {
        reset_mock_world();
        /* (a) image_create host path with owns == 0: releases unclaimed slot, keeps zero-copy Host BO. */
        g_import_mode = 2;
        NVMTLTexture *t1 = make_root_tex(&sf1, MTLTextureUsageRenderTarget, YES, NO);
        check(t1->_hostOn == YES, "owns==0 host path still keeps zero-copy Host BO");
        check(t1->_ssGeneration == 0 && t1->_hostBuf.sharedGrant.bo == 0, "owns==0 cleared _ssGeneration");
        check(mock_live_slots() == 0 && g_release_calls == 1, "owns==0 immediately released unclaimed slot");

        /* (b) image_create host path with import failure: falls back to private image, releases unclaimed slot. */
        g_import_mode = 1;
        NVMTLTexture *t2 = make_root_tex(&sf2, MTLTextureUsageRenderTarget, YES, NO);
        check(t2->_hostOn == NO && t2->_ssGeneration == 0, "import_fail fell back to private image cleanly");
        check(mock_live_slots() == 0 && g_release_calls == 2, "import_fail immediately released unclaimed slot");

        /* (c) image_create VRAM path: acquires direct grant into _vramBuf.sharedGrant, releases on dealloc. */
        g_import_mode = 0;
        g_vram_mode = 1;
        int relBeforeDealloc = 0;
        @autoreleasepool {
            NVMTLTexture *t3 = make_root_tex(&sf3, MTLTextureUsageRenderTarget, YES, NO);
            check(t3->_vramOn == YES && t3->_vramBuf.sharedGrant.bo != 0 && mock_live_slots() == 1,
                  "VRAM path owns refcounted sharedGrant");
            relBeforeDealloc = g_release_calls;
            t3 = nil;
        }
        check(mock_live_slots() == 0 && g_release_calls == relBeforeDealloc + 1 && g_invalid_releases == 0,
              "VRAM root dealloc retired sharedGrant cleanly once");

        /* (d) upgrade_root_locked with owns == 0: destroys temporary plain Host BO AND releases unclaimed slot. */
        g_vram_mode = 0;
        g_share_on = 0;
        NVMTLTexture *t4 = make_root_tex(&sf4, MTLTextureUsageRenderTarget, YES, NO);
        check(t4->_hostOn == YES && t4->_ssGeneration == 0, "pre-grant root created while gate off");
        g_share_on = 1;
        g_import_mode = 2; /* owns == 0 */
        int bufDestBefore = g_buf_destroy_calls;
        int relBefore = g_release_calls;
        nvmtl_surface_ensure_shared(t4);
        check(t4->_ssGeneration == 0, "owns==0 upgrade rolled back _ssGeneration");
        check(g_buf_destroy_calls == bufDestBefore + 1, "owns==0 upgrade destroyed unused plain Host BO (no leak)");
        check(g_release_calls == relBefore + 1 && mock_live_slots() == 0,
              "owns==0 upgrade released unclaimed SurfaceShare slot");
        t1 = nil; t2 = nil; t4 = nil;
        }
    }
    check(atomic_load(&g_alive) == 0 && mock_live_slots() == 0 && g_invalid_releases == 0,
          "case 2 deallocated cleanly with 0 leaks and 0 double-releases");

    /* 3. Burst churn of 160 writable surfaces within 500 ms keep grace under a strict 64-entry cap. */
    {
        struct __IOSurface activeSurfs[4];
        struct __IOSurface churnSurfs[160];
        @autoreleasepool {
        reset_mock_world();
        id dev = [NSObject new];
        NSMutableArray *activeKeepers = [NSMutableArray new];
        /* 4 long-lived active display swapchain surfaces (refcount == 2 -> external owner alive). */
        for (unsigned i = 0; i < 4; i++) {
            activeSurfs[i] = make_surf(300u + i);
            NVMTLTexture *t = make_root_tex(&activeSurfs[i], MTLTextureUsageRenderTarget, YES, YES);
            /* External owner holds a ref (refcount becomes 2 alongside root's _surfOwned). */
            check(activeSurfs[i].refcount == 2, "active swapchain has external owner refcount==2");
            nvmtl_surface_keep(dev, [NSString stringWithFormat:@"ws-%u", i], t);
            [activeKeepers addObject:t];
        }
        check(mock_live_slots() == 4, "4 active swapchains bound");

        /* Burst-churn 160 short-lived writable IOSurfaces at t = 0 ms (well inside 500 ms grace!). */
        for (unsigned i = 0; i < 160; i++) {
            churnSurfs[i] = make_surf(400u + i);
            /* Proactive reclaim runs on cold miss before nvmtl_surface_make_root! */
            nvmtl_surface_keep_reclaim_dead_shared(dev);
            @autoreleasepool {
                NVMTLTexture *t = make_root_tex(&churnSurfs[i], MTLTextureUsageRenderTarget, YES, NO);
                check(t->_hostBuf.sharedGrant.bo != 0, "churn surface obtained live SurfaceShare grant");
                nvmtl_surface_keep(dev, [NSString stringWithFormat:@"churn-%u", i], t);
                /* Caller releases its external IOSurfaceRef (refcount drops from 2 to 1: only keep holds it). */
                CFRelease((IOSurfaceRef)&churnSurfs[i]);
                check(churnSurfs[i].refcount == 1, "dead churn surface has refcount==1");
            }
            check(mock_live_slots() <= MOCK_SHARE_CAP, "live SurfaceShare slots never exceed 64");
        }
        check(g_no_resources_calls == 0, "160-surface burst churn hit 0 NoResources refusals under 64-entry cap");
        /* Active swapchain surfaces must still be pinned and live! */
        NSMutableDictionary *keep = objc_getAssociatedObject(dev, &nvmtl_surface_keep_key);
        for (unsigned i = 0; i < 4; i++) {
            NVMTLTexture *a = keep[[NSString stringWithFormat:@"ws-%u", i]];
            check(a != nil && a->_hostBuf.sharedGrant.bo != 0, "active swapchain stayed pinned across churn");
        }
        [keep removeAllObjects];
        [activeKeepers removeAllObjects];
        dev = nil;
        }
    }
    check(atomic_load(&g_alive) == 0 && mock_live_slots() == 0 && g_invalid_releases == 0,
          "case 3 burst churn cleaned up with 0 leaks and 0 double-releases");

    /* 4. W9-WS shared root backing refcounting regression: 1 root + 4 aliases + epoch upgrade + mixed dealloc. */
    {
        struct __IOSurface sf = make_surf(900u);
        @autoreleasepool {
        reset_mock_world();
        id dev = [NSObject new];
        NSMapTable *cache = [NSMapTable strongToWeakObjectsMapTable];
        NSMutableDictionary *keep = [NSMutableDictionary new];
        objc_setAssociatedObject(dev, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(dev, &nvmtl_surface_keep_key, keep, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

        NVMTLTexture *root = nil, *a1 = nil, *a2 = nil, *a3 = nil, *a4 = nil;
        @autoreleasepool {
            root = make_root_tex(&sf, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, YES, NO);
            root->_surfCacheDev = dev; root->_surfCache = cache; root->_surfKey = @"900/0";
            [cache setObject:root forKey:@"900/0"];
            keep[@"900/0"] = root;
            check(g_bind_calls == 1 && mock_live_slots() == 1, "shared root exported exactly once in epoch 1");

            MTLTextureDescriptor *dRead = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                             width:640 height:360 mipmapped:NO];
            dRead.usage = MTLTextureUsageShaderRead;
            MTLTextureDescriptor *dWrite = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:640 height:360 mipmapped:NO];
            dWrite.usage = MTLTextureUsageRenderTarget;
            MTLTextureDescriptor *dSrgb = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                                             width:640 height:360 mipmapped:NO];
            dSrgb.usage = MTLTextureUsageShaderRead;

            a1 = nvmtl_ws_make_surface_alias(root, dRead, MTLPixelFormatBGRA8Unorm, 0, NO, NO, dev, cache, @"900/r");
            a2 = nvmtl_ws_make_surface_alias(root, dWrite, MTLPixelFormatBGRA8Unorm, 0, YES, NO, dev, cache, @"900/w");
            a3 = nvmtl_ws_make_surface_alias(root, dSrgb, MTLPixelFormatBGRA8Unorm_sRGB, 0, NO, NO, dev, cache, @"900/srgb");
            a4 = nvmtl_ws_make_surface_alias(root, dRead, MTLPixelFormatBGRA8Unorm, 0, NO, NO, dev, cache, @"900/r2");
            check(a1 && a2 && a3 && a4, "4 W9-WS descriptor-variant aliases created");
            check(g_bind_calls == 1 && mock_live_slots() == 1, "4 aliases share 1 export (0 extra exports)");

            /* Advance registration epoch -> alias triggers single in-place root upgrade, retiring old backing. */
            g_epoch = 2;
            nvmtl_surface_ensure_shared(a3);
            check(g_bind_calls == 2 && mock_live_slots() == 1, "epoch 2 re-exported root once");
            check(root->_retiredBackings.count == 1 && root->_iGen == 1 && a3->_viewGen == 1,
                  "epoch 2 retired old backing and resynced alias viewGen");
        }

        /* Drop keep + root strong ref while aliases still hold _parent: root must stay alive! */
        [keep removeAllObjects];
        root = nil;
        check(mock_live_slots() == 1, "root and its grant stay alive while W9-WS aliases hold _parent");
        a1 = nil; a3 = nil;
        check(mock_live_slots() == 1, "partial alias release keeps root and grant alive");
        a2 = nil; a4 = nil;
        check(mock_live_slots() == 0 && g_invalid_releases == 0,
              "dropping final alias deallocates shared root and retires grant exactly once");
        dev = nil;
        }
    }
    check(atomic_load(&g_alive) == 0, "case 4 W9-WS root and aliases all deallocated (0 leaks, 0 UAF)");

    if (g_errors) {
        fprintf(stderr, "surfshare lifecycle FAILED (%d error(s))\n", g_errors);
        return 1;
    }
    printf("test_nmplugin_surfshare_lifecycle: OK (all 4 production-extracted suites passed)\n");
    return 0;
}
'''


def main():
    device = (ROOT / "src/nmplugin/NVMTLDevice.m").read_text()
    objects = (ROOT / "src/nmplugin/NVMTLObjects.m").read_text()
    static_contracts(device, objects)

    source = HARNESS_HEAD + "\n"
    source += function(device, "static void nvmtl_surf_share_bind_surface(") + "\n"
    source += function(device, "static int nvmtl_host_import_cb(") + "\n"
    source += function(device, "static int nvmtl_surface_image_create(") + "\n"
    source += function(device, "static nvmtl_surface_keep_limits nvmtl_surface_keep_caps(") + "\n"
    source += "static _Atomic uint64_t g_surface_keep_evictions;\n"
    source += function(device, "static unsigned nvmtl_surface_keep_stats_ms(") + "\n"
    source += function(device, "static uint64_t nvmtl_surface_keep_total_bytes(") + "\n"
    source += function(device, "static void nvmtl_surface_keep_maybe_log(") + "\n"
    source += function(device, "static uint64_t nvmtl_surface_keep_size(") + "\n"
    source += function(device, "static CFIndex nvmtl_surface_keep_internal_refs(NSDictionary *keep, IOSurfaceRef surf)") + "\n"
    source += function(device, "static BOOL nvmtl_surface_keep_is_external(NSDictionary *keep, NVMTLTexture *b)") + "\n"
    source += "void nvmtl_mem_idle_arm_global(void) {}\n"
    source += function(device, "static void nvmtl_surface_keep(id dev, NSString *key, NVMTLTexture *t)") + "\n"
    source += function(device, "static void nvmtl_surface_keep_reclaim_dead_shared(id dev)") + "\n"
    source += function(device, "static void nvmtl_surface_view_resync_locked(") + "\n"
    source += function(device, "static void nvmtl_surface_upgrade_root_locked(") + "\n"
    source += function(device, "static int nvmtl_surface_grant_live(") + "\n"
    source += function(device, "void nvmtl_surface_ensure_shared(NVMTLTexture *t)") + "\n"
    source += function(device, "static inline NVMTLTexture *nvmtl_ws_make_surface_alias(") + "\n"
    source += function(objects, "static void nvmtl_surf_dirty(NVMTLCommandBuffer *cb, NVMTLTexture *t)") + "\n"
    source += HARNESS_CASES

    BUILD.mkdir(parents=True, exist_ok=True)
    generated = BUILD / "production.m"
    generated.write_text(source)
    binary = BUILD / "test"
    cmd = shlex.split(os.environ.get("OBJC", "clang")) + [
        "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-omit-frame-pointer",
        "-I" + str(ROOT / "src/nmplugin"), "-I" + str(ROOT / "src/uapi"),
        str(generated), str(ROOT / "src/nmplugin/nvmtl_ws_hotpath.c"),
        "-framework", "Foundation", "-framework", "Metal", "-o", str(binary),
    ]
    subprocess.run(cmd, check=True)
    env = dict(os.environ, ASAN_OPTIONS=os.environ.get("ASAN_OPTIONS", "detect_leaks=0"))
    subprocess.run([str(binary)], check=True, timeout=60, env=env)
    print("test_nmplugin_surfshare_lifecycle: OK")


if __name__ == "__main__":
    sys.exit(main())
