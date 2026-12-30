#!/usr/bin/env python3
"""Offline CPU-only regressions for Item #83 WindowServer compositor audit.

Covers three production changes and one read-only profiling helper:
  * nvmtl_vk_accel_surface_wait(): NVAccel + NMXAccel matching, missing service,
    property value 0, and the NVMTL_NO_WS_EARLY_MARK kill switch, compiled from
    the production function with IOKit/CoreFoundation doubles.
  * holds->early fail-closed eligibility: nvmtl_ws_early_possible() and
    nvmtl_ws_early_dirtied_ok() compiled from NVMTLEventSync.m against minimal
    Objective-C doubles, plus source ordering for exact receipt vs per-part
    release.
  * g_vlink_memo in nvmtl_needs_visible_link(): definite xlate_vrefs answers
    cached once per AIR object, error/fallback answers never cached and retried,
    empty/nil AIR bypassing the memo.
  * tools/bench/ws_profile_snapshot.sh: bash -n and --dry-run with every
    external command shadowed by a marker-writing stub (zero live calls).

No GPU, Vulkan, Metal, IOSurface, IOKit service or system mutation is involved.
"""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PLUGIN = ROOT / "src/nmplugin"


def function(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def compile_objc(testcase, source_text, name):
    temp = tempfile.TemporaryDirectory()
    testcase.addCleanup(temp.cleanup)
    src = Path(temp.name) / (name + ".m")
    exe = Path(temp.name) / name
    src.write_text(source_text)
    result = subprocess.run([
        "xcrun", "clang", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fobjc-arc", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        str(src), "-framework", "Foundation", "-o", str(exe),
    ], capture_output=True, text=True, timeout=90)
    if result.returncode:
        raise RuntimeError(result.stderr)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    if run.returncode:
        raise RuntimeError(run.stderr or run.stdout)


class AccelSurfaceWaitTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (PLUGIN / "nvmtl_vk.c").read_text()
        cls.function_text = function(source, "int nvmtl_vk_accel_surface_wait(void)\n{")

    def test_production_source_checks_both_accel_classes_and_kill_switch(self):
        fn = self.function_text
        self.assertIn('"NVAccel"', fn)
        self.assertIn('"NMXAccel"', fn)
        self.assertIn('"NVAccelSurfaceWait"', fn)
        self.assertIn('NVMTL_NO_WS_EARLY_MARK', fn)
        self.assertIn("nvmtl_accel_surface_wait_match", fn)
        self.assertIn('#include "nvmtl_accel_wait.h"', (PLUGIN / "nvmtl_vk.c").read_text())

    def test_compiled_production_matcher(self):
        harness = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "nvmtl_accel_wait.h"
typedef int io_service_t;
typedef const void *CFTypeRef;
typedef const void *CFNumberRef;
typedef const void *CFStringRef;
typedef const void *CFAllocatorRef;
typedef long CFTypeID;
typedef int CFNumberType;
typedef unsigned int mach_port_t;
enum { kCFNumberIntType = 9 };
#define kIOMainPortDefault ((mach_port_t)0)
#define kCFAllocatorDefault NULL
#define CFSTR(x) (x)
struct Service { const char *cls; int prop; };
static struct Service services[4];
static int nservices;
struct FakeNumber { int value; };
static struct FakeNumber numbers[4];
static int lookups, property_reads;
static void *IOServiceMatching(const char *name) {
    return (void *)name;
}
static io_service_t IOServiceGetMatchingService(mach_port_t port, void *matching) {
    (void)port;
    lookups++;
    for (int i = 0; i < nservices; i++)
        if (!strcmp(services[i].cls, (const char *)matching)) return i + 1;
    return 0;
}
static CFTypeRef IORegistryEntryCreateCFProperty(io_service_t s, CFStringRef key,
                                                 CFAllocatorRef alloc, int opts) {
    (void)key; (void)alloc; (void)opts;
    property_reads++;
    if (s < 1 || s > nservices) return NULL;
    numbers[s - 1].value = services[s - 1].prop;
    return (CFTypeRef)&numbers[s - 1];
}
static CFTypeID CFGetTypeID(CFTypeRef v) { return v ? 1 : 0; }
static CFTypeID CFNumberGetTypeID(void) { return 1; }
static void CFNumberGetValue(CFNumberRef num, CFNumberType type, void *out) {
    (void)type; *(int *)out = ((const struct FakeNumber *)num)->value;
}
static void CFRelease(CFTypeRef v) { (void)v; }
static void IOObjectRelease(io_service_t s) { (void)s; }
static int errors;
static void check(int ok, const char *name) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", name); errors++; }
}
static void reset(const char *a, int pa, const char *b, int pb) {
    nservices = 0; lookups = property_reads = 0;
    if (a) { services[nservices].cls = a; services[nservices].prop = pa; nservices++; }
    if (b) { services[nservices].cls = b; services[nservices].prop = pb; nservices++; }
}
''' + self.function_text + r'''
int main(void) {
    unsetenv("NVMTL_NO_WS_EARLY_MARK");
    reset("NVAccel", 1, NULL, 0);
    check(nvmtl_vk_accel_surface_wait() == 1, "NVAccel property=1");
    reset("NMXAccel", 1, NULL, 0);
    check(nvmtl_vk_accel_surface_wait() == 1, "NMXAccel property=1");
    reset(NULL, 0, NULL, 0);
    check(nvmtl_vk_accel_surface_wait() == 0, "missing service");
    reset("NVAccel", 0, NULL, 0);
    check(nvmtl_vk_accel_surface_wait() == 0, "NVAccel property=0");
    reset("NMXAccel", 0, NULL, 0);
    check(nvmtl_vk_accel_surface_wait() == 0, "NMXAccel property=0");
    reset("NVAccel", 2, NULL, 0);
    check(nvmtl_vk_accel_surface_wait() == 0, "property != 1");
    reset("OtherAccel", 1, NULL, 0);
    check(nvmtl_vk_accel_surface_wait() == 0, "unknown accelerator class");
    reset("NVAccel", 0, "NMXAccel", 1);
    check(nvmtl_vk_accel_surface_wait() == 1, "second matching class answers");
    reset("NMXAccel", 1, NULL, 0);
    setenv("NVMTL_NO_WS_EARLY_MARK", "1", 1);
    check(nvmtl_vk_accel_surface_wait() == 0, "kill switch NVMTL_NO_WS_EARLY_MARK=1");
    check(lookups == 0 && property_reads == 0, "kill switch avoids IOKit lookups");
    setenv("NVMTL_NO_WS_EARLY_MARK", "0", 1);
    check(nvmtl_vk_accel_surface_wait() == 1, "kill switch=0 does not disable");
    unsetenv("NVMTL_NO_WS_EARLY_MARK");
    check(nvmtl_accel_surface_wait_match("NVAccel", 1, 1, NULL) == 1, "helper NVAccel");
    check(nvmtl_accel_surface_wait_match("NMXAccel", 1, 1, NULL) == 1, "helper NMXAccel");
    check(nvmtl_accel_surface_wait_match("NVAccel", 0, 1, NULL) == 0, "helper missing");
    check(nvmtl_accel_surface_wait_match("NVAccel", 1, 0, NULL) == 0, "helper property 0");
    check(nvmtl_accel_surface_wait_match("NMXAccel", 1, 1, "1") == 0, "helper kill switch");
    check(nvmtl_accel_surface_wait_match("Other", 1, 1, NULL) == 0, "helper unknown class");
    return errors ? 1 : 0;
}
'''
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        src = Path(temp.name) / "accel_wait.c"
        exe = Path(temp.name) / "accel_wait"
        src.write_text(harness)
        result = subprocess.run([
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I" + str(PLUGIN), str(src), "-o", str(exe),
        ], capture_output=True, text=True, timeout=90)
        if result.returncode:
            raise RuntimeError(result.stderr)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        if run.returncode:
            raise RuntimeError(run.stderr or run.stdout)


class EarlyReleaseSafetyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.events = (PLUGIN / "NVMTLEventSync.m").read_text()
        start = cls.events.index("static BOOL nvmtl_ws_early_possible(")
        end = cls.events.index("// Publish one part's exact receipt.", start)
        cls.gating = cls.events[start:end]

    def test_mark_pending_uses_pre_and_post_gates(self):
        mark = function(self.events, "static void nvmtl_ws_mark_pending(NVMTLCommandBuffer *cb) {")
        self.assertIn("nvmtl_ws_early_possible(cb)", mark)
        self.assertIn("nvmtl_ws_early_dirtied_ok(cb, holds->dirtied)", mark)
        self.assertLess(mark.index("nvmtl_ws_early_possible(cb)"), mark.index("if (holds->early) {"))
        self.assertLess(mark.index("holds->dirtied = dirtied;"), mark.index("nvmtl_ws_early_dirtied_ok"))

    def test_exact_receipt_before_early_per_part_release(self):
        advance = function(self.events, "- (BOOL)nvmtlAdvancePart {")
        early = advance.index("if (early && receiptTarget && published && result == 0)")
        landed = advance.index("nvmtl_ws_part_landed(self, _nextPart, settled)")
        late = advance.index("if (!early && receiptTarget && published && result == 0)")
        settled = advance.index("if (!nvmtl_ws_publish_settled(settled, self))")
        self.assertLess(early, landed)
        self.assertLess(landed, late)
        self.assertLess(late, settled)

    def test_compiled_eligibility_gate(self):
        harness = r'''
