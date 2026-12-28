/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_wave13_nm2_window_attach.m - W13-NM2 (Item 244) offline CPU
 * simulation for nvmtl_present_window_attach.h.
 *
 * The production classification logic is reused verbatim from the shared header.
 * Only the environment queries and objects are simulated on CPU:
 *   - fake layer/view/window/application objects are created with the ObjC
 *     runtime (sel_registerName/objc_msgSend/respondsToSelector:), never with
 *     AppKit, QuartzCore, CAMetalLayer, Metal, or a real NSWindow;
 *   - injected queries provide the main-thread predicate, process name
 *     (including the simulated WindowServer identity), NSApplication/NSApp
 *     state, and the CGWindowList fallback owner-pid records;
 *   - this binary links only libSystem/libobjc (+ sanitizer runtime): it must
 *     not link Foundation/CoreFoundation either, because those system
 *     frameworks transitively load QuartzCore/Metal/IOAccelerator in this
 *     environment and can create GPU work.
 *   - a runtime load-record guard checks this process and a spawned child
 *     process, and negative fixtures prove forbidden/missing records fail.
 *
 * Build (pure CPU, no AppKit/QuartzCore/CoreGraphics/Foundation/Metal link):
 *   xcrun clang -fno-objc-arc -O1 -g -Wall -Wextra -Werror -fblocks \
 *       -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -c tests/test_wave13_nm2_window_attach.m \
 *       -o build/tests/test_wave13_nm2_window_attach.o
 *   xcrun clang -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       build/tests/test_wave13_nm2_window_attach.o -lobjc \
 *       -o build/tests/test_wave13_nm2_window_attach
 *
 * The original AppKit/QuartzCore real-window test now lives only in the
 * explicitly authorized manual entry (test-wave13-nm2-real-window-manual) and
 * is never executed by test-wave13-nm2, NATIVE_METAL_ALL_TARGETS, or CI.
 */

#define NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS 1
#include "../src/nmplugin/nvmtl_present_window_attach.h"

#include <ctype.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ------------------------------------------------------------------------- */
/* Pure-runtime fake objects (no Foundation/AppKit/QuartzCore link).         */
/* ------------------------------------------------------------------------- */

typedef struct W13FakeState {
    Class isa;
    id a;
    id b;
    id c;
    long number;
    int visible;
    int count;
    id items[32];
} W13FakeState;

static Class g_fake_drawable = Nil;
static Class g_fake_layer = Nil;
static Class g_fake_view = Nil;
static Class g_fake_window = Nil;
static Class g_fake_list = Nil;
static Class g_fake_app = Nil;
static Class g_fake_empty = Nil;

static W13FakeState *w13_state(id obj)
{
    return (W13FakeState *)(void *)obj;
}

static void w13_class_initialize(id self, SEL _cmd)
{
    (void)self;
    (void)_cmd;
}

static BOOL w13_responds_to_selector(id self, SEL _cmd, SEL sel)
{
    (void)_cmd;
    return (BOOL)(class_getInstanceMethod(object_getClass(self), sel) != NULL);
}

static id w13_drawable_layer(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->a;
}

static id w13_layer_superlayer(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->a;
}

static id w13_layer_delegate(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->b;
}

static id w13_view_layer(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->a;
}

static id w13_view_window(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->b;
}

static id w13_view_subviews(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->c;
}

static BOOL w13_window_is_visible(id self, SEL _cmd)
{
    (void)_cmd;
    return (BOOL)(w13_state(self)->visible != 0);
}

static long w13_window_number(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->number;
}

static id w13_window_content_view(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->a;
}

static NSUInteger w13_list_count(id self, SEL _cmd)
{
    (void)_cmd;
    return (NSUInteger)w13_state(self)->count;
}

static id w13_list_object_at(id self, SEL _cmd, NSUInteger idx)
{
    (void)_cmd;
    W13FakeState *st = w13_state(self);
    if (idx < (NSUInteger)st->count && idx < 32u) return st->items[idx];
    return nil;
}

static id w13_app_windows(id self, SEL _cmd)
{
    (void)_cmd;
    return w13_state(self)->a;
}

static Class w13_register_class(Class super, const char *name)
{
    Class cls = objc_allocateClassPair(super, name, 0);
    if (!cls) {
        fprintf(stderr, "FATAL: cannot allocate fake class %s\n", name);
        return Nil;
    }
    return cls;
}

