/*
 * air_nir_dylib_smoke.c - CPU-only offline load & compile verifier for libnullarc_air_nir.dylib.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Loads a staged libnullarc_air_nir.dylib via dlopen() in an isolated CPU-only process
 * (linking only libSystem), verifies the exact 6-symbol ABI contract, compiles positive
 * compute/graphics AIR fixtures to GFX11 Wave32 ISA ending in s_endpgm (0xbfb00000),
 * verifies fail-closed rejection on malformed/unsupported inputs, and verifies zero
 * forbidden runtime libraries or symbols are present in the process.
 */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_abi.h"

typedef uint32_t (*abi_ver_fn)(void);
typedef int (*compile_cs_fn)(const char *, const nullarc_air_nir_opts *, nullarc_air_nir_result *);
typedef void (*free_cs_fn)(nullarc_air_nir_result *);
typedef uint32_t (*gfx_abi_ver_fn)(void);
typedef int (*compile_gfx_fn)(const char *, const nullarc_air_nir_graphics_opts_t *,
                              nullarc_air_nir_graphics_result_t *);
typedef void (*free_gfx_fn)(nullarc_air_nir_graphics_result_t *);

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL: %s\n", (msg));                              \
        }                                                                      \
    } while (0)

static char *read_text_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1u, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    buf[sz] = '\0';
    fclose(fp);
    return buf;
}

static uint32_t last_dword(const uint8_t *isa, size_t isa_bytes)
{
    if (!isa || isa_bytes < 4u || (isa_bytes % 4u) != 0u) return 0u;
    uint32_t dw = 0u;
    memcpy(&dw, isa + (isa_bytes - 4u), sizeof dw);
    return dw;
}

