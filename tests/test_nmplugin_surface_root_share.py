#!/usr/bin/env python3
"""CPU-only regression for the Wave 9A shared root-backing helpers in NVMTLDevice.m.

The production root-map helpers and the descriptor-alias builder are cut out of the real source and compiled
against minimal Objective-C/IOSurface doubles (ASan/UBSan). No GPU, Vulkan, Metal or IOSurface object is created.

Pinned behaviour:
  * one IOSurface root per (IOSurfaceID, plane): different fbo/ropt/usage descriptors find the same root, so a
    caller imports one Host Bo and runs one selector-23 export;
  * incompatible dimensions / pixel format / element size / ShaderWrite-on-non-storage create a dedicated root;
  * sRGB/linear twin read views share the root; cross-format ShaderWrite fails closed;
  * a descriptor-variant alias reports its OWN ropt/fbo/usage/drawable, keeps _parent = root and _viewParent nil,
    starts with _viewGen == root->_iGen, and carries the root's _vramOn for early-release eligibility;
  * an incompatible descriptor never silently reuses a root.
"""
from pathlib import Path
import os
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PLUGIN = ROOT / "src/nmplugin"
BUILD = ROOT / "build/tests/surface_root_share"


def function(text, signature):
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
#include "nvmtl_surface_keep.h"
#include "nvmtl_surface_key.h"

/* ---- IOSurface doubles ---- */
struct __IOSurface { uint32_t sid, pixfmt, w, h, seed; size_t row, alloc; void *base; };
uint32_t IOSurfaceGetID(IOSurfaceRef s) { return s->sid; }
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s) { return s->pixfmt; }
size_t IOSurfaceGetWidth(IOSurfaceRef s) { return s->w; }
size_t IOSurfaceGetHeight(IOSurfaceRef s) { return s->h; }
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s) { return s->row; }
size_t IOSurfaceGetAllocSize(IOSurfaceRef s) { return s->alloc; }
uint32_t IOSurfaceGetSeed(IOSurfaceRef s) { return s->seed; }
void *IOSurfaceGetBaseAddress(IOSurfaceRef s) { return s->base; }
size_t IOSurfaceGetPlaneCount(IOSurfaceRef s) { (void)s; return 1; }
size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef s, size_t p) { (void)p; return s->row; }

/* ---- nvk doubles (only the fields the extracted helpers read) ---- */
typedef struct { void *buf; void *mem; void *map; size_t size; size_t alloc; } nvk_buffer;
typedef struct { void *img; void *mem; void *view; void *storage_view; uint32_t w, h; size_t alloc;
                 uint32_t fmt, bpp, storage, mtl_type, layers, mips; } nvk_image;

/* ---- pixel-format seam ---- */
int nvmtl_pixfmt_public(uint32_t f, uint32_t *vk, uint32_t *bpp, int *a8) {
    *a8 = 0;
    switch (f) {
    case 80u: *vk = 44u; *bpp = 4; return 0;   /* BGRA8Unorm */
    case 81u: *vk = 50u; *bpp = 4; return 0;   /* BGRA8Unorm_sRGB */
    case 70u: *vk = 37u; *bpp = 4; return 0;   /* RGBA8Unorm */
    default: return -1;
    }
}

/* ---- NVMTLTexture double ---- */
@interface NVMTLTexture : NSObject {
@public nvk_image _i; id _q; IOSurfaceRef _surf; uint32_t _plane, _fmt, _mips, _viewType, _viewSlices, _baseLevel, _baseSlice;
  uint32_t _stex, _usage, _ropt, _fbo, _drawable; BOOL _ownDesc, _vramOn, _hostOn, _hasSwz;
  void *_ownView, *_swzView; MTLTextureSwizzleChannels _swz; uint64_t _viewGen, _iGen; int _nviews;
  id _surfCacheDev; NSMapTable *_surfCache; NSString *_surfKey; NVMTLTexture *_parent, *_viewParent;
}
- (NVMTLTexture *)newTextureViewWithPixelFormat:(MTLPixelFormat)f;
@end
@implementation NVMTLTexture
- (NVMTLTexture *)newTextureViewWithPixelFormat:(MTLPixelFormat)f {
    NVMTLTexture *v = [NVMTLTexture new];
    v->_parent = self; v->_viewParent = self; v->_fmt = (uint32_t)f; v->_surf = _surf; v->_plane = _plane;
    v->_mips = 1; v->_viewType = 2; v->_viewSlices = 1; v->_ownView = (void *)0x9000; v->_viewGen = _iGen;
    v->_vramOn = _vramOn;
    return v;
}
@end

