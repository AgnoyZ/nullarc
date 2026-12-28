/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_wave13_nm2_window_attach_manual.c - explicit authorization gate
 * for the real-window AppKit/QuartzCore W13-NM2 module.
 *
 * This launcher links only libSystem. It does NOT load AppKit, QuartzCore,
 * CoreGraphics, Foundation, or Metal before refusing. Without the exact
 * explicit authorization token it exits 3 and never resolves or loads the
 * real-window module. Only after the token check does it dlopen the adjacent
 * module and call its entry point; the module repeats the token check before
 * touching AppKit. No internal executable payload is exec'd.
 */

#include <dlfcn.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char kAuthToken[] = "--i-authorize-real-window-test";
static const char kModuleName[] = "test_wave13_nm2_window_attach_real_window.dylib";

typedef int (*w13_module_main_fn)(int, char **);

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], kAuthToken) != 0) {
        fprintf(stderr,
                "test_wave13_nm2_window_attach_manual: REFUSED before loading "
                "AppKit/QuartzCore/CoreGraphics/Metal (missing explicit %s)\n",
                kAuthToken);
        return 3;
    }

    char exe[PATH_MAX];
    uint32_t size = (uint32_t)sizeof(exe);
    if (_NSGetExecutablePath(exe, &size) != 0) {
        fprintf(stderr, "test_wave13_nm2_window_attach_manual: _NSGetExecutablePath failed\n");
        return 4;
    }
    char *slash = strrchr(exe, '/');
    if (!slash) {
        fprintf(stderr, "test_wave13_nm2_window_attach_manual: cannot resolve executable directory\n");
        return 4;
    }
    *slash = '\0';
    char module_path[PATH_MAX];
    const int n = snprintf(module_path, sizeof(module_path), "%s/%s", exe, kModuleName);
    if (n < 0 || (size_t)n >= sizeof(module_path)) {
        fprintf(stderr, "test_wave13_nm2_window_attach_manual: module path too long\n");
        return 4;
    }

    void *handle = dlopen(module_path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *err = dlerror();
        fprintf(stderr, "test_wave13_nm2_window_attach_manual: dlopen(%s) failed: %s\n",
                module_path, err ? err : "unknown error");
        return 4;
    }
    dlerror();
    w13_module_main_fn entry = (w13_module_main_fn)dlsym(handle, "w13_real_window_module_main");
    if (!entry) {
        const char *err = dlerror();
        fprintf(stderr, "test_wave13_nm2_window_attach_manual: dlsym failed: %s\n",
                err ? err : "missing w13_real_window_module_main");
        dlclose(handle);
        return 4;
    }
    const int rc = entry(argc, argv);
    dlclose(handle);
    return rc;
}
