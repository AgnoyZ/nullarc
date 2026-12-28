/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_present_window_attach.h - W13-NM2 (Item 244) drawable/CAMetalLayer
 * window-attachment classification for the opt-in native present gate.
 *
 * Shared by NVMTLObjects.m (driver) and
 * tests/test_wave13_nm2_window_attach.m (offline CPU simulation). Header-only
 * static helpers so the exact production logic is exercised offline with zero
 * Metal/GPU calls and without linking AppKit into the driver bundle.
 *
 * The offline simulation may compile with NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS
 * to inject pure-CPU fake objects and environment queries (main-thread predicate,
 * process name, AppKit class/NSApp state, and the CGWindowList fallback data).
 * Production builds never define that macro; the classification flow below is
 * shared verbatim and no production ABI or behavior changes.
 *
 * Classification order (first match wins):
 *   1. WindowServer: owns the display; its CAMetalDrawables are window-attached.
 *   2. QuartzCore layer tree: the layer has a superlayer, or a layer delegate
 *      (typically an NSView) reports a non-nil -window. The delegate/window read
 *      is AppKit main-thread state and is only performed on the main thread.
 *   3. AppKit first-frame ownership: after [window orderFront:] returns, before
 *      the first runloop turn, the layer is not yet inserted into the window's
 *      CA layer tree (superlayer == nil, delegate == nil) and WindowServer has
 *      not listed the window yet, but the owning NSView already returns the
 *      layer from -[NSView layer] and is reachable from [NSApp windows]. This is
 *      only queried when AppKit is already initialized (NSApp != nil) and on the
 *      main thread. When NSApp exists it is authoritative: a standalone offscreen
 *      CAMetalLayer in a process that happens to own an unrelated window is NOT
 *      classified as window-attached.
 *   4. Non-AppKit host fallback: only when AppKit has no initialized NSApp, ask
 *      WindowServer whether this process owns an on-screen window. A pure CLI
 *      headless process owns no window, so this stays 0.
 */
#pragma once
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Offline simulation injection surface. Declarations and call sites below are
 * compiled only into the simulation test (never into the driver bundle). */
#ifdef NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS
int nvmtl_present_test_on_main_thread(void);
const char *nvmtl_present_test_progname(void);
Class nvmtl_present_test_lookup_class(const char *name);
id nvmtl_present_test_nsapp(void);
int nvmtl_present_test_cg_window_list_available(void);
int nvmtl_present_test_cg_window_list_count(void);
int nvmtl_present_test_cg_window_owner_pid(int index);
#endif

/* Main-thread predicate. AppKit NSView/NSWindow state may only be read on the main thread;
 * presentDrawable: is normally called there, and the completion path uses the cached result. */
static inline int nvmtl_present_on_main_thread(void)
{
#ifdef NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS
    return nvmtl_present_test_on_main_thread() ? 1 : 0;
#else
    return pthread_main_np() != 0;
#endif
}

static inline const char *nvmtl_present_progname(void)
{
#ifdef NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS
    return nvmtl_present_test_progname();
#else
    return getprogname();
#endif
}

static inline Class nvmtl_present_lookup_class(const char *name)
{
#ifdef NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS
    return nvmtl_present_test_lookup_class(name);
#else
    return objc_getClass(name);
#endif
}

static inline id nvmtl_present_current_nsapp(void)
{
#ifdef NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS
    return nvmtl_present_test_nsapp();
#else
    void *slot = dlsym(RTLD_DEFAULT, "NSApp");
    if (!slot) return nil;
    return (__bridge id)__atomic_load_n((void * const *)slot, __ATOMIC_ACQUIRE);
#endif
}

static inline id nvmtl_present_drawable_layer(id drawable)
{
    if (!drawable) return nil;
    SEL sel_layer = sel_registerName("layer");
    if (![drawable respondsToSelector:sel_layer]) return nil;
    return ((id(*)(id, SEL))objc_msgSend)(drawable, sel_layer);
}