#import <Foundation/Foundation.h>
#include <stdio.h>
@interface NVMTLTexture : NSObject {
@public void *_surf; NVMTLTexture *_parent; BOOL _hostOn; BOOL _vramOn; NSUInteger _plane;
}
@end
@implementation NVMTLTexture @end
@interface NVMTLSubmissionPart : NSObject { @public NSSet *surfaces; } @end
@implementation NVMTLSubmissionPart @end
@interface NVMTLCommandBuffer : NSObject { @public NSMutableArray *_parts; } @end
@implementation NVMTLCommandBuffer @end
static int errors;
static void check(int ok, const char *name) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", name); errors++; }
}
static NVMTLTexture *tex(void *surf, NVMTLTexture *parent, BOOL hostOn, BOOL vramOn) {
    NVMTLTexture *t = [NVMTLTexture new];
    t->_surf = surf; t->_parent = parent; t->_hostOn = hostOn; t->_vramOn = vramOn;
    return t;
}
static NVMTLCommandBuffer *cb(NVMTLTexture *a, NVMTLTexture *b) {
    NVMTLCommandBuffer *c = [NVMTLCommandBuffer new];
    c->_parts = [NSMutableArray new];
    NVMTLSubmissionPart *p = [NVMTLSubmissionPart new];
    NSMutableSet *s = [NSMutableSet new];
    if (a) [s addObject:a];
    if (b) [s addObject:b];
    p->surfaces = s;
    [c->_parts addObject:p];
    [c->_parts addObject:[NSNull null]];
    return c;
}
''' + self.gating + r'''
int main(void) { @autoreleasepool {
    int marker;
    NVMTLTexture *host = tex(&marker, nil, YES, NO);
    NVMTLCommandBuffer *c = cb(host, nil);
    check(nvmtl_ws_early_possible(c), "host-backed is early-eligible");
    check(nvmtl_ws_early_dirtied_ok(c, [NSSet set]), "host-backed needs no dirty mark");

    NVMTLTexture *vram = tex(&marker, nil, NO, YES);
    c = cb(vram, nil);
    check(nvmtl_ws_early_possible(c), "VRAM texture is early-eligible before mark");
    check(nvmtl_ws_early_dirtied_ok(c, [NSSet setWithObject:vram]), "dirtied VRAM is early-safe");
    check(!nvmtl_ws_early_dirtied_ok(c, [NSSet set]), "failed/refused dirty mark fails closed");

    NVMTLTexture *priv = tex(&marker, nil, NO, NO);
    c = cb(priv, nil);
    check(!nvmtl_ws_early_possible(c), "AMD private copy surface fails closed");
    check(!nvmtl_ws_early_dirtied_ok(c, [NSSet set]), "private copy never early-safe");
    c = cb(host, priv);
    check(!nvmtl_ws_early_possible(c), "mixed host/private command buffer fails closed");

    // A view copies _surf but inherits backing flags from its root (parent).
    NVMTLTexture *view = tex(&marker, vram, NO, NO);
    c = cb(view, nil);
    check(!nvmtl_ws_early_possible(c), "VRAM view with no commit mark fails closed");
    check(!nvmtl_ws_early_dirtied_ok(c, [NSSet setWithObject:vram]), "root-only dirty mark does not cover view");
    check(nvmtl_ws_early_dirtied_ok(c, [NSSet setWithObject:view]), "dirtied view is early-safe");
    NVMTLTexture *hostView = tex(&marker, host, NO, NO);
    c = cb(hostView, nil);
    check(nvmtl_ws_early_possible(c), "view of host-backed root is early-eligible");
    check(nvmtl_ws_early_dirtied_ok(c, [NSSet set]), "host-backed view needs no dirty mark");

    NVMTLTexture *buffer = tex(NULL, nil, NO, NO);
    c = cb(buffer, nil);
    check(nvmtl_ws_early_possible(c), "non-surface texture ignored");
    check(nvmtl_ws_early_dirtied_ok(c, [NSSet set]), "non-surface texture never gates early");
    return errors ? 1 : 0;
} }
'''
        compile_objc(self, harness, "early_gate")


class VisibleLinkMemoTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (PLUGIN / "NVMTLLibraryLoad.m").read_text()
        marker = source.index("static os_unfair_lock g_vlink_memo_lock")
        fn = function(source, "BOOL nvmtl_needs_visible_link(NSString *air, NSString *why)\n{")
        end = source.index(fn, marker) + len(fn)
        cls.source = source
        cls.block = source[marker:end]
        cls.fn = fn

    def test_production_source_has_lock_weak_memo_and_definite_only_store(self):
        block, fn = self.block, self.fn
        self.assertIn("static os_unfair_lock g_vlink_memo_lock = OS_UNFAIR_LOCK_INIT;", block)
        self.assertIn("NSMapTable<NSString *, NSNumber *> *g_vlink_memo", block)
        self.assertIn("[NSMapTable weakToStrongObjectsMapTable]", block)
        self.assertIn("os_unfair_lock_lock(&g_vlink_memo_lock)", fn)
        self.assertIn("os_unfair_lock_unlock(&g_vlink_memo_lock)", fn)
        self.assertLess(fn.index("if (air.length)"), fn.index("objectForKey:air"))
        self.assertLess(fn.index("[refs isKindOfClass:[NSArray class]]"), fn.index("[g_vlink_memo setObject:"))
        self.assertLess(fn.index("xlate_vrefs(air.UTF8String"), fn.index("[g_vlink_memo setObject:"))

    def test_compiled_memo_behavior(self):
        harness = r'''