static int w13_init_fake_classes(void)
{
    Class root = w13_register_class(Nil, "W13FakeRoot");
    if (!root) return -1;
    class_addMethod(root, sel_registerName("respondsToSelector:"),
                    (IMP)w13_responds_to_selector, "c@::");
    class_addMethod(object_getClass((id)root), sel_registerName("initialize"),
                    (IMP)w13_class_initialize, "v@:");
    objc_registerClassPair(root);

    g_fake_drawable = w13_register_class(root, "W13FakeDrawable");
    g_fake_layer = w13_register_class(root, "W13FakeLayer");
    g_fake_view = w13_register_class(root, "W13FakeView");
    g_fake_window = w13_register_class(root, "W13FakeWindow");
    g_fake_list = w13_register_class(root, "W13FakeWindowList");
    g_fake_app = w13_register_class(root, "W13FakeApplication");
    g_fake_empty = w13_register_class(root, "W13FakeEmpty");
    if (!g_fake_drawable || !g_fake_layer || !g_fake_view || !g_fake_window ||
        !g_fake_list || !g_fake_app || !g_fake_empty)
        return -1;

    class_addMethod(g_fake_drawable, sel_registerName("layer"),
                    (IMP)w13_drawable_layer, "@@:");
    class_addMethod(g_fake_layer, sel_registerName("superlayer"),
                    (IMP)w13_layer_superlayer, "@@:");
    class_addMethod(g_fake_layer, sel_registerName("delegate"),
                    (IMP)w13_layer_delegate, "@@:");
    class_addMethod(g_fake_view, sel_registerName("layer"),
                    (IMP)w13_view_layer, "@@:");
    class_addMethod(g_fake_view, sel_registerName("window"),
                    (IMP)w13_view_window, "@@:");
    class_addMethod(g_fake_view, sel_registerName("subviews"),
                    (IMP)w13_view_subviews, "@@:");
    class_addMethod(g_fake_window, sel_registerName("isVisible"),
                    (IMP)w13_window_is_visible, "c@:");
    class_addMethod(g_fake_window, sel_registerName("windowNumber"),
                    (IMP)w13_window_number, "q@:");
    class_addMethod(g_fake_window, sel_registerName("contentView"),
                    (IMP)w13_window_content_view, "@@:");
    class_addMethod(g_fake_list, sel_registerName("count"),
                    (IMP)w13_list_count, "Q@:");
    class_addMethod(g_fake_list, sel_registerName("objectAtIndex:"),
                    (IMP)w13_list_object_at, "@@:Q");
    class_addMethod(g_fake_app, sel_registerName("windows"),
                    (IMP)w13_app_windows, "@@:");

    objc_registerClassPair(g_fake_drawable);
    objc_registerClassPair(g_fake_layer);
    objc_registerClassPair(g_fake_view);
    objc_registerClassPair(g_fake_window);
    objc_registerClassPair(g_fake_list);
    objc_registerClassPair(g_fake_app);
    objc_registerClassPair(g_fake_empty);
    return 0;
}

static id w13_new_object(Class cls)
{
    id obj = class_createInstance(cls, sizeof(W13FakeState));
    if (!obj) {
        fprintf(stderr, "FATAL: class_createInstance failed\n");
        exit(1);
    }
    W13FakeState *st = w13_state(obj);
    st->a = nil;
    st->b = nil;
    st->c = nil;
    st->number = 0;
    st->visible = 0;
    st->count = 0;
    memset(st->items, 0, sizeof(st->items));
    return obj;
}

static id w13_new_drawable(id layer)
{
    id o = w13_new_object(g_fake_drawable);
    w13_state(o)->a = layer;
    return o;
}

static id w13_new_layer(id superlayer, id delegate)
{
    id o = w13_new_object(g_fake_layer);
    w13_state(o)->a = superlayer;
    w13_state(o)->b = delegate;
    return o;
}

static id w13_new_view(id layer, id window, id subviews)
{
    id o = w13_new_object(g_fake_view);
    w13_state(o)->a = layer;
    w13_state(o)->b = window;
    w13_state(o)->c = subviews;
    return o;
}

static id w13_new_window(id content_view, int visible, long window_number)
{
    id o = w13_new_object(g_fake_window);
    w13_state(o)->a = content_view;
    w13_state(o)->visible = visible ? 1 : 0;
    w13_state(o)->number = window_number;
    return o;
}

static id w13_new_list(id *items, int count)
{
    id o = w13_new_object(g_fake_list);
    if (count < 0) count = 0;
    if (count > 32) count = 32;
    W13FakeState *st = w13_state(o);
    st->count = count;
    for (int i = 0; i < count; i++) st->items[i] = items[i];
    return o;
}

