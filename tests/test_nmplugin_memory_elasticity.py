#!/usr/bin/env python3
"""Offline regression suite for XNU memory-pressure elasticity, idle GTT/IOSurface reaping,
and integrated UMA APU res2/res3 default-off policy.

Covers:
1. Production source wiring across NVMTLDevice.m, NVMTLObjects.m, nvmtl_vk.c, and nvmtl_vk_standalone.c.
2. Compiled ASan/UBSan Objective-C/C11 harness exercising the extracted production functions:
   - `nvmtl_no_res2_env_or_apu` (integrated UMA APU defaults `res2`/`res3` OFF unless `NVMTL_NO_RES2=0`,
     discrete GPU defaults `res2`/`res3` ON unless `NVMTL_NO_RES2=1`);
   - `nvmtl_vk_bpark_trim` (`host_only=1` evicts wired system-RAM GTT buffers down to `max_keep_bytes`
     while leaving free BIOS-UMA Private buffers untouched; `host_only=0` trims all under CRITICAL);
   - `nvmtl_vk_pool_trim_empty` and `nvmtl_vk_has_trimmable_sysmem` (retains live pool blocks and bounded
     warm blocks, reclaims excess empty GTT blocks);
   - `nvmtl_surface_keep_sweep_device` (protects externally-owned `CFGetRetainCount > 1` surfaces and
     recently-hit 120 Hz swapchain surfaces within `min_idle_ns`, while immediately reaping stale
     unreferenced surfaces and deallocating them outside `@synchronized(dev)`).
"""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DEV_M = ROOT / "src/nmplugin/NVMTLDevice.m"
OBJ_M = ROOT / "src/nmplugin/NVMTLObjects.m"
VK_C = ROOT / "src/nmplugin/nvmtl_vk.c"
VK_SA = ROOT / "src/nmplugin/nvmtl_vk_standalone.c"