#import <Foundation/Foundation.h>
#import <os/lock.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef int (*nvmtl_vrefs_fn)(const char *, uint8_t **, size_t *, char *, size_t);
static nvmtl_vrefs_fn xlate_vrefs;
static void (*xlate_free)(uint8_t *, size_t);
static int g_ready = 1;
static int g_vrefs_calls, g_free_calls, g_vrefs_result = 0;
static const char *g_vrefs_json = "[\"fn\"]";
static int g_air_strict;
static int nvmtl_air_strict_enabled(void) { return g_air_strict; }
static int nvmtl_xlate_ready(void) { return g_ready; }
static int fake_vrefs(const char *air, uint8_t **out, size_t *len, char *err, size_t errlen) {
    (void)air;
    g_vrefs_calls++;
    if (g_vrefs_result) { if (err && errlen) err[0] = 'e'; return g_vrefs_result; }
    size_t n = strlen(g_vrefs_json);
    uint8_t *buf = malloc(n ? n : 1);
    if (!buf) return -1;
    if (n) memcpy(buf, g_vrefs_json, n);
    *out = buf; *len = n;
    return 0;
}
static void fake_free(uint8_t *out, size_t len) { (void)len; g_free_calls++; free(out); }
''' + self.block + r'''
static int errors;
static void check(int ok, const char *name) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", name); errors++; }
}
static void reset(void) {
    g_vlink_memo = nil;
    g_vrefs_calls = g_free_calls = 0;
    g_ready = 1; g_vrefs_result = 0;
    g_vrefs_json = "[\"fn\"]";
    xlate_vrefs = fake_vrefs;
    xlate_free = fake_free;
}
int main(void) { @autoreleasepool {
    reset();
    NSString *hit = [NSString stringWithFormat:@"air-hit-%d", 1];
    check(nvmtl_needs_visible_link(hit, @"visible function reference"), "definite yes first call");
    check(nvmtl_needs_visible_link(hit, @"visible function reference"), "definite yes repeat call");
    check(g_vrefs_calls == 1 && g_free_calls == 1, "definite yes translator invoked once");

    reset();
    g_vrefs_json = "[]";
    NSString *empty = [NSString stringWithFormat:@"air-empty-%d", 2];
    check(!nvmtl_needs_visible_link(empty, @"visible function reference"), "definite no ignores why fallback");
    check(!nvmtl_needs_visible_link(empty, @"visible function reference"), "definite no repeat");
    check(g_vrefs_calls == 1 && g_free_calls == 1, "definite no translator invoked once");

    reset();
    g_vrefs_result = -7;
    NSString *err = [NSString stringWithFormat:@"air-error-%d", 3];
    check(nvmtl_needs_visible_link(err, @"visible function reference"), "error falls back to why");
    check(g_vrefs_calls == 1, "error did not cache");
    check(nvmtl_needs_visible_link(err, @"visible function reference"), "error retried");
    check(g_vrefs_calls == 2, "error retry invoked translator again");
    g_vrefs_result = 0; g_vrefs_json = "[]";
    check(!nvmtl_needs_visible_link(err, @"visible function reference"), "translator later succeeds");
    check(g_vrefs_calls == 3, "definite answer after error stored");
    check(!nvmtl_needs_visible_link(err, @"visible function reference"), "stored answer reused");
    check(g_vrefs_calls == 3, "no translator call after definite store");

    reset();
    g_vrefs_json = "not-json";
    NSString *bad = [NSString stringWithFormat:@"air-bad-%d", 4];
    check(!nvmtl_needs_visible_link(bad, nil), "unparsable JSON falls back");
    check(g_vrefs_calls == 1, "unparsable JSON not cached");
    check(!nvmtl_needs_visible_link(bad, nil), "unparsable JSON retried");
    check(g_vrefs_calls == 2, "unparsable JSON invokes translator again");
    g_vrefs_json = "[\"a\"]";
    check(nvmtl_needs_visible_link(bad, nil), "later valid JSON definite yes");
    check(g_vrefs_calls == 3 && nvmtl_needs_visible_link(bad, nil), "valid JSON cached");
    check(g_vrefs_calls == 3, "valid JSON translator invoked once");

    reset();
    g_ready = 0;
    NSString *unavail = [NSString stringWithFormat:@"air-unavailable-%d", 5];
    check(nvmtl_needs_visible_link(unavail, @"visible function reference"), "unavailable translator falls back");
    check(g_vrefs_calls == 0, "unavailable translator not called");
    g_ready = 1; g_vrefs_json = "[]";
    check(!nvmtl_needs_visible_link(unavail, @"visible function reference"), "later ready translator answers");
    check(g_vrefs_calls == 1, "unavailable fallback was not cached");
    check(!nvmtl_needs_visible_link(unavail, @"visible function reference") && g_vrefs_calls == 1,
          "later definite answer cached");

    reset();
    xlate_vrefs = NULL;
    NSString *nosym = [NSString stringWithFormat:@"air-nosym-%d", 6];
    check(nvmtl_needs_visible_link(nosym, @"visible function reference"), "missing symbol falls back");
    check(g_vrefs_calls == 0, "missing symbol not called");
    xlate_vrefs = fake_vrefs; g_vrefs_json = "[]";
    check(!nvmtl_needs_visible_link(nosym, @"visible function reference"), "symbol later answers");
    check(g_vrefs_calls == 1, "missing-symbol fallback was not cached");

    reset();
    check(!nvmtl_needs_visible_link(@"", nil), "empty AIR bypasses memo and returns no");
    check(nvmtl_needs_visible_link(@"", @"visible function reference"), "empty AIR uses why fallback");
    check(g_vrefs_calls == 0, "empty AIR never invokes translator");
    check(g_vlink_memo == nil || g_vlink_memo.count == 0, "empty AIR never inserted into memo");
    check(nvmtl_needs_visible_link(nil, @"visible function reference"), "nil AIR uses why fallback");
    check(g_vrefs_calls == 0, "nil AIR never invokes translator");
    check(g_vlink_memo == nil || g_vlink_memo.count == 0, "nil AIR never inserted into memo");
    return errors ? 1 : 0;
} }
'''
        compile_objc(self, harness, "vlink_memo")


class SurfaceKeepTests(unittest.TestCase):
    HEADER = PLUGIN / "nvmtl_surface_keep.h"

    def test_pure_policy_compile(self):
        harness = r'''
