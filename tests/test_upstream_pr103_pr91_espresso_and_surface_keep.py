#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Regression coverage for upstream PR #103 and the biplanar keep leak from PR #91."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEVICE = ROOT / "src/nmplugin/NVMTLDevice.m"
ASAN = "--asan" in sys.argv
if ASAN:
    sys.argv.remove("--asan")


def function(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def compile_and_run(source, env=None):
    with tempfile.TemporaryDirectory(prefix="upstream-pr103-pr91-") as tmp:
        tmp_path = Path(tmp)
        source_path = tmp_path / "regression.m"
        binary_path = tmp_path / "regression"
        source_path.write_text(source, encoding="utf-8")
        command = ["xcrun", "clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror"]
        if ASAN:
            command.extend(["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"])
        command.extend(["-I", str(ROOT / "src/nmplugin"), "-framework", "Foundation", "-framework", "IOSurface", str(source_path), "-o", str(binary_path)])
        subprocess.run(command, check=True, timeout=30)
        run_env = dict(os.environ)
        run_env.update(env or {})
        if ASAN:
            run_env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
        subprocess.run([str(binary_path)], check=True, timeout=20, env=run_env)


GATE_HARNESS = r"""
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdio.h>
#include "nvmtl_wave_size.h"

static uint16_t nvmtl_vk_vendor(void) { return 0x1002; }
static void nvlog(const char *format, ...) { (void)format; }

__PRODUCTION_GATE__

int main(int argc, char **argv) {
    assert(argc == 3);
    assert((nvmtl_nn_library(@"/System/Library/PrivateFrameworks/Espresso.framework/Resources/default.metallib") == YES) == (argv[1][0] == '1'));
    assert((nvmtl_nn_library(@"/System/Library/Frameworks/MPSNeuralNetwork.framework/Resources/default.metallib") == YES) == (argv[2][0] == '1'));
    assert(nvmtl_nn_library(@"/System/Library/Frameworks/Metal.framework/Resources/default.metallib") == NO);
    return 0;
}
"""


SURFACE_HARNESS = r"""
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <assert.h>
#include <stdatomic.h>
#include "nvmtl_surface_keep.h"

@interface NVMTLTexture : NSObject {
@public
    IOSurfaceRef _surf;
    BOOL _surfOwned;
    uint64_t _surfKeepStamp;
    uint64_t _surfKeepUsed;
    uint64_t _surfKeepBytes;
}
- (instancetype)initWithSurface:(IOSurfaceRef)surface;
@end

static int g_texture_deallocs;
static char nvmtl_surface_keep_key;
static uint64_t g_grace_ns = 1000000000ull;
static uint64_t nvmtl_surface_keep_now(void) { return 2000000000ull; }
static uint64_t nvmtl_surface_keep_grace(void) { return g_grace_ns; }
static uint64_t nvmtl_surface_keep_size(NVMTLTexture *texture) { (void)texture; return 4096; }
typedef struct nvmtl_surface_keep_limits { uint64_t max_entries; uint64_t max_bytes; } nvmtl_surface_keep_limits;
static nvmtl_surface_keep_limits nvmtl_surface_keep_caps(void) { return (nvmtl_surface_keep_limits){64, 1ull << 30}; }
static uint64_t nvmtl_surface_keep_total_bytes(NSDictionary *keep) {
    uint64_t total = 0;
    for (NVMTLTexture *texture in keep.allValues) total += texture->_surfKeepBytes;
    return total;
}
static void nvmtl_surface_keep_maybe_log(NSDictionary *keep) { (void)keep; }
static void nvmtl_mem_idle_arm_global(void) {}
static _Atomic uint64_t g_surface_keep_evictions;

@implementation NVMTLTexture
- (instancetype)initWithSurface:(IOSurfaceRef)surface {
    if ((self = [super init])) {
        _surf = surface ? (IOSurfaceRef)CFRetain(surface) : NULL;
        _surfOwned = surface != NULL;
    }
    return self;
}
- (void)dealloc {
    g_texture_deallocs++;
    if (_surfOwned && _surf) CFRelease(_surf);
}
@end

__PRODUCTION_OWNER_HELPERS__
__PRODUCTION_KEEP__

static IOSurfaceRef make_surface(void) {
    NSDictionary *props = @{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64,
                            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256};
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static IOSurfaceRef make_420v_surface(void) {
    NSDictionary *p0 = @{(id)kIOSurfacePlaneWidth: @64, (id)kIOSurfacePlaneHeight: @64,
                         (id)kIOSurfacePlaneBytesPerElement: @1, (id)kIOSurfacePlaneBytesPerRow: @64,
                         (id)kIOSurfacePlaneSize: @(64 * 64), (id)kIOSurfacePlaneOffset: @0};
    NSDictionary *p1 = @{(id)kIOSurfacePlaneWidth: @32, (id)kIOSurfacePlaneHeight: @32,
                         (id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @64,
                         (id)kIOSurfacePlaneSize: @(64 * 32), (id)kIOSurfacePlaneOffset: @(64 * 64)};
    NSDictionary *props = @{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64,
                            (id)kIOSurfacePixelFormat: @((uint32_t)'420v'),
                            (id)kIOSurfaceAllocSize: @(64 * 64 + 64 * 32),
                            (id)kIOSurfacePlaneInfo: @[p0, p1]};
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static void insert_texture(id device, NSString *key, IOSurfaceRef surface) {
    NVMTLTexture *texture = [[NVMTLTexture alloc] initWithSurface:surface];
    nvmtl_surface_keep(device, key, texture);
    texture = nil;
}

static void insert_trigger(id device, NSString *key) {
    IOSurfaceRef surface = make_surface();
    assert(surface);
    insert_texture(device, key, surface);
    CFRelease(surface);
}

int main(void) {
    @autoreleasepool {
        g_grace_ns = 0;
        id device = [NSObject new];
        IOSurfaceRef dead = make_surface();
        assert(dead);
        insert_texture(device, @"single-dead", dead);
        assert(CFGetRetainCount(dead) == 2);
        CFRelease(dead);
        assert(CFGetRetainCount(dead) == 1);
        insert_trigger(device, @"single-trigger");
        NSMutableDictionary *keep = objc_getAssociatedObject(device, &nvmtl_surface_keep_key);
        assert(keep[@"single-dead"] == nil);

        device = [NSObject new];
        IOSurfaceRef live = make_surface();
        assert(live);
        insert_texture(device, @"single-live", live);
        assert(CFGetRetainCount(live) == 2);
        insert_trigger(device, @"single-live-trigger");
        keep = objc_getAssociatedObject(device, &nvmtl_surface_keep_key);
        assert(keep[@"single-live"] != nil);
        CFRelease(live);

        device = [NSObject new];
        IOSurfaceRef dead420v = make_420v_surface();
        assert(dead420v && IOSurfaceGetPlaneCount(dead420v) == 2);
        insert_texture(device, @"420v-luma", dead420v);
        insert_texture(device, @"420v-chroma", dead420v);
        assert(CFGetRetainCount(dead420v) == 3);
        CFRelease(dead420v);
        assert(CFGetRetainCount(dead420v) == 2);
        insert_trigger(device, @"420v-trigger");
        keep = objc_getAssociatedObject(device, &nvmtl_surface_keep_key);
        assert(keep[@"420v-luma"] == nil && keep[@"420v-chroma"] == nil);

        device = [NSObject new];
        IOSurfaceRef live420v = make_420v_surface();
        assert(live420v);
        insert_texture(device, @"420v-live-luma", live420v);
        insert_texture(device, @"420v-live-chroma", live420v);
        assert(CFGetRetainCount(live420v) == 3);
        insert_trigger(device, @"420v-live-trigger");
        keep = objc_getAssociatedObject(device, &nvmtl_surface_keep_key);
        assert(keep[@"420v-live-luma"] != nil && keep[@"420v-live-chroma"] != nil);
        CFRelease(live420v);
    }
    assert(g_texture_deallocs == 10);
    return 0;
}
"""


def run_gate_case(production_gate, env, expected_espresso_refused, expected_mps_refused):
    source = GATE_HARNESS.replace("__PRODUCTION_GATE__", production_gate)
    clean_env = dict(os.environ)
    for name in ("NVMTL_ALLOW_NN", "NVMTL_NN_PROBE", "NVMTL_COMPUTE_WAVE_SIZE", "NVMTL_ALLOW_ESPRESSO"):
        clean_env.pop(name, None)
    clean_env.update(env)
    with tempfile.TemporaryDirectory(prefix="upstream-pr103-gate-") as tmp:
        source_path = Path(tmp) / "gate.m"
        binary_path = Path(tmp) / "gate"
        source_path.write_text(source, encoding="utf-8")
        command = ["xcrun", "clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror"]
        if ASAN:
            command.extend(["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"])
        command.extend(["-I", str(ROOT / "src/nmplugin"), "-framework", "Foundation", str(source_path), "-o", str(binary_path)])
        subprocess.run(command, check=True, timeout=30)
        run_env = dict(clean_env)
        if ASAN:
            run_env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
        subprocess.run([str(binary_path), "1" if expected_espresso_refused else "0",
                        "1" if expected_mps_refused else "0"], check=True, timeout=15, env=run_env)


def test_source_contracts_and_gate_matrix():
    source = DEVICE.read_text(encoding="utf-8")
    gate = function(source, "static BOOL nvmtl_nn_library(NSString *path)")
    espresso_gate = gate[:gate.index("    static int allow = -1;")]
    assert "/Espresso.framework/" in espresso_gate and 'getenv("NVMTL_ALLOW_ESPRESSO")' in espresso_gate
    assert 'getenv("NVMTL_ALLOW_NN")' not in espresso_gate
    assert "/MPSNeuralNetwork.framework/" in gate
    assert 'nvmtl_nn_allow_process(getenv("NVMTL_ALLOW_NN")' in gate
    assert "NVMTL_COMPUTE_WAVE_SIZE" in gate and "nvmtl_vk_vendor() == 0x1002" in gate
    assert "nvmtl_nn_library(url.path)" in function(source, "- (id<MTLLibrary>)newLibraryWithURL:")
    assert "nvmtl_nn_library(path)" in function(source, "- (id<MTLLibrary>)nvmtlLibraryFromPath:")
    keep = function(source, "static void nvmtl_surface_keep(id dev, NSString *key, NVMTLTexture *t)")
    assert "nvmtl_surface_keep_is_external(keep, b)" in keep
    assert "CFGetRetainCount(b->_surf)" in function(source, "static BOOL nvmtl_surface_keep_is_external(NSDictionary *keep, NVMTLTexture *b)")
    surface_method = function(source, "- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:")
    strict_surface_path = surface_method[:surface_method.index("NSMapTable *cache = nil;")]
    assert "if (nvmtl_air_native_only())" in strict_surface_path and "return t;" in strict_surface_path
    assert "nvmtl_surface_keep(dev, key, t)" in function(source, "static NVMTLTexture *nvmtl_surface_make_root(")
    strict_build = (ROOT / "tools/item328_native_standalone/build_strict.sh").read_text(encoding="utf-8")
    assert "-DNVMTL_NATIVE_STANDALONE=1" in strict_build and "-c \"$SRC/NVMTLDevice.m\"" in strict_build

    production_gate = gate
    run_gate_case(production_gate, {}, True, True)
    run_gate_case(production_gate, {"NVMTL_ALLOW_NN": "1", "NVMTL_COMPUTE_WAVE_SIZE": "32"}, True, False)
    run_gate_case(production_gate, {"NVMTL_ALLOW_ESPRESSO": "1"}, False, True)
    run_gate_case(production_gate, {"NVMTL_ALLOW_NN": "1", "NVMTL_COMPUTE_WAVE_SIZE": "64"}, True, True)


def test_production_surface_keep_biplanar_ownership():
    source = DEVICE.read_text(encoding="utf-8")
    keep_function = function(source, "static void nvmtl_surface_keep(id dev, NSString *key, NVMTLTexture *t)")
    owner_helpers = function(source, "static CFIndex nvmtl_surface_keep_internal_refs(NSDictionary *keep, IOSurfaceRef surf)") + "\n"
    owner_helpers += function(source, "static BOOL nvmtl_surface_keep_is_external(NSDictionary *keep, NVMTLTexture *b)")
    harness = SURFACE_HARNESS.replace("__PRODUCTION_OWNER_HELPERS__", owner_helpers)
    harness = harness.replace("__PRODUCTION_KEEP__", keep_function)
    compile_and_run(harness)


if __name__ == "__main__":
    test_source_contracts_and_gate_matrix()
    test_production_surface_keep_biplanar_ownership()
    print("test_upstream_pr103_pr91_espresso_and_surface_keep: OK")
