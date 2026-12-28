/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_wave13_nm2_window_attach_real_window.m - W13-NM2 (Item 244)
 * EXPLICITLY AUTHORIZED MANUAL AppKit/QuartzCore real-window module.
 *
 * This module retains the original real NSWindow/NSView/CAMetalLayer
 * scenarios. It is built as a dynamic module (never an executable payload)
 * and is loaded only by tests/test_wave13_nm2_window_attach_manual.c, a
 * libSystem-only launcher, after the exact --i-authorize-real-window-test
 * token is confirmed. The module repeats the token check before touching
 * AppKit. It is built and wired only for the manual Makefile target
 * (test-wave13-nm2-real-window-manual) and is NEVER built or executed by the
 * default target, test-wave13-nm2, NATIVE_METAL_ALL_TARGETS, or CI.
 *
 * Do not run this payload on a host without explicit owner authorization: it
 * initializes AppKit and QuartzCore and connects to WindowServer.
 *
 * Replicates the Wave 12B Gate S2-4c --windowed sequence (NSWindow + NSView
 * with wantsLayer/layer = CAMetalLayer + orderFront:) WITHOUT creating a Metal
 * device or drawable and with zero GPU submissions. Covers:
 *   a) standalone headless CAMetalLayer (no NSWindow) -> 0 (no false positive);
 *   b) first-frame windowed NSWindow/NSView before any runloop turn
 *      (superlayer == nil, delegate == nil) -> 1 (fixes the S2-4c false negative);
 *   c) after a runloop turn / layer in the window tree -> 1;
 *   d) background-thread calls -> no crash, no AppKit main-thread violation;
 *   e) an unrelated on-screen NSWindow must NOT mark a standalone offscreen
 *      CAMetalLayer as window-attached -> 0;
 *   f) WindowServer fast path (binary invoked as "WindowServer") -> 1.
 *
 * Build (AppKit variant):
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -fblocks \
 *       -framework AppKit -framework QuartzCore -framework CoreGraphics \
 *       -framework Foundation tests/test_wave13_nm2_window_attach.m -o build/tests/test_wave13_nm2_window_attach
 * Build (pure-CLI variant, no AppKit linkage):
 *   xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -fblocks -DW13_CLI_ONLY \
 *       -framework QuartzCore -framework CoreGraphics -framework Foundation \
 *       tests/test_wave13_nm2_window_attach.m -o build/tests/test_wave13_nm2_window_attach_cli
 * Build (manual real-window module, loaded only by the authorized launcher):
 *   xcrun clang -fobjc-arc -O1 -g -Wall -Wextra -Werror -fblocks -dynamiclib \
 *       -framework AppKit -framework QuartzCore -framework CoreGraphics \
 *       -framework Foundation tests/test_wave13_nm2_window_attach_real_window.m \
 *       -o build/tests/test_wave13_nm2_window_attach_real_window.dylib
 */

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <dispatch/dispatch.h>
#ifndef W13_CLI_ONLY
#import <AppKit/AppKit.h>
#import <CoreGraphics/CGSession.h>
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/nmplugin/nvmtl_present_window_attach.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

@interface W13MockDrawable : NSObject
@property (nonatomic, strong) id layerObject;
@end
@implementation W13MockDrawable
- (id)layer { return _layerObject; }
@end

static CAMetalLayer *make_metal_layer(void)
{
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.bounds = CGRectMake(0.0, 0.0, 64.0, 64.0);
    layer.drawableSize = CGSizeMake(64.0, 64.0);
    return layer;
}

static int attach_drawable(id layer)
{
    W13MockDrawable *d = [W13MockDrawable new];
    d.layerObject = layer;
    return nvmtl_present_drawable_window_attached(d);
}

static int bg_layer_attached(id layer)
{
    __block int r = -99;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        @autoreleasepool {
            CHECK(nvmtl_present_on_main_thread() == 0);
            r = nvmtl_present_layer_window_attached(layer);
        }
        dispatch_semaphore_signal(sem);
    });
    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    return r;
}

static int bg_drawable_attached(id layer)
{
    __block int r = -99;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        @autoreleasepool {
            CHECK(nvmtl_present_on_main_thread() == 0);
            W13MockDrawable *d = [W13MockDrawable new];
            d.layerObject = layer;
            r = nvmtl_present_drawable_window_attached(d);
        }
        dispatch_semaphore_signal(sem);
    });
    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    return r;
}

static void test_headless_before_appkit(void)
{
    /* NSApplication has not been initialized in this process yet: the helper must not
     * initialize AppKit and must classify a standalone CAMetalLayer as headless. */
    void *slot = dlsym(RTLD_DEFAULT, "NSApp");
    id nsapp = nil;
    if (slot) nsapp = (__bridge id)__atomic_load_n((void * const *)slot, __ATOMIC_ACQUIRE);
    CHECK(nsapp == nil);
#ifdef W13_CLI_ONLY
    CHECK(objc_getClass("NSApplication") == Nil);
#endif
    CHECK(nvmtl_present_drawable_window_attached(nil) == 0);
    W13MockDrawable *no_layer = [W13MockDrawable new];
    CHECK(nvmtl_present_drawable_window_attached(no_layer) == 0);

    CAMetalLayer *layer = make_metal_layer();
    CHECK(layer.superlayer == nil);
    CHECK(layer.delegate == nil);
    CHECK(nvmtl_present_on_main_thread() == 1);
    CHECK(attach_drawable(layer) == 0);
    CHECK(nvmtl_present_layer_window_attached(layer) == 0);
    CHECK(bg_layer_attached(layer) == 0);
    CHECK(bg_drawable_attached(layer) == 0);
    /* Still no AppKit initialization after the queries. */
    if (slot) nsapp = (__bridge id)__atomic_load_n((void * const *)slot, __ATOMIC_ACQUIRE);
    CHECK(nsapp == nil);
}