static int is_forbidden_image(const char *path)
{
    if (!path) return 0;
    static const char *const bad[] = {
        "libLLVM", "libvulkan", "vulkan_radeon", "libnvk",
        "Turnip", "turnip", "libnvmtl_translate", "air-opt",
        "air-runtime", "metal2vulkan"
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (strstr(path, bad[i]) != NULL) return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *dylib_path = NULL;
    const char *compute_ll = NULL;
    const char *frag_ll = NULL;
    const char *apple_vs_ll = NULL;
    const char *unsupported_ll = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dylib") == 0 && i + 1 < argc) {
            dylib_path = argv[++i];
        } else if (strcmp(argv[i], "--compute-ll") == 0 && i + 1 < argc) {
            compute_ll = argv[++i];
        } else if (strcmp(argv[i], "--fragment-ll") == 0 && i + 1 < argc) {
            frag_ll = argv[++i];
        } else if (strcmp(argv[i], "--apple-vertex-ll") == 0 && i + 1 < argc) {
            apple_vs_ll = argv[++i];
        } else if (strcmp(argv[i], "--unsupported-ll") == 0 && i + 1 < argc) {
            unsupported_ll = argv[++i];
        } else {
            fprintf(stderr, "usage: %s --dylib PATH [--compute-ll FILE] [--fragment-ll FILE] "
                            "[--apple-vertex-ll FILE] [--unsupported-ll FILE]\n", argv[0]);
            return 2;
        }
    }
    if (!dylib_path) {
        fprintf(stderr, "error: --dylib is required\n");
        return 2;
    }

    void *h = dlopen(dylib_path, RTLD_NOW | RTLD_LOCAL);
    CHECK(h != NULL, "dlopen(libnullarc_air_nir.dylib)");
    if (!h) {
        fprintf(stderr, "dlopen error: %s\n", dlerror());
        return 1;
    }

    abi_ver_fn fn_ver = (abi_ver_fn)dlsym(h, "nullarc_air_nir_abi_version");
    compile_cs_fn fn_cs = (compile_cs_fn)dlsym(h, "nullarc_air_nir_compile");
    free_cs_fn fn_cs_free = (free_cs_fn)dlsym(h, "nullarc_air_nir_result_free");
    gfx_abi_ver_fn fn_gver = (gfx_abi_ver_fn)dlsym(h, "nullarc_air_nir_graphics_abi_version");
    compile_gfx_fn fn_gfx = (compile_gfx_fn)dlsym(h, "nullarc_air_nir_compile_graphics");
    free_gfx_fn fn_gfx_free = (free_gfx_fn)dlsym(h, "nullarc_air_nir_free_graphics_result");

    CHECK(fn_ver && fn_cs && fn_cs_free, "resolve compute ABI v1 symbols");
    CHECK(fn_gver && fn_gfx && fn_gfx_free, "resolve graphics ABI v2 symbols");

    if (fn_ver) CHECK(fn_ver() == NULLARC_AIR_NIR_ABI_VERSION, "compute ABI version == 1");
    if (fn_gver) CHECK(fn_gver() == NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION, "graphics ABI version == 2");

    /* Positive 1: repo compute AIR fixture */
    if (compute_ll && fn_cs && fn_cs_free) {
        char *src = read_text_file(compute_ll);
        CHECK(src != NULL, "read compute AIR fixture");
        if (src) {
            nullarc_air_nir_opts opts;
            memset(&opts, 0, sizeof opts);
            opts.struct_size = (uint32_t)sizeof opts;
            opts.stage = NULLARC_AIR_NIR_STAGE_COMPUTE;
            opts.wave_size = 32u;
            opts.tg[0] = 64u;
            opts.tg[1] = 1u;
            opts.tg[2] = 1u;

            nullarc_air_nir_result res;
            memset(&res, 0, sizeof res);
            int rc = fn_cs(src, &opts, &res);
            uint32_t end_dw = last_dword(res.isa, res.isa_bytes);
            printf("CASE positive_repo_compute rc=%d isa_bytes=%zu wave=%u last_dw=0x%08x diag=\"%s\"\n",
                   rc, res.isa_bytes, res.wave_size, end_dw, res.diagnostic);
            CHECK(rc == NULLARC_AIR_NIR_OK, "positive repo compute compile rc==0");
            CHECK(res.isa != NULL && res.isa_bytes > 0u && (res.isa_bytes % 4u) == 0u,
                  "positive repo compute non-empty ISA");
            CHECK(res.wave_size == 32u, "positive repo compute wave_size==32");
            CHECK(end_dw == 0xbfb00000u, "positive repo compute ends in s_endpgm");
            fn_cs_free(&res);
            free(src);
        }
    }

    /* Positive 2: repo fragment graphics AIR fixture */
    if (frag_ll && fn_gfx && fn_gfx_free) {
        char *src = read_text_file(frag_ll);
        CHECK(src != NULL, "read fragment AIR fixture");
        if (src) {
            nullarc_air_nir_graphics_opts_t gopts;
            memset(&gopts, 0, sizeof gopts);
            gopts.struct_size = (uint32_t)sizeof gopts;
            gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
            gopts.wave_size = 32u;

            nullarc_air_nir_graphics_result_t gres;
            memset(&gres, 0, sizeof gres);
            int rc = fn_gfx(src, &gopts, &gres);
            uint32_t end_dw = last_dword(gres.isa, gres.isa_bytes);
            printf("CASE positive_repo_fragment rc=%d reason=%u isa_bytes=%zu wave=%u last_dw=0x%08x diag=\"%s\"\n",
                   rc, gres.reason, gres.isa_bytes, gres.wave_size, end_dw, gres.diagnostic);
            CHECK(rc == NULLARC_AIR_NIR_OK, "positive repo fragment compile rc==0");
            CHECK(gres.reason == NULLARC_AIR_NIR_GFX_REASON_OK, "positive repo fragment reason==OK");
            CHECK(gres.isa != NULL && gres.isa_bytes > 0u, "positive repo fragment non-empty ISA");
            CHECK(gres.wave_size == 32u, "positive repo fragment wave_size==32");
            CHECK(end_dw == 0xbfb00000u, "positive repo fragment ends in s_endpgm");
            fn_gfx_free(&gres);
            free(src);
        }
    }

    /* Positive 3: Apple-generated AIR text (decoded from Apple-compiled vertex shader) */
    if (apple_vs_ll && fn_gfx && fn_gfx_free) {
        char *src = read_text_file(apple_vs_ll);
        CHECK(src != NULL, "read Apple-generated vertex AIR text");
        if (src) {
            nullarc_air_nir_graphics_opts_t gopts;
            memset(&gopts, 0, sizeof gopts);
            gopts.struct_size = (uint32_t)sizeof gopts;
            gopts.stage = NULLARC_AIR_NIR_STAGE_VERTEX;
            gopts.wave_size = 32u;

            nullarc_air_nir_graphics_result_t gres;
            memset(&gres, 0, sizeof gres);
            int rc = fn_gfx(src, &gopts, &gres);
            uint32_t end_dw = last_dword(gres.isa, gres.isa_bytes);
            printf("CASE positive_apple_vertex rc=%d reason=%u isa_bytes=%zu wave=%u last_dw=0x%08x diag=\"%s\"\n",
                   rc, gres.reason, gres.isa_bytes, gres.wave_size, end_dw, gres.diagnostic);
            CHECK(rc == NULLARC_AIR_NIR_OK, "positive Apple vertex AIR compile rc==0");
            CHECK(gres.isa != NULL && gres.isa_bytes > 0u, "positive Apple vertex non-empty ISA");
            CHECK(gres.wave_size == 32u, "positive Apple vertex wave_size==32");
            CHECK(end_dw == 0xbfb00000u, "positive Apple vertex ends in s_endpgm");
            fn_gfx_free(&gres);
            free(src);
        }
    }

    /* Negative 1: malformed garbage IR -> fail-closed */
    if (fn_cs && fn_cs_free) {
        nullarc_air_nir_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.struct_size = (uint32_t)sizeof opts;
        opts.stage = NULLARC_AIR_NIR_STAGE_COMPUTE;
        opts.wave_size = 32u;
        opts.tg[0] = 64u;
        opts.tg[1] = 1u;
        opts.tg[2] = 1u;

        nullarc_air_nir_result res;
        memset(&res, 0, sizeof res);
        int rc = fn_cs("not valid llvm ir {{{ garbage", &opts, &res);
        printf("CASE negative_malformed_ir rc=%d isa_bytes=%zu diag=\"%s\"\n",
               rc, res.isa_bytes, res.diagnostic);
        CHECK(rc < 0, "negative malformed IR rejected");
        CHECK(res.isa == NULL && res.isa_bytes == 0u, "negative malformed IR emits no ISA");
        fn_cs_free(&res);
    }

    /* Negative 2: wave_size=64 violates Wave32 interlock -> fail-closed */
    if (fn_cs && fn_cs_free) {
        nullarc_air_nir_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.struct_size = (uint32_t)sizeof opts;
        opts.stage = NULLARC_AIR_NIR_STAGE_COMPUTE;
        opts.wave_size = 64u;
        opts.tg[0] = 64u;
        opts.tg[1] = 1u;
        opts.tg[2] = 1u;

        nullarc_air_nir_result res;
        memset(&res, 0, sizeof res);
        int rc = fn_cs("", &opts, &res);
        printf("CASE negative_wave64 rc=%d isa_bytes=%zu diag=\"%s\"\n",
               rc, res.isa_bytes, res.diagnostic);
        CHECK(rc == NULLARC_AIR_NIR_ERR_ARG, "negative wave64 returns ERR_ARG");
        CHECK(res.isa == NULL && res.isa_bytes == 0u, "negative wave64 emits no ISA");
        fn_cs_free(&res);
    }

    /* Negative 3: invalid graphics stage -> fail-closed */
    if (fn_gfx && fn_gfx_free) {
        nullarc_air_nir_graphics_opts_t gopts;
        memset(&gopts, 0, sizeof gopts);
        gopts.struct_size = (uint32_t)sizeof gopts;
        gopts.stage = 99u;
        gopts.wave_size = 32u;

        nullarc_air_nir_graphics_result_t gres;
        memset(&gres, 0, sizeof gres);
        int rc = fn_gfx("", &gopts, &gres);
        printf("CASE negative_bad_gfx_stage rc=%d reason=%u isa_bytes=%zu diag=\"%s\"\n",
               rc, gres.reason, gres.isa_bytes, gres.diagnostic);
        CHECK(rc < 0, "negative bad graphics stage rejected");
        CHECK(gres.isa == NULL && gres.isa_bytes == 0u, "negative bad graphics stage emits no ISA");
        fn_gfx_free(&gres);
    }

    /* Negative 4: unsupported AIR feature fixture -> fail-closed */
    if (unsupported_ll && fn_cs && fn_cs_free) {
        char *src = read_text_file(unsupported_ll);
        CHECK(src != NULL, "read unsupported AIR fixture");
        if (src) {
            nullarc_air_nir_opts opts;
            memset(&opts, 0, sizeof opts);
            opts.struct_size = (uint32_t)sizeof opts;
            opts.stage = NULLARC_AIR_NIR_STAGE_COMPUTE;
            opts.wave_size = 32u;
            opts.tg[0] = 64u;
            opts.tg[1] = 1u;
            opts.tg[2] = 1u;

            nullarc_air_nir_result res;
            memset(&res, 0, sizeof res);
            int rc = fn_cs(src, &opts, &res);
            printf("CASE negative_unsupported_air rc=%d isa_bytes=%zu diag=\"%s\"\n",
                   rc, res.isa_bytes, res.diagnostic);
            CHECK(rc < 0, "negative unsupported AIR rejected");
            CHECK(res.isa == NULL && res.isa_bytes == 0u, "negative unsupported AIR emits no ISA");
            fn_cs_free(&res);
            free(src);
        }
    }

    /* Runtime image & symbol isolation check */
    int saw_dylib = 0;
    int forbidden_images = 0;
    uint32_t nimg = _dyld_image_count();
    for (uint32_t i = 0; i < nimg; i++) {
        const char *img = _dyld_get_image_name(i);
        if (!img) continue;
        if (strstr(img, "libnullarc_air_nir.dylib") != NULL) saw_dylib = 1;
        if (is_forbidden_image(img)) {
            forbidden_images++;
            fprintf(stderr, "FAIL forbidden loaded image: %s\n", img);
        }
    }
    CHECK(saw_dylib == 1, "libnullarc_air_nir.dylib present in dyld image list");
    CHECK(forbidden_images == 0, "zero forbidden images in runtime dyld list");
    CHECK(dlsym(RTLD_DEFAULT, "LLVMContextCreate") == NULL, "LLVMContextCreate absent");
    CHECK(dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL, "vkCreateInstance absent");
    CHECK(dlsym(RTLD_DEFAULT, "nvmtl_translate") == NULL, "nvmtl_translate absent");

    dlclose(h);
    printf("air_nir_dylib_smoke: checks=%d failures=%d images=%u\n",
           g_checks, g_failures, nimg);
    return g_failures == 0 ? 0 : 1;
}