static id w13_new_app(id windows)
{
    id o = w13_new_object(g_fake_app);
    w13_state(o)->a = windows;
    return o;
}

static id w13_new_empty(void)
{
    return w13_new_object(g_fake_empty);
}

/* ------------------------------------------------------------------------- */
/* Injected environment queries consumed by nvmtl_present_window_attach.h.    */
/* ------------------------------------------------------------------------- */

static const char *g_progname = "w13_simulated_window_attach";
static int g_appkit_class_present = 0;
static id g_nsapp = nil;
static int g_cg_available = 0;
static int g_cg_count = 0;
static int g_cg_owner_pids[16];

static void w13_env_reset(void)
{
    g_progname = "w13_simulated_window_attach";
    g_appkit_class_present = 0;
    g_nsapp = nil;
    g_cg_available = 0;
    g_cg_count = 0;
    memset(g_cg_owner_pids, 0, sizeof(g_cg_owner_pids));
}

static void w13_set_appkit_state(int class_present, id app)
{
    g_appkit_class_present = class_present ? 1 : 0;
    g_nsapp = app;
}

static void w13_set_cg(int available, const int *pids, int count)
{
    g_cg_available = available ? 1 : 0;
    if (count < 0) count = 0;
    if (count > 16) count = 16;
    g_cg_count = g_cg_available ? count : 0;
    memset(g_cg_owner_pids, 0, sizeof(g_cg_owner_pids));
    for (int i = 0; i < g_cg_count; i++) g_cg_owner_pids[i] = pids ? pids[i] : 0;
}

int nvmtl_present_test_on_main_thread(void)
{
    return pthread_main_np() != 0;
}

const char *nvmtl_present_test_progname(void)
{
    return g_progname;
}

Class nvmtl_present_test_lookup_class(const char *name)
{
    (void)name;
    return g_appkit_class_present ? g_fake_app : Nil;
}

id nvmtl_present_test_nsapp(void)
{
    return g_nsapp;
}

int nvmtl_present_test_cg_window_list_available(void)
{
    return g_cg_available;
}

int nvmtl_present_test_cg_window_list_count(void)
{
    return g_cg_count;
}

int nvmtl_present_test_cg_window_owner_pid(int index)
{
    if (index < 0 || index >= g_cg_count || index >= 16) return -1;
    return g_cg_owner_pids[index];
}

/* ------------------------------------------------------------------------- */
/* Query helpers around the production classification functions.             */
/* ------------------------------------------------------------------------- */

static int attach_drawable(id layer)
{
    return nvmtl_present_drawable_window_attached(w13_new_drawable(layer));
}

typedef int (*w13_bg_query_fn)(void *ctx);

typedef struct W13BgJob {
    w13_bg_query_fn fn;
    void *ctx;
    int result;
    int on_main;
} W13BgJob;

static void *w13_bg_main(void *arg)
{
    W13BgJob *job = (W13BgJob *)arg;
    job->on_main = nvmtl_present_on_main_thread();
    job->result = job->fn(job->ctx);
    return NULL;
}

static int w13_query_layer(void *ctx)
{
    return nvmtl_present_layer_window_attached((id)ctx);
}

static int w13_query_drawable(void *ctx)
{
    return nvmtl_present_drawable_window_attached((id)ctx);
}

static int w13_run_bg(w13_bg_query_fn fn, void *ctx, int *out_on_main)
{
    pthread_t thread;
    W13BgJob job;
    job.fn = fn;
    job.ctx = ctx;
    job.result = -99;
    job.on_main = -1;
    if (pthread_create(&thread, NULL, w13_bg_main, &job) != 0) return -99;
    if (pthread_join(thread, NULL) != 0) return -99;
    if (out_on_main) *out_on_main = job.on_main;
    return job.result;
}

static int bg_layer_attached(id layer)
{
    int on_main = -1;
    const int r = w13_run_bg(w13_query_layer, layer, &on_main);
    CHECK(on_main == 0);
    return r;
}

static int bg_drawable_attached(id layer)
{
    int on_main = -1;
    id drawable = w13_new_drawable(layer);
    const int r = w13_run_bg(w13_query_drawable, drawable, &on_main);
    CHECK(on_main == 0);
    return r;
}

/* ------------------------------------------------------------------------- */
/* Runtime offline load-record guard and harmless fixtures.                  */
/* ------------------------------------------------------------------------- */

enum {
    W13_LOAD_OK = 0,
    W13_LOAD_FORBIDDEN = 1,
    W13_LOAD_MISSING = 2,
};