#include <stdio.h>
#include <stdint.h>
#include "nvmtl_surface_keep.h"
static int errors;
static void check(int ok, const char *name) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", name); errors++; }
}
int main(void) {
    check(nvmtl_surface_keep_grace_ms(NULL) == 500, "absent -> 500 ms");
    check(nvmtl_surface_keep_grace_ms("") == 500, "empty -> 500 ms");
    check(nvmtl_surface_keep_grace_ms("0") == 0, "zero is the kill switch");
    check(nvmtl_surface_keep_grace_ms("1") == 1, "one ms");
    check(nvmtl_surface_keep_grace_ms("5000") == 5000, "max accepted");
    check(nvmtl_surface_keep_grace_ms("5001") == 5000, "over max clamps");
    check(nvmtl_surface_keep_grace_ms("999999999") == 5000, "huge clamps");
    check(nvmtl_surface_keep_grace_ms("abc") == 500, "invalid -> default");
    check(nvmtl_surface_keep_grace_ms("12x") == 500, "trailing garbage -> default");
    check(nvmtl_surface_keep_grace_ms("-1") == 500, "negative -> default");
    check(nvmtl_surface_keep_grace_ns("2") == 2000000ull, "ns conversion");

    uint64_t stamp = 0;
    check(nvmtl_surface_keep_observe(1000, 1000000, &stamp, 1) == NVMTL_SURF_KEEP_HOLD &&
          stamp == 0, "external reference pins and clears stamp");
    stamp = 123;
    check(nvmtl_surface_keep_observe(1000, 1000000, &stamp, 1) == NVMTL_SURF_KEEP_HOLD &&
          stamp == 0, "external reference clears old grace");
    check(nvmtl_surface_keep_observe(1000, 0, &stamp, 0) == NVMTL_SURF_KEEP_EVICT,
          "grace=0 evicts immediately");
    stamp = 0;
    check(nvmtl_surface_keep_observe(1000, 1000000, &stamp, 0) == NVMTL_SURF_KEEP_HOLD &&
          stamp == 1000, "first unreferenced observation starts grace");
    check(nvmtl_surface_keep_observe(999999, 1000000, &stamp, 0) == NVMTL_SURF_KEEP_HOLD,
          "inside grace holds");
    check(nvmtl_surface_keep_observe(1001000, 1000000, &stamp, 0) == NVMTL_SURF_KEEP_EVICT,
          "at grace expiry evicts");
    stamp = 2000;
    check(nvmtl_surface_keep_observe(1000, 1000000, &stamp, 0) == NVMTL_SURF_KEEP_HOLD,
          "clock rollback holds rather than evicting early");
    stamp = 0;
    check(nvmtl_surface_keep_observe(0, 1000000, &stamp, 0) == NVMTL_SURF_KEEP_HOLD &&
          stamp == 1, "zero now still starts a usable stamp");

    check(!nvmtl_surface_keep_over_cap(128, 0, NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES,
                                       NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES), "128 entries at default cap");
    check(nvmtl_surface_keep_over_cap(129, 0, NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES,
                                      NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES), "129 entries over default cap");
    check(!nvmtl_surface_keep_over_cap(0, 512ull * 1024 * 1024, NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES,
                                       NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES), "512 MiB at default cap");
    check(nvmtl_surface_keep_over_cap(0, 512ull * 1024 * 1024 + 1, NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES,
                                      NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES), "over 512 MiB");

    // Item 229: non-WindowServer processes keep the historical 64 / 256 MiB default; per-root byte sum.
    check(nvmtl_surface_keep_max_entries_proc(NULL, 0) == 64u, "app default entries");
    check(nvmtl_surface_keep_max_bytes_proc(NULL, 0) == 256ull * 1024 * 1024, "app default bytes");
    check(nvmtl_surface_keep_max_entries_proc(NULL, 1) == 128u, "ws default entries");
    check(nvmtl_surface_keep_max_bytes_proc(NULL, 1) == 512ull * 1024 * 1024, "ws default bytes");
    uint64_t roots[4] = {16ull * 1024 * 1024, 16ull * 1024 * 1024, 16ull * 1024 * 1024, 16ull * 1024 * 1024};
    check(nvmtl_surface_keep_sum_bytes(roots, 4) == 64ull * 1024 * 1024, "per-root byte sum");
    check(nvmtl_surface_keep_sub_bytes(64ull * 1024 * 1024, 16ull * 1024 * 1024) == 48ull * 1024 * 1024,
          "eviction subtracts the root's bytes");
    check(nvmtl_surface_keep_sub_bytes(1, 2) == 0, "saturating subtraction");

    uint64_t tstamp = 123, tused = 7;
    nvmtl_surface_keep_touch(4242, &tstamp, &tused);
    check(tstamp == 0 && tused == 4242, "cache hit clears grace and refreshes LRU");
    nvmtl_surface_keep_touch(9, NULL, NULL);   // null-tolerant, nothing to update
    return errors ? 1 : 0;
}
'''
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        src = Path(temp.name) / "keep.c"
        exe = Path(temp.name) / "keep"
        src.write_text(harness)
        result = subprocess.run([
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I" + str(PLUGIN), str(src), "-o", str(exe),
        ], capture_output=True, text=True, timeout=90)
        if result.returncode:
            raise RuntimeError(result.stderr)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        if run.returncode:
            raise RuntimeError(run.stderr or run.stdout)

    def test_cache_hit_touch_prevents_grace_eviction(self):
        harness = r'''