static inline id nvmtl_present_msg_id(id obj, const char *name)
{
    if (!obj) return nil;
    SEL sel = sel_registerName(name);
    if (![obj respondsToSelector:sel]) return nil;
    return ((id(*)(id, SEL))objc_msgSend)(obj, sel);
}

static inline int nvmtl_present_msg_bool(id obj, const char *name, int *out)
{
    if (!obj) return 0;
    SEL sel = sel_registerName(name);
    if (![obj respondsToSelector:sel]) return 0;
    if (out) *out = ((BOOL(*)(id, SEL))objc_msgSend)(obj, sel) ? 1 : 0;
    return 1;
}

static inline long nvmtl_present_msg_long(id obj, const char *name)
{
    if (!obj) return 0;
    SEL sel = sel_registerName(name);
    if (![obj respondsToSelector:sel]) return 0;
    return ((long(*)(id, SEL))objc_msgSend)(obj, sel);
}

/* Fast path 2: superlayer chain / delegate NSView window. */
static inline int nvmtl_present_layer_in_view_tree(id layer)
{
    if (!layer) return 0;
    id cur = layer;
    for (int depth = 0; cur && depth < 64; depth++) {
        if (nvmtl_present_on_main_thread()) {
            id del = nvmtl_present_msg_id(cur, "delegate");
            if (del) {
                id win = nvmtl_present_msg_id(del, "window");
                if (win) return 1;
            }
        }
        SEL sel_sup = sel_registerName("superlayer");
        if (![cur respondsToSelector:sel_sup]) break;
        cur = ((id(*)(id, SEL))objc_msgSend)(cur, sel_sup);
        if (cur) return 1; /* any superlayer: the layer is hosted in a layer/view hierarchy */
    }
    return 0;
}

/* Recursive NSView subtree search for the view that owns `layer` via -[NSView layer].
 * Only called on the main thread while NSApp exists. */
static inline int nvmtl_present_view_holds_layer(id view, id layer, int depth)
{
    if (!view || !layer || depth > 64) return 0;
    id view_layer = nvmtl_present_msg_id(view, "layer");
    if (view_layer && view_layer == layer) return 1;
    id subs = nvmtl_present_msg_id(view, "subviews");
    if (!subs) return 0;
    SEL sel_count = sel_registerName("count");
    SEL sel_at = sel_registerName("objectAtIndex:");
    if (![subs respondsToSelector:sel_count] || ![subs respondsToSelector:sel_at]) return 0;
    NSUInteger n = ((NSUInteger(*)(id, SEL))objc_msgSend)(subs, sel_count);
    if (n > 4096u) n = 4096u;
    for (NSUInteger i = 0; i < n; i++) {
        id sub = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(subs, sel_at, i);
        if (nvmtl_present_view_holds_layer(sub, layer, depth + 1)) return 1;
    }
    return 0;
}

/* Fast path 3: NSApp window/NSView ownership.
 * Returns 1 = held by a view in a live/ordered NSWindow, 0 = NSApp exists and does not hold it
 * (authoritative; also returned off the main thread where AppKit must not be queried),
 * -1 = AppKit has no initialized NSApp in this process. */