static const char *const kForbiddenLoadTokens[] = {
    "appkit",
    "quartzcore",
    "coreanimation",
    "metal",
    "coregraphics",
    "corefoundation",
    "foundation",
    "iokit",
    "ioaccelerator",
    "ioaccel",
    "opengl",
    "opencl",
    "iosurface",
    "videotoolbox",
    "corevideo",
    "coremedia",
    "coreimage",
    "coreaudio",
    "skylight",
    "coredisplay",
    "/coreservices.framework/",
    "security.framework",
    "systemconfiguration",
    "cfnetwork",
    "accelerate.framework",
    "gpucompiler",
    "nvmtldriver",
    "phxaccel",
    "phxbringup",
    "libphx",
    "vulkan",
    "turnip",
    "radv",
    "llvm",
    "nvrm",
    "windowserver",
    NULL,
};

static int w13_contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle) return 0;
    const size_t nl = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

static int w13_load_records_verdict(const char *const *names, int count, const char **why)
{
    if (why) *why = NULL;
    if (!names || count <= 0) {
        if (why) *why = "missing_load_records";
        return W13_LOAD_MISSING;
    }
    for (int i = 0; i < count; i++) {
        if (!names[i] || !names[i][0]) {
            if (why) *why = "empty_load_record";
            return W13_LOAD_MISSING;
        }
        for (int j = 0; kForbiddenLoadTokens[j]; j++) {
            if (w13_contains_ci(names[i], kForbiddenLoadTokens[j])) {
                if (why) *why = kForbiddenLoadTokens[j];
                return W13_LOAD_FORBIDDEN;
            }
        }
    }
    return W13_LOAD_OK;
}

static int w13_collect_self_images(const char **out, int max)
{
    const uint32_t n = _dyld_image_count();
    if (!out || max <= 0 || (int)n > max) return -1;
    int count = 0;
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) return -1;
        out[count++] = name;
    }
    return count;
}

static void w13_emit_image(const char *name)
{
    printf("W13_LOAD_IMAGE %s\n", name && name[0] ? name : "-");
}

static int w13_spawn_child(const char *self_path, const char *mode,
                           char *out, size_t cap)
{
    if (!self_path || !mode || !out || cap == 0) return -1;
    out[0] = '\0';
    int fds[2];
    if (pipe(fds) != 0) return -1;
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(126);
        close(fds[1]);
        char *const argv[] = {(char *)self_path, (char *)mode, NULL};
        execv(self_path, argv);
        _exit(127);
    }
    close(fds[1]);
    size_t used = 0;
    char buf[1024];
    for (;;) {
        const ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        for (ssize_t i = 0; i < n && used + 1 < cap; i++) out[used++] = buf[i];
    }
    out[used] = '\0';
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return 0;
}

