/*
 * NullArc Item 328 - no-GPU production entry load probe for the prebuilt
 * strict NVMTLDriver.strict bundle.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * dlopen()s the strict production artifact and exercises real production
 * exports without a GPU, Metal device or IOKit device open:
 *   - ObjC class registration (NVMTLDevice);
 *   - strict gate exact-"1" parser;
 *   - Vulkan/Turnip init fail-closed (nvmtl_vk_init -> non-zero);
 *   - production strict AIR byte-to-text entry (hand-authored fixture);
 *   - production ObjC nvmtl_compile_library_entry and strict compile adapter
 *     with either the real Mesa-built libnullarc_air_nir.dylib (mode=native)
 *     or a missing dependency (mode=missing/forbidden/decode).
 *
 * Usage: item328_strict_load_probe <strict-bundle> <mode> <cache-dir>
 * Modes: decode | missing | native | forbidden
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <mach-o/dyld.h>
#import <dlfcn.h>
#import <fcntl.h>
#import <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "item326_air_fixture.h"
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_strict_compile.h"

typedef int (*str_gate_fn)(const char *);
typedef int (*vk_init_fn)(void);
typedef int (*strict_text_fn)(const uint8_t *, size_t, const char *, uint32_t,
                              nvmtl_air_strict_result_t *);
typedef void (*strict_text_free_fn)(nvmtl_air_strict_result_t *);
typedef int (*strict_compile_fn)(const uint8_t *, size_t, uint32_t, const char *,
                                 const char *, uint32_t,
                                 nvmtl_air_strict_compile_result_t *);
typedef void (*strict_compile_free_fn)(nvmtl_air_strict_compile_result_t *);
typedef NSData *(*compile_entry_fn)(NSData *, NSString *, NSString *, NSString *, NSString **);

static int probe_forbidden_dep_name(const char *p)
{
    if (!p) return 1;
    static const char *const bad[] = {
        "libLLVM", "libvulkan", "vulkan_radeon", "vulkan_intel", "vulkan_nouveau",
        "radeon_icd", "turnip", "Turnip", "air-runtime", "air-opt",
        "libnvmtl_translate", "metal2vulkan"
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (strstr(p, bad[i])) return 1;
    return 0;
}

static void probe_record_image(const struct mach_header *mh, intptr_t slide)
{
    (void)slide;
    const char *log = getenv("ITEM328_IMAGE_LOG");
    if (!log || !*log || !mh) return;
    Dl_info di;
    const char *name = "(unknown)";
    if (dladdr((const void *)mh, &di) && di.dli_fname) name = di.dli_fname;
    int fd = open(log, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return;
    char buf[2048];
    size_t n = strlen(name);
    if (n > sizeof buf - 16u) n = sizeof buf - 16u;
    memcpy(buf, "IMAGE\t", 6u);
    memcpy(buf + 6u, name, n);
    buf[6u + n] = '\n';
    (void)write(fd, buf, 7u + n);
    close(fd);
}

static void probe_check_runtime_images(void)
{
    const uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (probe_forbidden_dep_name(name)) {
            fprintf(stderr, "FAIL forbidden dyld image: %s\n", name);
            g_checks++; g_failures++;
        } else {
            g_checks++;
        }
    }
    CHECK(dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL);
    CHECK(dlsym(RTLD_DEFAULT, "LLVMContextCreate") == NULL);
    CHECK(dlsym(RTLD_DEFAULT, "nvmtl_translate") == NULL);
}

static int probe_native_loaded(void)
{
    const uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (name && strstr(name, "libnullarc_air_nir.dylib")) return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s <strict-bundle> <decode|missing|native|forbidden> <cache-dir>\n",
                argv[0]);
        return 2;
    }
    const char *bundle = argv[1];
    const char *mode = argv[2];
    const char *cache = argv[3];

    _dyld_register_func_for_add_image(probe_record_image);
    void *h = dlopen(bundle, RTLD_NOW | RTLD_LOCAL);
    CHECK(h != NULL);
    if (!h) {
        fprintf(stderr, "item328_strict_load_probe: dlopen failed: %s\n", dlerror());
        return 1;
    }

    /* Objective-C production classes are registered by the real bundle load. */
    CHECK(objc_getClass("NVMTLDevice") != NULL);
    CHECK(dlsym(h, "OBJC_CLASS_$_NVMTLDevice") != NULL);

    str_gate_fn gate = (str_gate_fn)dlsym(h, "nvmtl_air_strict_gate_selected");
    CHECK(gate != NULL);
    if (gate) {
        CHECK_EQ(gate("1"), 1);
        CHECK_EQ(gate("0"), 0);
        CHECK_EQ(gate("true"), 0);
        CHECK_EQ(gate(NULL), 0);
    }

    /* The compiled-out Vulkan/Turnip loader must fail closed, never dlopen. */
    vk_init_fn vkinit = (vk_init_fn)dlsym(h, "nvmtl_vk_init");
    CHECK(vkinit != NULL);
    if (vkinit) CHECK(vkinit() != 0);

    /* Minimal guarded constant fragment fixture (hand-authored bitcode). */
    spec_t spec;
    fixture_t fx;
    memset(&fx, 0, sizeof fx);
    make_item326_ps_const(&spec, "item328_ps_const");
    build_fixture(&spec, &fx);
    CHECK(fx.size > 0u);

    strict_text_fn textfn = (strict_text_fn)dlsym(h, "nvmtl_air_strict_air_to_text");
    strict_text_free_fn textfree = (strict_text_free_fn)dlsym(h, "nvmtl_air_strict_result_free");
    CHECK(textfn != NULL && textfree != NULL);
    if (textfn && textfree) {
        nvmtl_air_strict_result_t res;
        memset(&res, 0, sizeof res);
        int rc = textfn(fx.data, fx.size, cache, 0u, &res);
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(res.status, NVMTL_AIR_GATEWAY_OK);
        CHECK(res.gw.text != NULL && res.gw.text_len > 0u);
        CHECK(strstr(res.gw.text ? res.gw.text : "", "item328_ps_const") != NULL);
        CHECK(strcmp(res.entry_name, "item328_ps_const") == 0);
        CHECK_EQ(res.stage, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
        textfree(&res);
    }

    compile_entry_fn compile_entry = (compile_entry_fn)dlsym(h, "nvmtl_compile_library_entry");
    strict_compile_fn strict_compile = (strict_compile_fn)dlsym(h, "nvmtl_air_strict_compile_expected");
    strict_compile_free_fn strict_compile_free =
        (strict_compile_free_fn)dlsym(h, "nvmtl_air_strict_compile_result_free");
    CHECK(compile_entry != NULL && strict_compile != NULL && strict_compile_free != NULL);

    const int want_native = strcmp(mode, "native") == 0;
    const int is_negative = strcmp(mode, "missing") == 0 || strcmp(mode, "forbidden") == 0 ||
                            strcmp(mode, "decode") == 0;
    CHECK(want_native || is_negative);

    NSData *air = [NSData dataWithBytes:fx.data length:fx.size];
    NSString *err = nil;
    NSData *blob = nil;
    if (compile_entry) blob = compile_entry(air, nil, @"fragment", @"item328_ps_const", &err);

    nvmtl_air_strict_compile_result_t cr;
    memset(&cr, 0, sizeof cr);
    int crc = -999;
    if (strict_compile && strict_compile_free)
        crc = strict_compile(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                             "item328_ps_const", cache, 0u, &cr);

    if (want_native) {
        CHECK(blob != nil);
        CHECK(blob.length >= (NSUInteger)NVMTL_AIR_STRICT_COMPILE_HEADER_BYTES);
        if (blob.length >= 4u && blob.bytes)
            CHECK(memcmp(blob.bytes, NVMTL_AIR_STRICT_COMPILE_MAGIC, 4u) == 0);
        CHECK_EQ(crc, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(cr.status, 0);
        CHECK_EQ(cr.native_kind, NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
        CHECK(cr.graphics.isa != NULL && cr.graphics.isa_bytes > 0u);
        CHECK_EQ(cr.graphics.wave_size, 32u);
        CHECK(probe_native_loaded() == 1);
    } else {
        CHECK(blob == nil);
        CHECK(err != nil && err.length > 0u);
        CHECK(crc != NVMTL_AIR_GATEWAY_OK);
        CHECK(cr.status != 0);
        CHECK(cr.graphics.isa == NULL && cr.graphics.isa_bytes == 0u);
        CHECK(probe_native_loaded() == 0);
    }
    if (strict_compile_free) strict_compile_free(&cr);

    probe_check_runtime_images();
    printf("item328_strict_load_probe: mode=%s checks=%d failures=%d\n",
           mode, g_checks, g_failures);
    return g_failures ? 1 : 0;
}