#include <stdio.h>
#include <stdint.h>
#include "nvmtl_surface_keep.h"
static int errors;
static void check(int ok, const char *name) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", name); errors++; }
}
int main(void) {
    const uint64_t ms = 1000000ull, grace = 500ull * ms;
    uint64_t stamp = 0, used = 0;

    nvmtl_surface_keep_touch(100 * ms, &stamp, &used);
    check(stamp == 0 && used == 100 * ms, "hit records use");
    check(nvmtl_surface_keep_observe(600 * ms, grace, &stamp, 0) == NVMTL_SURF_KEEP_HOLD,
          "unreferenced observation starts the countdown");

    // A cache hit at 1000 ms must clear the countdown another insert started, so the old
    // 1100 ms deadline cannot evict an actively used backing.
    nvmtl_surface_keep_touch(1000 * ms, &stamp, &used);
    check(stamp == 0 && used == 1000 * ms, "cache hit refreshes LRU");
    check(nvmtl_surface_keep_observe(1100 * ms, grace, &stamp, 0) == NVMTL_SURF_KEEP_HOLD,
          "active hit survives the pre-refresh deadline");
    check(nvmtl_surface_keep_observe(1601 * ms, grace, &stamp, 0) == NVMTL_SURF_KEEP_EVICT,
          "a backing with no later hit still leaves after the refreshed grace");

    uint64_t idle = 0;
    check(nvmtl_surface_keep_observe(2000 * ms, grace, &idle, 0) == NVMTL_SURF_KEEP_HOLD,
          "truly idle backing gets its grace window");
    check(nvmtl_surface_keep_observe(2500 * ms, grace, &idle, 0) == NVMTL_SURF_KEEP_EVICT,
          "truly idle backing is still evicted");
    return errors ? 1 : 0;
}
'''
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        src = Path(temp.name) / "keep_touch.c"
        exe = Path(temp.name) / "keep_touch"
        src.write_text(harness)
        result = subprocess.run([
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I" + str(PLUGIN), str(src), "-o", str(exe),
        ], capture_output=True, text=True, timeout=90)
        if result.returncode:
            raise RuntimeError(result.stderr)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        if run.returncode:
            raise RuntimeError(run.stderr or run.stdout)

    def test_cache_hit_touches_backing_before_alias_return(self):
        source = (PLUGIN / "NVMTLDevice.m").read_text()
        hit = function(source, "if (backing && !backing->_vramOn) {")
        self.assertIn("nvmtl_surface_keep_touch(", hit)
        self.assertIn("nvmtl_surface_keep_now()", hit)
        self.assertIn("&backing->_surfKeepStamp", hit)
        self.assertIn("&backing->_surfKeepUsed", hit)
        self.assertLess(hit.index("nvmtl_surface_keep_touch("), hit.index("return alias;"))

    def test_production_keep_uses_bounded_grace_and_caps(self):
        source = (PLUGIN / "NVMTLDevice.m").read_text()
        keep = function(source, "static void nvmtl_surface_keep(id dev, NSString *key, NVMTLTexture *t) {")
        self.assertIn("nvmtl_surface_keep_observe(now, grace", keep)
        self.assertIn("NVMTL_SURF_KEEP_GRACE_MS", source)
        self.assertIn("nvmtl_surface_keep_over_cap", keep)
        self.assertIn("NVMTL_SURF_KEEP_MAX_ENTRIES", self.HEADER.read_text())
        self.assertIn("NVMTL_SURF_KEEP_MAX_BYTES", self.HEADER.read_text())
        self.assertIn("_surfKeepBytes", keep)
        self.assertIn("_surfKeepUsed", keep)
        self.assertNotIn("if (!b->_surf || CFGetRetainCount(b->_surf) <= 1) [keep removeObjectForKey:k];", keep)
        epoch = function(source, "static void nvmtl_surface_cache_epoch_sync(id dev, NSMapTable *cache) {")
        self.assertIn("[keep removeAllObjects]", epoch)
        self.assertIn("nvmtl_surface_keep_is_external(keep, b)", keep)
        self.assertIn("nvmtl_surface_keep_internal_refs(keep, b->_surf)", source)

    def test_keep_byte_budget_sums_every_root_backing(self):
        # Item 229: each keep entry owns its own Host Bo / image. The byte budget must sum per entry
        # (never deduplicate by IOSurfaceID/plane) and the defaults must be scoped to WindowServer.
        source = (PLUGIN / "NVMTLDevice.m").read_text()
        header = self.HEADER.read_text()
        keep = function(source, "static void nvmtl_surface_keep(id dev, NSString *key, NVMTLTexture *t) {")
        self.assertIn("nvmtl_surface_keep_total_bytes(keep)", keep)
        self.assertIn("nvmtl_surface_keep_sub_bytes(bytes, b->_surfKeepBytes)", keep)
        self.assertNotIn("nvmtl_surface_keep_acct", keep)
        self.assertNotIn("nvmtl_surface_keep_acct", header)
        self.assertNotIn("nvmtl_surface_keep_uid", header)
        total = function(source, "static uint64_t nvmtl_surface_keep_total_bytes(NSDictionary *keep) {")
        self.assertIn("bytes += b->_surfKeepBytes;", total)
        self.assertNotIn("IOSurfaceGetID", total)
        caps = function(source, "static nvmtl_surface_keep_limits nvmtl_surface_keep_caps(void) {")
        self.assertIn('strcmp(pn, "WindowServer")', caps)
        self.assertIn("nvmtl_surface_keep_max_entries_proc(", caps)
        self.assertIn("nvmtl_surface_keep_max_bytes_proc(", caps)
        self.assertIn("NVMTL_SURF_KEEP_APP_MAX_ENTRIES", header)
        self.assertIn("NVMTL_SURF_KEEP_APP_MAX_BYTES", header)

    # ---- Wave 9A (W9-WS): shared root backing, retired-backing bytes, lock scope ----
    def test_keep_size_accounts_retired_backings(self):
        source = (PLUGIN / "NVMTLDevice.m").read_text()
        size = function(source, "static uint64_t nvmtl_surface_keep_size(NVMTLTexture *t) {")
        self.assertIn("IOSurfaceGetAllocSize", size)
        self.assertIn("_hostBuf.size", size)
        self.assertIn("_vramBuf.size", size)
        self.assertIn("_retiredBytes", size)
        self.assertIn("nvmtl_surface_keep_root_bytes(", size)
        self.assertIn("static inline uint64_t nvmtl_surface_keep_root_bytes(", self.HEADER.read_text())
        self.assertIn("static inline uint64_t nvmtl_surface_keep_retired_bytes(", self.HEADER.read_text())

    def test_upgrade_accounts_retired_bytes_and_is_locked(self):
        source = (PLUGIN / "NVMTLDevice.m").read_text()
        upgrade = function(source, "static void nvmtl_surface_upgrade_root_locked(NVMTLTexture *r) {")
        self.assertIn("nvmtl_surface_keep_retired_bytes(", upgrade)
        self.assertIn("__atomic_fetch_add(&r->_retiredBytes", upgrade)
        self.assertIn("r->_surfKeepBytes = nvmtl_surface_keep_size(r);", upgrade)
        self.assertIn("r->_ssGrantGen = 0;", upgrade)
        self.assertIn("@synchronized (dev)", upgrade)
        # The image/buffer swap (and the keep-budget refresh) run inside the device critical section.
        self.assertIn("@synchronized (dev) { commit(); }", upgrade)

    def test_new_surface_shares_one_root_per_iosurface_plane(self):
        source = (PLUGIN / "NVMTLDevice.m").read_text()
        method = function(source, "- (id<MTLTexture>)nvmtlNewSurfaceTexture:")
        self.assertIn("nvmtl_surface_root_share_on()", method)
        self.assertIn("NVMTL_SURF_ROOT_SHARE_ENV", source)
        # root-map lookup runs before a dedicated root is created
        self.assertLess(method.index("nvmtl_surface_root_find(self, &rootReq)"),
                        method.index("nvmtl_surface_make_root(self,"))
        # a shared/vram-hosted root is aliased, never a second keep entry
        self.assertIn("nvmtl_surface_make_alias(", method)
        self.assertIn("[cache setObject:sharedRoot forKey:key]", method)
        self.assertIn("if (key && (!t->_vramOn || rootShare)) [cache setObject:t forKey:key];", source)
        self.assertIn("if (key && !t->_vramOn) nvmtl_surface_keep(dev, key, t);", source)
        self.assertNotIn("nvmtl_surface_keep(self, key, sharedRoot)", method)
        # epoch gate still precedes the variant-cache lookup
        sync_at = method.index("if (surf) nvmtl_surface_cache_epoch_sync(self, cache);")
        lookup_at = method.index("[cache objectForKey:key]")
        self.assertLess(sync_at, lookup_at)

    def test_epoch_sync_clears_shared_root_map(self):
        source = (PLUGIN / "NVMTLDevice.m").read_text()
        epoch = function(source, "static void nvmtl_surface_cache_epoch_sync(id dev, NSMapTable *cache) {")
        self.assertIn("nvmtl_surface_roots_key", epoch)
        self.assertIn("[roots removeAllObjects]", epoch)

    def test_descriptor_alias_reports_own_descriptor(self):
        objects = (PLUGIN / "NVMTLObjects.m").read_text()
        for signature in ("- (MTLStorageMode)storageMode { NVMTLTexture *r",
                          "- (BOOL)isFramebufferOnly {",
                          "- (MTLCPUCacheMode)cpuCacheMode { NVMTLTexture *r",
                          "- (MTLHazardTrackingMode)hazardTrackingMode { NVMTLTexture *r",
                          "- (MTLTextureUsage)usage { if (_ownDesc)",
                          "- (BOOL)isDrawable {"):
            body = function(objects, signature)
            self.assertIn("_ownDesc", body, f"{signature} must honor the descriptor alias")
        self.assertIn("BOOL _ownDesc;", (PLUGIN / "NVMTLObjects.h").read_text())

    def test_root_share_pure_policy_compile(self):
        harness = r'''
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "nvmtl_surface_keep.h"
static int errors;
static void check(int ok, const char *name) { if (!ok) { fprintf(stderr, "FAIL: %s\n", name); errors++; } }
static nvmtl_surface_root_info info(uint32_t sid, uint32_t plane, uint32_t vkf, uint32_t bpp,
                                    uint32_t w, uint32_t h, uint32_t usage, int storage) {
    nvmtl_surface_root_info r; memset(&r, 0, sizeof r);
    r.surface_id = sid; r.plane = plane; r.width = w; r.height = h;
    r.surface_pixel_format = 0x42475241u; r.bytes_per_row = (uint64_t)w * 4u; r.alloc_size = (uint64_t)w * 4u * h;
    r.vk_format = vkf; r.bpp = bpp; r.mtl_type = 2; r.mips = 1; r.layers = 1; r.usage = usage;
    r.has_image = 1; r.storage = storage ? 1 : 0;
    return r;
}
int main(void) {
    check(nvmtl_surface_root_share_parse_env(NULL) == 1, "default on");
    check(nvmtl_surface_root_share_parse_env("0") == 0, "0 off");
    check(nvmtl_surface_root_share_parse_env("OFF") == 0, "OFF off");
    check(nvmtl_surface_root_share_enabled(0, NULL) == 0, "hotpath off disables");
    nvmtl_surface_root_info root = info(7, 0, 44u, 4u, 256u, 128u, 1u, 0), req = root;
    check(nvmtl_surface_root_compatible(&root, &req) == 1, "exact match shares");
    req.width = 257; check(nvmtl_surface_root_compatible(&root, &req) == 0, "dimension mismatch splits");
    req = root; req.vk_format = 37u; check(nvmtl_surface_root_compatible(&root, &req) == 0, "non-twin format splits");
    req = root; req.vk_format = 50u; check(nvmtl_surface_root_compatible(&root, &req) == 1, "sRGB twin read view shares");
    req = root; req.usage = 1u | NVMTL_SURF_ROOT_USAGE_SHADER_WRITE;
    check(nvmtl_surface_root_compatible(&root, &req) == 0, "write on non-storage splits");
    check(nvmtl_surface_keep_root_bytes(16u, 0u, 0u, 16u) == 32u, "retired bytes added");
    return errors ? 1 : 0;
}
'''
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        src = Path(temp.name) / "rootshare.c"
        exe = Path(temp.name) / "rootshare"
        src.write_text(harness)
        result = subprocess.run([
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I" + str(PLUGIN), str(src), "-o", str(exe),
        ], capture_output=True, text=True, timeout=90)
        if result.returncode:
            raise RuntimeError(result.stderr)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        if run.returncode:
            raise RuntimeError(run.stderr or run.stdout)


class WsProfileSnapshotTests(unittest.TestCase):
    SCRIPT = ROOT / "tools/bench/ws_profile_snapshot.sh"

    def run_with_stubs(self, args, non_root_euid=None):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        bindir = Path(temp.name) / "bin"
        bindir.mkdir()
        marker = Path(temp.name) / "called"
        for name in ("sysctl", "top", "ps", "sample", "date", "sed", "grep", "id", "uname"):
            stub = bindir / name
            stub.write_text("#!/bin/sh\ntouch \"$WS_TEST_MARKER\"\nexit 99\n")
            stub.chmod(0o755)
        env = dict(os.environ)
        env["PATH"] = str(bindir) + os.pathsep + env.get("PATH", "/usr/bin:/bin")
        env["WS_TEST_MARKER"] = str(marker)
        if non_root_euid is not None:
            env["EUID"] = str(non_root_euid)
        result = subprocess.run(["bash", str(self.SCRIPT)] + list(args),
                                capture_output=True, text=True, env=env, timeout=30)
        return result, marker.exists()

    def test_syntax(self):
        result = subprocess.run(["bash", "-n", str(self.SCRIPT)], capture_output=True,
                                text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_dry_run_makes_zero_external_calls(self):
        result, called = self.run_with_stubs(["--dry-run"])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(called, "dry-run must not invoke any external command")
        self.assertIn("sysctl -a", result.stdout)
        self.assertIn("top -l", result.stdout)
        self.assertIn("ps -axo", result.stdout)
        self.assertIn("sample WindowServer", result.stdout)

    def test_dry_run_duration_and_sample_plan(self):
        result, called = self.run_with_stubs(["--dry-run", "--duration", "7", "--with-sample"])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(called)
        self.assertIn("duration=7s with_sample=1", result.stdout)
        self.assertIn("sample WindowServer 7", result.stdout)
        self.assertIn("top -l 2 -s 7", result.stdout)

    def test_invalid_duration_rejected_offline(self):
        for bad in ("0", "-1", "abc", ""):
            result, called = self.run_with_stubs(["--dry-run", "--duration", bad])
            self.assertNotEqual(result.returncode, 0, bad)
            self.assertFalse(called, bad)
        result, called = self.run_with_stubs(["--dry-run", "--duration"])
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(called)

    def test_help_is_builtin_only(self):
        result, called = self.run_with_stubs(["--help"])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(called)
        self.assertIn("Usage:", result.stdout)
        self.assertIn("--with-sample", result.stdout)


if __name__ == "__main__":
    unittest.main()