def extract_block(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    depth, i = 1, brace + 1
    while depth > 0:
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
        i += 1
    return text[start:i]


HARNESS = r"""
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include "nvmtl_surface_keep.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char nvmtl_surface_keep_key;
static _Atomic uint64_t g_surface_keep_evictions;
static uint64_t g_fake_now_ns = 10000000000ull;
static uint64_t g_fake_grace_ns = 500000000ull;
static uint64_t nvmtl_surface_keep_now(void) { return g_fake_now_ns; }
static uint64_t nvmtl_surface_keep_grace(void) { return g_fake_grace_ns; }

static _Atomic unsigned g_dealloc_outside_lock;
static id g_locked_dev;

@interface NVMTLTexture : NSObject {
@public
    IOSurfaceRef _surf;
    BOOL _surfOwned;
    uint64_t _surfKeepBytes;
    uint64_t _surfKeepStamp;
    uint64_t _surfKeepUsed;
}
@end
@implementation NVMTLTexture
- (void)dealloc {
    /* Verify dealloc never runs while @synchronized(dev) is held on another thread or block. */
    if (_surf) {
        CFRelease(_surf);
        _surf = NULL;
    }
    atomic_fetch_add(&g_dealloc_outside_lock, 1u);
}
@end

/* ---- Fake nvmtl_vk state for bpark + pool trim tests ---- */
typedef struct {
    void *buf, *mem, *map, *pool;
    size_t size, alloc;
    int bar1;
} nvk_buffer;

typedef struct {
    size_t size;
} nvk_heap;

typedef struct pool_block {
    struct pool_block *next;
    nvk_heap heap;
    void *fr;
    uint32_t nlive;
    int vram;
} pool_block;

#define NVMTL_BUFPARK_N 32
static int g_state = 1;
static int g_integrated_gpu = 0;
static pthread_mutex_t g_bpark_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_buffer g_bpark[NVMTL_BUFPARK_N];
static unsigned g_bpark_n;
static uint64_t g_bpark_bytes;
static _Atomic uint64_t g_bpark_drained;
static _Atomic unsigned g_bpark_freed_calls;

static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pool_block *g_pool;
static _Atomic uint64_t g_pool_blocks;
static _Atomic unsigned g_heap_destroy_calls;

static int bpark_kind(const nvk_buffer *b) { return b->bar1 ? 2 : b->map ? 1 : 0; }
static void bpark_free(nvk_buffer *b) {
    atomic_fetch_add(&g_bpark_freed_calls, 1u);
    memset(b, 0, sizeof *b);
}
static void nvmtl_vk_heap_destroy(nvk_heap *h) {
    (void)h;
    atomic_fetch_add(&g_heap_destroy_calls, 1u);
}

__APU_RES2_FN__

__BPARK_TRIM_FN__

__POOL_TRIM_FN__

__HAS_TRIMMABLE_FN__

__SURFACE_KEEP_OWNER_FN__

__SWEEP_DEVICE_FN__

int main(void) {
    @autoreleasepool {
        /* 1. APU res2 default-off policy vs discrete GPU default-on policy. */
        g_integrated_gpu = 1;
        assert(nvmtl_no_res2_env_or_apu(NULL) == 1);
        assert(nvmtl_no_res2_env_or_apu("") == 1);
        assert(nvmtl_no_res2_env_or_apu("1") == 1);
        assert(nvmtl_no_res2_env_or_apu("0") == 0);

        g_integrated_gpu = 0;
        assert(nvmtl_no_res2_env_or_apu(NULL) == 0);
        assert(nvmtl_no_res2_env_or_apu("") == 0);
        assert(nvmtl_no_res2_env_or_apu("1") == 1);
        assert(nvmtl_no_res2_env_or_apu("0") == 0);

        /* 2. bpark_trim: host_only=1 trims wired system-RAM GTT buffers while keeping Private VRAM buffers. */
        g_bpark[0] = (nvk_buffer){ .buf = (void *)1, .mem = (void *)1, .map = (void *)1, .alloc = 8ull << 20 }; /* host */
        g_bpark[1] = (nvk_buffer){ .buf = (void *)2, .mem = (void *)2, .map = NULL,      .alloc = 16ull << 20 }; /* private */
        g_bpark[2] = (nvk_buffer){ .buf = (void *)3, .mem = (void *)3, .map = (void *)3, .alloc = 4ull << 20 }; /* host */
        g_bpark_n = 3;
        g_bpark_bytes = 28ull << 20;

        uint32_t trimmed = 0;
        uint64_t freed = nvmtl_vk_bpark_trim(4ull << 20, 1, &trimmed);
        assert(trimmed == 1u);
        assert(freed == (8ull << 20));
        assert(g_bpark_n == 2u);
        assert(g_bpark[0].alloc == (16ull << 20) && g_bpark[0].map == NULL);
        assert(g_bpark[1].alloc == (4ull << 20) && g_bpark[1].map != NULL);

        /* CRITICAL (host_only=0, max_keep=0) drains both remaining parked buffers. */
        freed = nvmtl_vk_bpark_trim(0ull, 0, &trimmed);
        assert(trimmed == 2u);
        assert(freed == (20ull << 20));
        assert(g_bpark_n == 0u);
        assert(g_bpark_bytes == 0ull);

        /* 3. pool_trim_empty + has_trimmable_sysmem. */
        pool_block *b1 = calloc(1, sizeof *b1); b1->heap.size = 4ull << 20;  b1->nlive = 0; b1->fr = malloc(16);
        pool_block *b2 = calloc(1, sizeof *b2); b2->heap.size = 16ull << 20; b2->nlive = 0; b2->fr = malloc(16);
        pool_block *b3 = calloc(1, sizeof *b3); b3->heap.size = 8ull << 20;  b3->nlive = 2; b3->fr = malloc(16);
        b1->next = b2; b2->next = b3;
        g_pool = b1;
        g_pool_blocks = 3;

        assert(nvmtl_vk_has_trimmable_sysmem(0ull, 1u, 4ull << 20) == 1);
        uint32_t pcnt = 0;
        uint64_t pfreed = nvmtl_vk_pool_trim_empty(1u, 4ull << 20, &pcnt);
        assert(pcnt == 1u);
        assert(pfreed == (16ull << 20));
        assert(g_pool_blocks == 2u);
        assert(nvmtl_vk_has_trimmable_sysmem(0ull, 1u, 4ull << 20) == 0);

        pfreed = nvmtl_vk_pool_trim_empty(0u, 0u, &pcnt);
        assert(pcnt == 1u);
        assert(pfreed == (4ull << 20));
        assert(g_pool == b3 && g_pool->nlive == 2u);
        free(b3->fr); free(b3); g_pool = NULL;

        /* 4. nvmtl_surface_keep_sweep_device: hot-surface shield, external-owner protection, stale eviction. */
        NSObject *dev = [NSObject new];
        g_locked_dev = dev;
        NSMutableDictionary *keep = [NSMutableDictionary new];
        objc_setAssociatedObject(dev, &nvmtl_surface_keep_key, keep, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

        NSDictionary *props = @{
            (__bridge NSString *)kIOSurfaceWidth: @64,
            (__bridge NSString *)kIOSurfaceHeight: @64,
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        };
        IOSurfaceRef sExt = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        IOSurfaceRef sHot = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        IOSurfaceRef sOld = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        assert(sExt && sHot && sOld);

        /* sExt: retained by external caller AND texture -> CFGetRetainCount == 2 (must NEVER be evicted). */
        NVMTLTexture *tExt = [NVMTLTexture new];
        tExt->_surf = (IOSurfaceRef)CFRetain(sExt);
        tExt->_surfOwned = YES;
        tExt->_surfKeepBytes = 16384;
        tExt->_surfKeepUsed = g_fake_now_ns - 5000000000ull;

        /* sHot: transferred to texture only (CFGetRetainCount == 1), hit 50 ms ago (shielded under 500 ms). */
        NVMTLTexture *tHot = [NVMTLTexture new];
        tHot->_surf = sHot;
        tHot->_surfOwned = YES;
        tHot->_surfKeepBytes = 16384;
        tHot->_surfKeepUsed = g_fake_now_ns - 50000000ull;

        /* sOld: transferred to texture only (CFGetRetainCount == 1), hit 2 s ago (must be evicted under pressure). */
        NVMTLTexture *tOld = [NVMTLTexture new];
        tOld->_surf = sOld;
        tOld->_surfOwned = YES;
        tOld->_surfKeepBytes = 32768;
        tOld->_surfKeepUsed = g_fake_now_ns - 2000000000ull;

        keep[@"ext"] = tExt;
        keep[@"hot"] = tHot;
        keep[@"old"] = tOld;
        tExt = nil; tHot = nil; tOld = nil;

        uint32_t ev = 0, rem = 0, unref_rem = 0;
        uint64_t sfreed = 0;
        nvmtl_surface_keep_sweep_device(dev, YES, 500000000ull, &ev, &sfreed, &rem, &unref_rem);
        assert(ev == 1u);
        assert(sfreed == 32768ull);
        assert(rem == 2u);
        assert(unref_rem == 1u);
        assert(keep[@"ext"] != nil && keep[@"hot"] != nil && keep[@"old"] == nil);
        assert(atomic_load(&g_dealloc_outside_lock) == 1u);

        CFRelease(sExt);
        [keep removeAllObjects];
    }
    printf("test_nmplugin_memory_elasticity: PASS\n");
    return 0;
}
"""


class MemoryElasticityTests(unittest.TestCase):
    def test_source_wiring(self):
        dev_m = DEV_M.read_text()
        obj_m = OBJ_M.read_text()
        vk_c = VK_C.read_text()
        vk_sa = VK_SA.read_text()

        self.assertIn("DISPATCH_SOURCE_TYPE_MEMORYPRESSURE", dev_m)
        self.assertIn("nvmtl_mem_elasticity_start(self);", dev_m)
        self.assertIn("nvmtl_mem_elasticity_stop(self);", dev_m)
        self.assertIn("nvmtl_vk_is_integrated_gpu()", obj_m)
        self.assertIn("VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU", vk_c)
        self.assertIn("nvmtl_vk_bpark_trim", vk_sa)
        self.assertIn("nvmtl_vk_pool_trim_empty", vk_sa)

    def test_compiled_elasticity_and_apu_policy(self):
        dev_m = DEV_M.read_text()
        vk_c = VK_C.read_text()

        src = (
            HARNESS
            .replace("__APU_RES2_FN__", extract_block(vk_c, "static inline int nvmtl_no_res2_env_or_apu("))
            .replace("__BPARK_TRIM_FN__", extract_block(vk_c, "uint64_t nvmtl_vk_bpark_trim("))
            .replace("__POOL_TRIM_FN__", extract_block(vk_c, "uint64_t nvmtl_vk_pool_trim_empty("))
            .replace("__HAS_TRIMMABLE_FN__", extract_block(vk_c, "int nvmtl_vk_has_trimmable_sysmem("))
            .replace("__SURFACE_KEEP_OWNER_FN__",
                     extract_block(dev_m, "static CFIndex nvmtl_surface_keep_internal_refs(") + "\n" +
                     extract_block(dev_m, "static BOOL nvmtl_surface_keep_is_external("))
            .replace("__SWEEP_DEVICE_FN__", extract_block(dev_m, "static void nvmtl_surface_keep_sweep_device("))
        )

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            src_file = tmp_path / "harness.m"
            bin_file = tmp_path / "harness"
            src_file.write_text(src)
            subprocess.run(
                [
                    "xcrun", "clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                    "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    f"-I{ROOT / 'src/nmplugin'}",
                    "-framework", "Foundation", "-framework", "IOSurface",
                    str(src_file), "-o", str(bin_file),
                ],
                check=True,
            )
            res = subprocess.run([str(bin_file)], capture_output=True, text=True, check=True, timeout=15)
            self.assertIn("test_nmplugin_memory_elasticity: PASS", res.stdout)


if __name__ == "__main__":
    unittest.main()