#ifndef W13_CLI_ONLY
static void test_headless_with_appkit(void)
{
    CAMetalLayer *layer = make_metal_layer();
    CHECK(attach_drawable(layer) == 0);
    CHECK(nvmtl_present_layer_window_attached(layer) == 0);
    CHECK(bg_layer_attached(layer) == 0);
    CHECK(bg_drawable_attached(layer) == 0);
}

static void test_unrelated_window_no_false_positive(void)
{
    NSRect rect = NSMakeRect(0.0, 0.0, 32.0, 32.0);
    NSWindow *other = [[NSWindow alloc] initWithContentRect:rect
                                                  styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
    other.releasedWhenClosed = NO;
    [other orderFront:nil];
    CAMetalLayer *offscreen = make_metal_layer();
    CHECK(offscreen.superlayer == nil);
    CHECK(offscreen.delegate == nil);
    CHECK(other.isVisible || other.windowNumber > 0);
    /* NSApp exists and owns an on-screen window, but this layer belongs to no NSView:
     * it must remain headless (no process-wide CGWindowList false positive). */
    CHECK(attach_drawable(offscreen) == 0);
    CHECK(nvmtl_present_layer_window_attached(offscreen) == 0);
    CHECK(bg_layer_attached(offscreen) == 0);
    [other orderOut:nil];
    [other close];
}

static void test_first_frame_and_after_runloop(void)
{
    NSRect rect = NSMakeRect(0.0, 0.0, 64.0, 64.0);
    NSWindow *window = [[NSWindow alloc] initWithContentRect:rect
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    window.releasedWhenClosed = NO;
    CAMetalLayer *layer = make_metal_layer();
    NSView *view = [[NSView alloc] initWithFrame:rect];
    view.wantsLayer = YES;
    view.layer = layer;
    window.contentView = view;
    [window orderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    /* (b) Exact S2-4c timing: orderFront returned, no runloop turn yet. */
    CHECK(view.layer == layer);
    CHECK(view.window != nil);
    CHECK(window.isVisible || window.windowNumber > 0);
    CHECK(layer.superlayer == nil);
    CHECK(layer.delegate == nil);
    CHECK(attach_drawable(layer) == 1);
    CHECK(nvmtl_present_layer_window_attached(layer) == 1);
    /* (d) Off-main first frame: must not query AppKit or crash; fails closed to RADV. */
    CHECK(bg_layer_attached(layer) == 0);
    CHECK(bg_drawable_attached(layer) == 0);

    /* (c) One runloop turn: AppKit inserts the layer into the window CA tree. */
    for (int i = 0; i < 10; i++)
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    CHECK(layer.superlayer != nil);
    CHECK(attach_drawable(layer) == 1);
    CHECK(nvmtl_present_layer_window_attached(layer) == 1);
    CHECK(bg_layer_attached(layer) == 1);
    CHECK(bg_drawable_attached(layer) == 1);

    /* Delegate NSView.window fast path (main thread only; skipped off-main). */
    CAMetalLayer *delegated = make_metal_layer();
    delegated.delegate = (id)view;
    CHECK(attach_drawable(delegated) == 1);
    CHECK(bg_layer_attached(delegated) == 0);
    delegated.delegate = nil;

    [window orderOut:nil];
    [window close];
}
#endif

int w13_real_window_module_main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "--i-authorize-real-window-test") != 0) {
        fprintf(stderr,
                "test_wave13_nm2_window_attach_real_window: REFUSED (missing explicit "
                "--i-authorize-real-window-test)\n");
        return 3;
    }
    @autoreleasepool {
        if (argc > 2 && strcmp(argv[2], "--window-server-fast-path") == 0) {
            /* Invoked through a symlink named "WindowServer": fast path 1 must mark any
             * CAMetalLayer drawable attached without an NSWindow or AppKit. */
            CAMetalLayer *layer = make_metal_layer();
            const int r = attach_drawable(layer);
            printf("test_wave13_nm2_window_attach: window_server_fast_path=%s (progname=%s result=%d)\n",
                   r == 1 ? "ok" : "fail", getprogname(), r);
            return r == 1 ? 0 : 1;
        }
        test_headless_before_appkit();
#ifndef W13_CLI_ONLY
        /* Real NSWindow/NSView tests require a GUI (Aqua) session with a WindowServer
         * connection; headless build hosts without one still verify the CLI/headless path. */
        CFDictionaryRef session = CGSessionCopyCurrentDictionary();
        const int has_gui_session = session != NULL;
        if (session) CFRelease(session);
        if (has_gui_session) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
            test_headless_with_appkit();
            test_unrelated_window_no_false_positive();
            test_first_frame_and_after_runloop();
        } else {
            printf("test_wave13_nm2_window_attach: SKIP AppKit NSWindow scenarios (no GUI session)\n");
        }
#else
        printf("test_wave13_nm2_window_attach: CLI-only variant (no AppKit linkage)\n");
#endif
        printf("test_wave13_nm2_window_attach: %d passed, %d failed (assertions=%d)\n",
               g_checks - g_failures, g_failures, g_checks);
    }
    return g_failures == 0 ? 0 : 1;
}