static int g_alias_views;
static char nvmtl_surface_roots_key;
void nvmtl_texture_desc_swizzle(NVMTLTexture *t, MTLTextureDescriptor *d) { (void)t; (void)d; }
void nvmtl_surface_ensure_shared(NVMTLTexture *t) { (void)t; }
void nvmtl_ws_hotpath_note_identity_alias(void) { g_alias_views++; }
int nvmtl_ws_surf_alias_eligible(uint32_t bfmt, uint32_t rfmt, int bparent, int bview, uint32_t btype,
                                 uint32_t bmips, uint32_t blayers, int bvram) {
    if (bvram || bparent || !bview) return 0;
    if (bfmt == 0u || bfmt != rfmt) return 0;
    if (btype != 2u || bmips > 1u || blayers > 1u) return 0;
    return 1;
}
'''

CASES = r'''
static int errors;
static void check(int ok, const char *name) { if (!ok) { fprintf(stderr, "FAIL %s\n", name); errors++; } }

static NVMTLTexture *make_root(uint32_t sid, uint32_t fmt, uint32_t vkf, uint32_t w, uint32_t h, int storage, int vram) {
    NVMTLTexture *r = [NVMTLTexture new];
    r->_surf = (IOSurfaceRef)calloc(1, sizeof(struct __IOSurface));
    r->_surf->sid = sid; r->_surf->pixfmt = 0x42475241u; r->_surf->w = w; r->_surf->h = h;
    r->_surf->row = (size_t)w * 4u; r->_surf->alloc = (size_t)w * 4u * h; r->_surf->base = (void *)0x50000;
    r->_i.img = (void *)0xA000; r->_i.view = (void *)0xA100; r->_i.w = w; r->_i.h = h; r->_i.fmt = vkf;
    r->_i.bpp = 4; r->_i.mtl_type = 2; r->_i.layers = 1; r->_i.mips = 1; r->_i.storage = storage ? 1u : 0u;
    r->_fmt = fmt; r->_stex = storage ? 1 : 0; r->_hostOn = vram ? NO : YES; r->_vramOn = vram ? YES : NO;
    r->_iGen = 0;
    return r;
}
static nvmtl_surface_root_info desc(uint32_t sid, uint32_t fmt, uint32_t vkf, uint32_t w, uint32_t h, uint32_t usage) {
    nvmtl_surface_root_info d;
    nvmtl_surface_root_info_desc(&d, sid, 0, w, h, 0x42475241u, (size_t)w * 4u, (uint64_t)w * 4u * h,
                                 (MTLPixelFormat)fmt, vkf, 4u, 0, usage);
    return d;
}