static int w13_parse_load_lines(char *text, const char **names, int max)
{
    static const char prefix[] = "W13_LOAD_IMAGE ";
    int count = 0;
    char *p = text;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        const size_t plen = sizeof(prefix) - 1;
        if (strncmp(p, prefix, plen) == 0 && count < max) {
            char *name = p + plen;
            const size_t nlen = strlen(name);
            if (nlen > 0 && strcmp(name, "-") == 0) name = "";
            names[count++] = name;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

static void w13_test_process_and_child_load_records(const char *self_path)
{
    /* Real loaded-image records for this process: must be present, harmless,
     * and contain no GPU/AppKit/QuartzCore/Foundation/driver stack. */
    const char *self_names[4096];
    const int self_count = w13_collect_self_images(self_names, 4096);
    CHECK(self_count > 0);
    const char *why = NULL;
    CHECK(self_count > 0 && w13_load_records_verdict(self_names, self_count, &why) == W13_LOAD_OK);
    if (why) fprintf(stderr, "self load-record violation: %s\n", why);
    CHECK(_dyld_image_count() > 0);

    /* Runtime proof that no real AppKit/QuartzCore/Metal/CoreGraphics symbol or
     * class is initialized/loaded in this simulated process. */
    CHECK(objc_getClass("NSApplication") == Nil);
    CHECK(objc_getClass("NSWindow") == Nil);
    CHECK(objc_getClass("NSView") == Nil);
    CHECK(objc_getClass("CAMetalLayer") == Nil);
    CHECK(dlsym(RTLD_DEFAULT, "NSApp") == NULL);
    CHECK(dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice") == NULL);
    CHECK(dlsym(RTLD_DEFAULT, "CGWindowListCopyWindowInfo") == NULL);
    CHECK(getprogname() != NULL);
    CHECK(strcmp(getprogname(), "WindowServer") != 0);

    /* Synthetic harmless fixture: accepted. */
    {
        const char *harmless[] = {
            "/usr/lib/libSystem.B.dylib",
            "/usr/lib/libobjc.A.dylib",
            "/usr/lib/system/libdyld.dylib",
        };
        CHECK(w13_load_records_verdict(harmless, 3, NULL) == W13_LOAD_OK);
    }

    /* Synthetic violation fixtures: rejected. */
    {
        const char *viol_quartz[] = {
            "/usr/lib/libSystem.B.dylib",
            "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore",
        };
        const char *viol_driver[] = {
            "/Library/GPUBundles/nvmtl/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
        };
        const char *viol_phx[] = {
            "/System/Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel",
        };
        const char *viol_metal[] = {
            "/System/Library/Frameworks/Metal.framework/Versions/A/Metal",
        };
        CHECK(w13_load_records_verdict(viol_quartz, 2, NULL) == W13_LOAD_FORBIDDEN);
        CHECK(w13_load_records_verdict(viol_driver, 1, NULL) == W13_LOAD_FORBIDDEN);
        CHECK(w13_load_records_verdict(viol_phx, 1, NULL) == W13_LOAD_FORBIDDEN);
        CHECK(w13_load_records_verdict(viol_metal, 1, NULL) == W13_LOAD_FORBIDDEN);
    }

    /* Missing detection data fixtures: rejected. */
    {
        const char *empty[] = {""};
        const char *null_name[] = {NULL};
        CHECK(w13_load_records_verdict(NULL, 0, NULL) == W13_LOAD_MISSING);
        CHECK(w13_load_records_verdict((const char *const *)empty, 0, NULL) == W13_LOAD_MISSING);
        CHECK(w13_load_records_verdict(empty, 1, NULL) == W13_LOAD_MISSING);
        CHECK(w13_load_records_verdict(null_name, 1, NULL) == W13_LOAD_MISSING);
    }

    /* Child process actual load records: present, harmless. */
    {
        static char out[1 << 20];
        const char *names[4096];
        CHECK(w13_spawn_child(self_path, "--emit-load-records", out, sizeof(out)) == 0);
        const int count = w13_parse_load_lines(out, names, 4096);
        CHECK(count > 0);
        CHECK(w13_load_records_verdict(names, count, NULL) == W13_LOAD_OK);
    }

    /* Harmless child fixtures: the fixture only prints strings; no forbidden
     * framework is actually loaded by the child. */
    {
        static char out[1 << 20];
        const char *names[4096];
        CHECK(w13_spawn_child(self_path, "--load-fixture-harmless", out, sizeof(out)) == 0);
        const int count = w13_parse_load_lines(out, names, 4096);
        CHECK(count == 2);
        CHECK(w13_load_records_verdict(names, count, NULL) == W13_LOAD_OK);
    }
    {
        static char out[1 << 20];
        const char *names[4096];
        CHECK(w13_spawn_child(self_path, "--load-fixture-violation", out, sizeof(out)) == 0);
        const int count = w13_parse_load_lines(out, names, 4096);
        CHECK(count > 0);
        CHECK(w13_load_records_verdict(names, count, NULL) == W13_LOAD_FORBIDDEN);
    }
    {
        static char out[1 << 20];
        const char *names[4096];
        CHECK(w13_spawn_child(self_path, "--load-fixture-missing", out, sizeof(out)) == 0);
        const int count = w13_parse_load_lines(out, names, 4096);
        CHECK(count == 0);
        CHECK(w13_load_records_verdict(names, count, NULL) == W13_LOAD_MISSING);
    }
    {
        static char out[1 << 20];
        const char *names[4096];
        CHECK(w13_spawn_child(self_path, "--load-fixture-child-error", out, sizeof(out)) != 0);
        const int count = w13_parse_load_lines(out, names, 4096);
        CHECK(w13_load_records_verdict(names, count, NULL) == W13_LOAD_MISSING);
    }
    (void)why;
}

/* ------------------------------------------------------------------------- */
/* Scenario a-f + additional coverage.                                       */
/* ------------------------------------------------------------------------- */

static void test_headless_before_appkit(void)
{
    w13_env_reset();
    /* NSApplication/NSApp are absent in the real runtime before any AppKit use. */
    CHECK(objc_getClass("NSApplication") == Nil);
    CHECK(dlsym(RTLD_DEFAULT, "NSApp") == NULL);
    CHECK(nvmtl_present_on_main_thread() == 1);
    CHECK(nvmtl_present_layer_window_attached(nil) == 0);
    CHECK(attach_drawable(nil) == 0);
    CHECK(nvmtl_present_drawable_window_attached(nil) == 0);
    CHECK(nvmtl_present_drawable_window_attached(w13_new_empty()) == 0);
    id layer = w13_new_layer(nil, nil);
    CHECK(attach_drawable(layer) == 0);
    CHECK(nvmtl_present_layer_window_attached(layer) == 0);
    /* CGWindowList fallback absent -> 0. */
    w13_set_cg(0, NULL, 0);
    CHECK(attach_drawable(layer) == 0);
    /* Background thread headless -> 0, no AppKit queried. */
    CHECK(bg_layer_attached(layer) == 0);
    CHECK(bg_drawable_attached(layer) == 0);
    /* Still no real AppKit class/initialization after the queries. */
    CHECK(objc_getClass("NSApplication") == Nil);
    CHECK(dlsym(RTLD_DEFAULT, "NSApp") == NULL);
}

#ifndef W13_CLI_ONLY
static void test_headless_with_appkit_simulated(void)
{
    w13_env_reset();
    id app = w13_new_app(w13_new_list(NULL, 0));
    w13_set_appkit_state(1, app);
    id layer = w13_new_layer(nil, nil);
    CHECK(attach_drawable(layer) == 0);
    CHECK(nvmtl_present_layer_window_attached(layer) == 0);
    CHECK(nvmtl_present_appkit_windows_hold_layer(layer) == 0);
    CHECK(bg_layer_attached(layer) == 0);
    CHECK(bg_drawable_attached(layer) == 0);
    /* NSApp exists but windows method missing? Fake app always responds;
     * nil windows is handled as no ownership. */
    w13_set_appkit_state(1, w13_new_app(nil));
    CHECK(attach_drawable(layer) == 0);
    CHECK(nvmtl_present_appkit_windows_hold_layer(layer) == 0);
}

static void test_unrelated_window_no_false_positive(void)
{
    w13_env_reset();
    id offscreen = w13_new_layer(nil, nil);
    id other_layer = w13_new_layer(nil, nil);
    id other_view = w13_new_view(other_layer, nil, nil);
    id other_win = w13_new_window(other_view, 1, 42);
    w13_state(other_view)->b = other_win;
    id windows = w13_new_list(&other_win, 1);
    w13_set_appkit_state(1, w13_new_app(windows));
    /* Process-wide CGWindowList says this PID owns an on-screen window, but
     * NSApp is authoritative per layer and this layer is in no NSView. */
    const int own_pid[1] = {(int)getpid()};
    w13_set_cg(1, own_pid, 1);
    CHECK(attach_drawable(offscreen) == 0);
    CHECK(nvmtl_present_layer_window_attached(offscreen) == 0);
    CHECK(bg_layer_attached(offscreen) == 0);
    CHECK(bg_drawable_attached(offscreen) == 0);
    CHECK(nvmtl_present_appkit_windows_hold_layer(offscreen) == 0);

    /* A window that is neither visible nor ordered (windowNumber <= 0) is skipped. */
    id hidden_view = w13_new_view(offscreen, nil, nil);
    id hidden_win = w13_new_window(hidden_view, 0, 0);
    w13_state(hidden_view)->b = hidden_win;
    id hidden_list[1] = {hidden_win};
    w13_set_appkit_state(1, w13_new_app(w13_new_list(hidden_list, 1)));
    CHECK(attach_drawable(offscreen) == 0);

    /* Visible with windowNumber 0 still qualifies (visible || windowNumber > 0). */
    w13_state(hidden_win)->visible = 1;
    CHECK(attach_drawable(offscreen) == 1);
}

static void test_first_frame_and_after_runloop(void)
{
    w13_env_reset();
    id layer = w13_new_layer(nil, nil);
    id view = w13_new_view(layer, nil, nil);
    id window = w13_new_window(view, 1, 101);
    w13_state(view)->b = window;
    id windows[1] = {window};
    w13_set_appkit_state(1, w13_new_app(w13_new_list(windows, 1)));

    /* First frame immediately after window ordering: superlayer == nil, delegate == nil,
     * but NSApp's visible window contentView view holds the layer. */
    CHECK(w13_state(layer)->a == nil);
    CHECK(w13_state(layer)->b == nil);
    CHECK(attach_drawable(layer) == 1);
    CHECK(nvmtl_present_layer_window_attached(layer) == 1);
    /* Off-main first frame must not query AppKit; fails closed to 0. */
    CHECK(bg_layer_attached(layer) == 0);
    CHECK(bg_drawable_attached(layer) == 0);

    /* Nested subview search also finds pointer-identical layer. */
    id nested_layer = w13_new_layer(nil, nil);
    id subview = w13_new_view(nested_layer, nil, nil);
    id sublist = w13_new_list(&subview, 1);
    id root = w13_new_view(w13_new_layer(nil, nil), nil, sublist);
    id win2 = w13_new_window(root, 1, 102);
    w13_state(root)->b = win2;
    w13_state(win2)->a = root;
    id windows2[1] = {win2};
    w13_set_appkit_state(1, w13_new_app(w13_new_list(windows2, 1)));
    CHECK(attach_drawable(nested_layer) == 1);

    /* Restore the first-frame window for subsequent checks. */
    w13_set_appkit_state(1, w13_new_app(w13_new_list(windows, 1)));

    /* After a runloop turn: superlayer exists -> attached on any thread. */
    w13_state(layer)->a = w13_new_layer(nil, nil);
    CHECK(attach_drawable(layer) == 1);
    CHECK(nvmtl_present_layer_window_attached(layer) == 1);
    CHECK(bg_layer_attached(layer) == 1);
    CHECK(bg_drawable_attached(layer) == 1);

    /* Delegate NSView.window fast path (main thread only). */
    w13_state(layer)->a = nil;
    id delegated = w13_new_layer(nil, view);
    CHECK(attach_drawable(delegated) == 1);
    CHECK(bg_layer_attached(delegated) == 0);
    CHECK(bg_drawable_attached(delegated) == 0);
    id view_no_window = w13_new_view(w13_new_layer(nil, nil), nil, nil);
    CHECK(attach_drawable(w13_new_layer(nil, view_no_window)) == 0);

    /* First-frame window hidden/unordered -> 0; visible -> 1. */
    w13_state(window)->visible = 0;
    w13_state(window)->number = 0;
    CHECK(attach_drawable(layer) == 0);
    w13_state(window)->visible = 1;
    CHECK(attach_drawable(layer) == 1);

    /* Background thread with delegate+superlayer nil and NSApp-held -> 0. */
    w13_state(window)->visible = 1;
    CHECK(bg_layer_attached(layer) == 0);
}
#endif /* W13_CLI_ONLY */

static void test_cli_fallback(void)
{
    w13_env_reset();
    id layer = w13_new_layer(nil, nil);
    const int other_pid[1] = {(int)getpid() + 1};
    w13_set_cg(0, other_pid, 1);
    CHECK(attach_drawable(layer) == 0); /* missing CG symbol/list */
    w13_set_cg(1, other_pid, 1);
    CHECK(attach_drawable(layer) == 0); /* other process only */
    const int own_pids[2] = {(int)getpid() + 1, (int)getpid()};
    w13_set_cg(1, own_pids, 2);
    CHECK(attach_drawable(layer) == 1); /* current pid match */
    CHECK(nvmtl_present_layer_window_attached(layer) == 1);
    CHECK(bg_layer_attached(layer) == 1); /* CG fallback is thread-safe */
    CHECK(attach_drawable(nil) == 0); /* nil layer never attached */
    /* NSApplication class present but NSApp nil -> non-AppKit fallback consulted. */
    w13_set_appkit_state(1, nil);
    CHECK(attach_drawable(layer) == 1);
    /* NSApp exists -> authoritative: no CGWindowList widening, 0 offscreen. */
    w13_set_appkit_state(1, w13_new_app(w13_new_list(NULL, 0)));
    CHECK(attach_drawable(layer) == 0);
    CHECK(bg_layer_attached(layer) == 0);
    /* Valid CG records but empty/missing -> 0. */
    w13_set_appkit_state(0, nil);
    w13_set_cg(1, NULL, 0);
    CHECK(attach_drawable(layer) == 0);
}

static void test_window_server_simulated_identity(void)
{
    w13_env_reset();
    CHECK(getprogname() != NULL);
    CHECK(strcmp(getprogname(), "WindowServer") != 0);
    id layer = w13_new_layer(nil, nil);
    g_progname = "WindowServer";
    CHECK(attach_drawable(layer) == 1);
    CHECK(nvmtl_present_layer_window_attached(layer) == 1);
    CHECK(bg_layer_attached(layer) == 1);
    CHECK(nvmtl_present_layer_window_attached(nil) == 0);
    g_progname = "WindowServer2";
    CHECK(attach_drawable(layer) == 0);
    g_progname = "windowserver";
    CHECK(attach_drawable(layer) == 0);
    g_progname = "NotWindowServer";
    CHECK(attach_drawable(layer) == 0);
    w13_env_reset();
}

static void test_rejection_negative_cases(void)
{
    w13_env_reset();
    id layer = w13_new_layer(nil, nil);
    /* nil drawable/layer, missing layer selector, delegate without window,
     * missing CG records, and off-main AppKit ownership all reject. */
    CHECK(nvmtl_present_drawable_window_attached(nil) == 0);
    CHECK(nvmtl_present_layer_window_attached(nil) == 0);
    CHECK(nvmtl_present_drawable_window_attached(w13_new_empty()) == 0);
    CHECK(attach_drawable(w13_new_layer(nil, w13_new_view(nil, nil, nil))) == 0);
    CHECK(attach_drawable(layer) == 0);

    id view = w13_new_view(layer, nil, nil);
    id window = w13_new_window(view, 1, 7);
    w13_state(view)->b = window;
    id windows[1] = {window};
    w13_set_appkit_state(1, w13_new_app(w13_new_list(windows, 1)));
    CHECK(attach_drawable(layer) == 1);
    CHECK(bg_layer_attached(layer) == 0);
    CHECK(bg_drawable_attached(layer) == 0);
    /* Unknown/missing class -> AppKit unavailable -> CG fallback rejects when absent. */
    w13_set_appkit_state(0, w13_new_app(w13_new_list(NULL, 0)));
    CHECK(attach_drawable(layer) == 0);
    /* Window with nil contentView rejects. */
    id empty_win = w13_new_window(nil, 1, 8);
    id empty_list[1] = {empty_win};
    w13_set_appkit_state(1, w13_new_app(w13_new_list(empty_list, 1)));
    CHECK(attach_drawable(layer) == 0);
}

#ifndef W13_CLI_ONLY
static void run_appkit_simulated_scenarios(void)
{
    test_headless_with_appkit_simulated();
    test_unrelated_window_no_false_positive();
    test_first_frame_and_after_runloop();
}
#else
static void run_appkit_simulated_scenarios(void)
{
    printf("test_wave13_nm2_window_attach: CLI-only simulated variant (no AppKit scenarios)\n");
}
#endif

int main(int argc, char **argv)
{
    if (argc > 1) {
        if (strcmp(argv[1], "--emit-load-records") == 0) {
            const uint32_t n = _dyld_image_count();
            for (uint32_t i = 0; i < n; i++) w13_emit_image(_dyld_get_image_name(i));
            return 0;
        }
        if (strcmp(argv[1], "--load-fixture-harmless") == 0) {
            w13_emit_image("/usr/lib/libSystem.B.dylib");
            w13_emit_image("/usr/lib/libobjc.A.dylib");
            return 0;
        }
        if (strcmp(argv[1], "--load-fixture-violation") == 0) {
            /* Harmless fixture: prints strings only; loads no forbidden framework. */
            w13_emit_image("/usr/lib/libSystem.B.dylib");
            w13_emit_image("/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore");
            w13_emit_image("/Library/GPUBundles/nvmtl/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver");
            return 0;
        }
        if (strcmp(argv[1], "--load-fixture-missing") == 0) {
            return 0;
        }
        if (strcmp(argv[1], "--load-fixture-child-error") == 0) {
            return 7;
        }
        if (strcmp(argv[1], "--help") == 0) {
            printf("usage: %s [--emit-load-records|--load-fixture-harmless|--load-fixture-violation|--load-fixture-missing|--load-fixture-child-error|--help]\n",
                   argv[0]);
            return 0;
        }
        fprintf(stderr, "%s: unknown argument: %s\n", argv[0], argv[1]);
        return 2;
    }

    if (w13_init_fake_classes() != 0) return 1;
    char self_path[4096];
    uint32_t self_size = (uint32_t)sizeof(self_path);
    if (_NSGetExecutablePath(self_path, &self_size) != 0) {
        fprintf(stderr, "FATAL: _NSGetExecutablePath failed\n");
        return 1;
    }
    w13_test_process_and_child_load_records(self_path);
    test_headless_before_appkit();
    test_cli_fallback();
    test_window_server_simulated_identity();
    test_rejection_negative_cases();
    run_appkit_simulated_scenarios();

    printf("test_wave13_nm2_window_attach: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