static inline int nvmtl_present_appkit_windows_hold_layer(id layer)
{
    if (!layer) return 0;
    if (nvmtl_present_lookup_class("NSApplication") == Nil) return -1; /* AppKit not loaded */
    id app = nvmtl_present_current_nsapp();
    if (!app) return -1; /* NSApplication not initialized: never initialize AppKit from here */
    if (!nvmtl_present_on_main_thread()) return 0; /* AppKit UI is main-thread only: fail closed */
    id windows = nvmtl_present_msg_id(app, "windows");
    if (!windows) return 0;
    SEL sel_count = sel_registerName("count");
    SEL sel_at = sel_registerName("objectAtIndex:");
    if (![windows respondsToSelector:sel_count] || ![windows respondsToSelector:sel_at]) return 0;
    NSUInteger n = ((NSUInteger(*)(id, SEL))objc_msgSend)(windows, sel_count);
    if (n > 4096u) n = 4096u;
    for (NSUInteger i = 0; i < n; i++) {
        id win = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(windows, sel_at, i);
        if (!win) continue;
        int visible = 0;
        (void)nvmtl_present_msg_bool(win, "isVisible", &visible);
        const long wn = nvmtl_present_msg_long(win, "windowNumber");
        if (!visible && wn <= 0) continue; /* not ordered on screen yet */
        id root = nvmtl_present_msg_id(win, "contentView");
        if (root && nvmtl_present_view_holds_layer(root, layer, 0)) return 1;
    }
    return 0;
}

/* Fast path 4: non-AppKit host fallback, process-wide on-screen window list.
 * Returns 1 only when an on-screen window belongs to this process. */
static inline int nvmtl_present_cg_window_list_owns_current_process(void)
{
#ifdef NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS
    if (!nvmtl_present_test_cg_window_list_available()) return 0;
    const int n = nvmtl_present_test_cg_window_list_count();
    if (n <= 0) return 0;
    const int me = (int)getpid();
    for (int i = 0; i < n; i++) {
        if (nvmtl_present_test_cg_window_owner_pid(i) == me) return 1;
    }
    return 0;
#else
    typedef CFArrayRef (*nv_cg_window_list_fn)(uint32_t, uint32_t);
    nv_cg_window_list_fn list_fn = (nv_cg_window_list_fn)dlsym(RTLD_DEFAULT, "CGWindowListCopyWindowInfo");
    if (!list_fn) return 0;
    CFArrayRef arr = list_fn(1u, 0u); /* kCGWindowListOptionOnScreenOnly */
    if (!arr) return 0;
    const void *pid_sym = dlsym(RTLD_DEFAULT, "kCGWindowOwnerPID");
    CFStringRef key_pid = pid_sym ? *(const CFStringRef *)pid_sym : NULL;
    int owns_window = 0;
    if (key_pid) {
        const CFIndex n = CFArrayGetCount(arr);
        const int me = (int)getpid();
        for (CFIndex i = 0; i < n && !owns_window; i++) {
            CFDictionaryRef wd = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
            if (!wd) continue;
            CFTypeRef v = CFDictionaryGetValue(wd, key_pid);
            int owner_pid = 0;
            if (v && CFGetTypeID(v) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &owner_pid) && owner_pid == me)
                owns_window = 1;
        }
    }
    CFRelease(arr);
    return owns_window;
#endif
}

/* Classify a specific CAMetalLayer (or nil) as window-attached or headless/offscreen. */
static inline int nvmtl_present_layer_window_attached(id layer)
{
    if (!layer) return 0;
    /* Fast path 1: WindowServer owns the display and cannot query its own window list without a
     * recursive round-trip; its CAMetalDrawables are by construction display/window attached. */
    const char *pn = nvmtl_present_progname();
    if (pn && strcmp(pn, "WindowServer") == 0) return 1;
    /* Fast path 2: superlayer chain / delegate NSView with a window. */
    if (nvmtl_present_layer_in_view_tree(layer)) return 1;
    /* Fast path 3: NSApp window/NSView ownership (first frame before the layer tree exists). */
    const int app_holds = nvmtl_present_appkit_windows_hold_layer(layer);
    if (app_holds > 0) return 1;
    if (app_holds == 0) return 0; /* NSApp exists: authoritative per-layer result; never widen it */
    /* Fast path 4: no initialized AppKit (non-AppKit host): process-wide on-screen window list. */
    return nvmtl_present_cg_window_list_owns_current_process();
}

static inline int nvmtl_present_drawable_window_attached(id drawable)
{
    return nvmtl_present_layer_window_attached(nvmtl_present_drawable_layer(drawable));
}