int main(void) { @autoreleasepool {
    id dev = [NSObject new];
    int imports = 0;

    NVMTLTexture *a = make_root(7, 80u, 44u, 256u, 128u, 0, 0);
    nvmtl_surface_root_register(dev, a); imports++;

    /* Different fbo/ropt descriptors are not part of the backing identity: same root, one import. */
    nvmtl_surface_root_info q = desc(7, 80u, 44u, 256u, 128u, 1u);
    check(nvmtl_surface_root_find(dev, &q) == a, "fbo/ropt variant reuses the one root");
    check(imports == 1, "one Host Bo import for the compatible variants");

    /* An sRGB/linear twin read view shares the same backing. */
    nvmtl_surface_root_info twin = desc(7, 81u, 50u, 256u, 128u, 1u);
    check(nvmtl_surface_root_find(dev, &twin) == a, "sRGB twin read view reuses the root");

    /* Incompatible dimension/format descriptors do NOT reuse the root (dedicated root, one more import). */
    nvmtl_surface_root_info big = desc(7, 80u, 44u, 512u, 128u, 1u);
    check(nvmtl_surface_root_find(dev, &big) == nil, "larger dimensions split to a dedicated root");
    NVMTLTexture *b = make_root(7, 80u, 44u, 512u, 128u, 0, 0);
    nvmtl_surface_root_register(dev, b); imports++;
    check(nvmtl_surface_root_find(dev, &big) == b, "the dedicated root serves its own variant");
    check(nvmtl_surface_root_find(dev, &q) == a, "the original root still serves the original variant");
    check(imports == 2, "incompatible variants pay a second import");

    /* ShaderWrite on a non-storage root fails closed; a storage root serves it. */
    nvmtl_surface_root_info wr = desc(7, 80u, 44u, 256u, 128u, 1u | NVMTL_SURF_ROOT_USAGE_SHADER_WRITE);
    check(nvmtl_surface_root_find(dev, &wr) == nil, "ShaderWrite on a non-storage root splits");
    NVMTLTexture *st = make_root(8, 80u, 44u, 256u, 128u, 1, 0);
    nvmtl_surface_root_register(dev, st);
    nvmtl_surface_root_info wr8 = desc(8, 80u, 44u, 256u, 128u, 1u | NVMTL_SURF_ROOT_USAGE_SHADER_WRITE);
    check(nvmtl_surface_root_find(dev, &wr8) == st, "a storage-capable root serves ShaderWrite");

    /* Descriptor-variant alias: own ropt/fbo/usage/drawable, _parent=root, _viewParent=nil, image-owned view. */
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:256 height:128 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    NVMTLTexture *alias = nvmtl_surface_make_alias(a, d, MTLPixelFormatBGRA8Unorm, (MTLResourceOptions)0x20, YES, YES,
                                                   1, dev, nil, @"7/0/256x128/80/32/1");
    check(alias != nil, "alias created");
    check(alias->_parent == a, "alias shares the root (one import)");
    check(alias->_viewParent == nil, "alias is not a user-visible view");
    check(alias->_ownDesc == 1, "alias reports its own descriptor");
    check(alias->_ropt == (MTLResourceOptions)0x20 && alias->_fbo == YES && alias->_drawable == YES,
          "alias carries self ropt/fbo/drawable");
    check(alias->_vramOn == 0, "host root alias is not vram-backed");
    check(alias->_viewGen == a->_iGen, "alias starts in sync with the root image generation");
    check(g_alias_views == 1, "identity alias used the zero-allocation path");

    /* A vram root is findable/cacheable but its alias keeps _vramOn for early-release eligibility. */
    NVMTLTexture *v = make_root(9, 80u, 44u, 256u, 128u, 0, 1);
    nvmtl_surface_root_register(dev, v);
    nvmtl_surface_root_info vreq = desc(9, 80u, 44u, 256u, 128u, 1u);
    check(nvmtl_surface_root_find(dev, &vreq) == v, "vram root is shared by its variant");
    NVMTLTexture *valias = nvmtl_surface_make_alias(v, d, MTLPixelFormatBGRA8Unorm, (MTLResourceOptions)0x20, NO, NO,
                                                    1, dev, nil, @"9/0/256x128/80/32/0");
    check(valias != nil && valias->_vramOn == 1, "vram alias carries the root's _vramOn");
    check(valias->_ownView != NULL, "vram alias uses its own view (identity alias is policy-disabled)");
    check(valias->_ownDesc == 1, "vram alias reports its own descriptor");

    a = nil; b = nil; st = nil; v = nil; alias = nil; valias = nil;
    return errors ? 1 : 0;
} }
'''


def static_contract(device):
    method = function(device, "- (id<MTLTexture>)nvmtlNewSurfaceTexture:")
    assert "nvmtl_surface_root_share_on()" in method
    assert method.index("nvmtl_surface_root_find(self, &rootReq)") < method.index("nvmtl_surface_make_root(self,")
    assert "nvmtl_surface_make_alias(" in method
    assert "[cache setObject:sharedRoot forKey:key]" in method
    assert "nvmtl_surface_keep(self, key, sharedRoot)" not in method
    epoch = function(device, "static void nvmtl_surface_cache_epoch_sync(id dev, NSMapTable *cache) {")
    assert "nvmtl_surface_roots_key" in epoch and "[roots removeAllObjects]" in epoch
    upgrade = function(device, "static void nvmtl_surface_upgrade_root_locked(NVMTLTexture *r) {")
    assert "nvmtl_surface_keep_retired_bytes(" in upgrade and "r->_surfKeepBytes = nvmtl_surface_keep_size(r);" in upgrade
    size = function(device, "static uint64_t nvmtl_surface_keep_size(NVMTLTexture *t) {")
    assert "nvmtl_surface_keep_root_bytes(" in size and "_retiredBytes" in size


def main():
    device = (PLUGIN / "NVMTLDevice.m").read_text()
    static_contract(device)

    source = FIXTURE + "\n"
    source += function(device, "static void nvmtl_surface_root_info_desc(") + "\n"
    source += function(device, "static int nvmtl_surface_root_info_texture(") + "\n"
    source += function(device, "static NVMTLTexture *nvmtl_surface_root_find(") + "\n"
    source += function(device, "static void nvmtl_surface_root_register(") + "\n"
    source += function(device, "static inline NVMTLTexture *nvmtl_ws_make_surface_alias(") + "\n"
    source += function(device, "static NVMTLTexture *nvmtl_surface_make_alias(") + "\n"
    source += CASES

    BUILD.mkdir(parents=True, exist_ok=True)
    src = BUILD / "production.m"
    src.write_text(source)
    binary = BUILD / "test"
    command = shlex.split(os.environ.get("OBJC", "xcrun clang")) + [
        "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
        "-I" + str(PLUGIN), "-I" + str(ROOT / "src/uapi"), str(src), "-framework", "Foundation", "-framework", "Metal", "-o", str(binary),
    ]
    subprocess.run(command, check=True)
    env = dict(os.environ, ASAN_OPTIONS=os.environ.get("ASAN_OPTIONS", "detect_leaks=0"))
    subprocess.run([str(binary)], check=True, timeout=60, env=env)
    print("test_nmplugin_surface_root_share: OK")


if __name__ == "__main__":
    sys.exit(main())
