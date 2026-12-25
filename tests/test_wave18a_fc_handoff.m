/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_wave18a_fc_handoff.m - Wave 18A-2 (Item 270) offline ObjC hand-off test.
 *
 * Exercises the real driver sources (NVMTLDevice.m umbrella: NVMTLObjects.m + NVMTLLibraryLoad.m) without
 * creating a Metal device, opening a Vulkan instance or submitting GPU work:
 *   - MTLFunctionConstantValues -> -[NVMTLLibrary newFunctionWithName:constantValues:error:] encodes the
 *     retained AIR->NIR function-constant table for fc_false (byte 0) and fc_true (byte 1), with distinct
 *     SHA-256 hashes and canonical strings;
 *   - the _needsLink deferral path and nvmtl_link_stage() carry _airFcSpecs/_airFcSpecStr/_airFcHash onto
 *     the rebuilt NVMTLFunction (Wave 18A-2 driver fix);
 *   - nvmtl_g2_pipeline_fc_specs() returns the linked stage's table, falls back to the descriptor's function
 *     when the linked stage lacks it, fails closed on a malformed table or a linked/descriptor mismatch, and
 *     is default-ON since Wave 18C (FC=0 remains the strict kill-switch overriding PHASE15=1);
 *   - the non-deferred translation path keeps the same metadata and nvmtl_link_stage() returns the function
 *     unchanged.
 *
 * A small fake libnvmtl_translate.dylib placed beside this binary supplies the visible-reference / link /
 * translate symbols; no real translator, Mesa, Metal device or GPU is touched.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
void nvlog(const char *fmt, ...);
@interface MTLIOAccelDevice : NSObject
@end
#import "NVMTLObjects.h"

/* Wave 18B (Item 272): G1 FC mirror gate and G2/loader FC gate for parity checks. */
extern int nvmtl_g1_runtime_fc_optin_enabled(const char *fc_env, const char *phase15_env);
extern int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env);

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static const char kAirDeferred[] =
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "define <4 x float> @w17_fs_fc(<2 x float> %uv) {\n"
    "entry:\n"
    "  %r = fadd fast <2 x float> %uv, %uv\n"
    "  ret <4 x float> zeroinitializer\n"
    "}\n"
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @w17_fs_fc, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!4}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!4 = !{i32 0, !\"air.fragment_input\", !\"air.center\", !\"air.perspective\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n"
    "NEEDS_LINK\n";

static const char kAirPlain[] =
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "define <4 x float> @w17_fs_fc(<2 x float> %uv) {\n"
    "entry:\n"
    "  %r = fadd fast <2 x float> %uv, %uv\n"
    "  ret <4 x float> zeroinitializer\n"
    "}\n"
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @w17_fs_fc, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!4}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!4 = !{i32 0, !\"air.fragment_input\", !\"air.center\", !\"air.perspective\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n";

static NVMTLLibrary *make_library(const char *air) {
    NVMTLLibrary *lib = [NVMTLLibrary new];
    lib->_fns = @{ @"w17_fs_fc": [NSData dataWithBytes:"\x03\x02\x23\x07" length:4] };
    lib->_airs = @{ @"w17_fs_fc": [NSString stringWithUTF8String:air] };
    lib->_stages = @{ @"w17_fs_fc": @"fragment" };
    lib->_externs = @[];
    return lib;
}

static NVMTLFunction *make_func(NVMTLLibrary *lib, bool val, NSError **err) {
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    [cv setConstantValue:&val type:MTLDataTypeBool atIndex:0];
    return (NVMTLFunction *)[lib newFunctionWithName:@"w17_fs_fc" constantValues:cv error:err];
}

static void check_fc_payload(NVMTLFunction *fn, uint8_t expected, const char *what) {
    CHECK(fn != nil);
    if (!fn) return;
    CHECK(fn->_airFcSpecs.length == sizeof(nullarc_air_nir_fc_spec_t));
    CHECK(fn->_airFcHash.length == 32);
    CHECK(fn->_airFcSpecStr.length > 0);
    if (fn->_airFcSpecs.length != sizeof(nullarc_air_nir_fc_spec_t)) return;
    const nullarc_air_nir_fc_spec_t *s = (const nullarc_air_nir_fc_spec_t *)fn->_airFcSpecs.bytes;
    CHECK(s->index == 0u);
    CHECK(s->data_type == NULLARC_AIR_NIR_FC_TYPE_BOOL);
    CHECK(s->byte_size == 1u);
    CHECK(s->value[0] == expected);
    CHECK(s->reserved == 0u);
    char needle[32];
    snprintf(needle, sizeof needle, "FC1|0:1:0%u", (unsigned)expected);
    CHECK([fn->_airFcSpecStr rangeOfString:[NSString stringWithUTF8String:needle]].location != NSNotFound);
    printf("%s: index=%u type=%u size=%u value=%u\n", what, s->index, s->data_type, s->byte_size, s->value[0]);
}

int main(void) {
    @autoreleasepool {
        /* Offline guards: no Vulkan/SASS init, no user cache writes, no AIR unroll. */
        setenv("NVMTL_DIRECT_SASS", "0", 1);
        setenv("NVMTL_SPVCACHE_OFF", "1", 1);
        setenv("NVMTL_FCCACHE_OFF", "1", 1);
        setenv("NVMTL_LINKCACHE_OFF", "1", 1);
        setenv("NVMTL_NO_AIR_UNROLL", "1", 1);
        setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
        NSString *cacheDir = [NSTemporaryDirectory() stringByAppendingFormat:@"nvmtl-wave18a-fc-%d", getpid()];
        [[NSFileManager defaultManager] createDirectoryAtPath:cacheDir withIntermediateDirectories:YES attributes:nil error:NULL];
        setenv("NVMTL_SPV_CACHE_DIR", cacheDir.UTF8String, 1);
        setenv("NVMTL_AIRCACHE", cacheDir.UTF8String, 1);

        setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
        setenv("NVMTL_AIR_COMPILER_FC", "1", 1);

        /* ---- 1. MTLFunctionConstantValues -> newFunctionWithName:constantValues: (deferred _needsLink) ---- */
        NVMTLLibrary *lib = make_library(kAirDeferred);
        NSError *err = nil;
        NVMTLFunction *ff = make_func(lib, false, &err);
        NVMTLFunction *ft = make_func(lib, true, &err);
        CHECK(ff != nil);
        CHECK(ft != nil);
        if (!ff || !ft) {
            fprintf(stderr, "newFunctionWithName:constantValues: failed: %s\n",
                    err.localizedDescription.UTF8String ?: "(no error)");
            return 1;
        }
        CHECK(ff->_needsLink == YES);
        CHECK(ft->_needsLink == YES);
        check_fc_payload(ff, 0u, "fc_false");
        check_fc_payload(ft, 1u, "fc_true");
        CHECK(![ff->_airFcHash isEqualToData:ft->_airFcHash]);
        CHECK(![ff->_airFcSpecStr isEqualToString:ft->_airFcSpecStr]);

        /* ---- 2. nvmtl_link_stage() _needsLink rebuild preserves the FC hand-off ---- */
        err = nil;
        id lkf = nvmtl_link_stage(ff, nil, nil, &err);
        id lkt = nvmtl_link_stage(ft, nil, nil, &err);
        CHECK(lkf != nil);
        CHECK(lkt != nil);
        if (!lkf || !lkt) {
            fprintf(stderr, "nvmtl_link_stage failed: %s\n", err.localizedDescription.UTF8String ?: "(no error)");
            return 1;
        }
        CHECK(lkf != (id)ff);
        CHECK(lkt != (id)ft);
        NVMTLFunction *nf = (NVMTLFunction *)lkf;
        NVMTLFunction *nt = (NVMTLFunction *)lkt;
        check_fc_payload(nf, 0u, "linked_fc_false");
        check_fc_payload(nt, 1u, "linked_fc_true");
        CHECK([nf->_airFcHash isEqualToData:ff->_airFcHash]);
        CHECK([nt->_airFcHash isEqualToData:ft->_airFcHash]);
        CHECK([nf->_airFcSpecStr isEqualToString:ff->_airFcSpecStr]);
        CHECK([nt->_airFcSpecStr isEqualToString:ft->_airFcSpecStr]);
        CHECK(![nf->_airFcHash isEqualToData:nt->_airFcHash]);

        /* ---- 3. nvmtl_g2_pipeline_fc_specs(): linked stage, fallback, mismatch, malformed, opt-in ---- */
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.fragmentFunction = ft;

        const nullarc_air_nir_fc_spec_t *specs = NULL;
        uint32_t nspecs = 0u;
        const char *specStr = NULL;

        NVMTLRenderPipelineState *ps = [NVMTLRenderPipelineState new];
        ps->_descriptor = d;
        ps->_linkedFrag = nt;
        CHECK(nvmtl_g2_pipeline_fc_specs(ps, 1, &specs, &nspecs, &specStr) == 1);
        CHECK(specs != NULL && nspecs == 1u);
        if (specs && nspecs == 1u) {
            CHECK(specs->index == 0u && specs->data_type == NULLARC_AIR_NIR_FC_TYPE_BOOL);
            CHECK(specs->value[0] == 1u);
        }
        CHECK(specStr && strstr(specStr, "FC1|0:1:01") != NULL);

        /* false pipeline linked stage */
        NVMTLRenderPipelineState *psf = [NVMTLRenderPipelineState new];
        MTLRenderPipelineDescriptor *df = [MTLRenderPipelineDescriptor new];
        df.fragmentFunction = ff;
        psf->_descriptor = df;
        psf->_linkedFrag = nf;
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(psf, 1, &specs, &nspecs, &specStr) == 1);
        CHECK(specs && nspecs == 1u && specs->value[0] == 0u);
        CHECK(specStr && strstr(specStr, "FC1|0:1:00") != NULL);

        /* linked stage has no FC metadata: fall back to the descriptor's function */
        NVMTLFunction *bare = [NVMTLFunction new];
        bare->_fname = @"bare";
        NVMTLRenderPipelineState *psfb = [NVMTLRenderPipelineState new];
        psfb->_descriptor = d;
        psfb->_linkedFrag = bare;
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(psfb, 1, &specs, &nspecs, &specStr) == 1);
        CHECK(specs && nspecs == 1u && specs->value[0] == 1u);

        /* no linked stage at all: fall back to the descriptor's function */
        NVMTLRenderPipelineState *psn = [NVMTLRenderPipelineState new];
        psn->_descriptor = d;
        psn->_linkedFrag = nil;
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(psn, 1, &specs, &nspecs, &specStr) == 1);
        CHECK(specs && nspecs == 1u && specs->value[0] == 1u);

        /* linked stage and descriptor disagree: fail closed */
        NVMTLRenderPipelineState *psm = [NVMTLRenderPipelineState new];
        psm->_descriptor = d;
        psm->_linkedFrag = nf;
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(psm, 1, &specs, &nspecs, &specStr) == 0);
        CHECK(specs == NULL && nspecs == 0u && specStr == NULL);

        /* malformed _airFcSpecs length: fail closed even with a valid descriptor function */
        NVMTLFunction *bad = [NVMTLFunction new];
        bad->_airFcSpecs = [NSData dataWithBytes:"x" length:1];
        NVMTLRenderPipelineState *psb = [NVMTLRenderPipelineState new];
        psb->_descriptor = d;
        psb->_linkedFrag = bad;
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(psb, 1, &specs, &nspecs, &specStr) == 0);

        /* Wave 18C (Item 273): FC is graduated default-ON; FC=0 is the strict kill-switch (overrides PHASE15=1). */
        unsetenv("NVMTL_AIR_COMPILER_FC");
        unsetenv("NVMTL_AIR_COMPILER_PHASE15");
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(ps, 1, &specs, &nspecs, &specStr) == 1);
        CHECK(specs != NULL && nspecs == 1u);
        setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
        setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(ps, 1, &specs, &nspecs, &specStr) == 0);
        CHECK(specs == NULL && nspecs == 0u && specStr == NULL);
        setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
        unsetenv("NVMTL_AIR_COMPILER_PHASE15");
        specs = NULL; nspecs = 0u; specStr = NULL;
        CHECK(nvmtl_g2_pipeline_fc_specs(ps, 1, &specs, &nspecs, &specStr) == 1);

        /* VS stage has no function constants */
        CHECK(nvmtl_g2_pipeline_fc_specs(ps, 0, &specs, &nspecs, &specStr) == 0);

        /* ---- 4. non-deferred translate path keeps the same metadata; link_stage is identity ---- */
        NVMTLLibrary *plainLib = make_library(kAirPlain);
        NSError *perr = nil;
        NVMTLFunction *pf = make_func(plainLib, false, &perr);
        NVMTLFunction *pt = make_func(plainLib, true, &perr);
        CHECK(pf != nil);
        CHECK(pt != nil);
        if (pf && pt) {
            CHECK(pf->_needsLink == NO);
            CHECK(pt->_needsLink == NO);
            check_fc_payload(pf, 0u, "plain_fc_false");
            check_fc_payload(pt, 1u, "plain_fc_true");
            CHECK(![pf->_airFcHash isEqualToData:pt->_airFcHash]);
            err = nil;
            id same = nvmtl_link_stage(pf, nil, nil, &err);
            CHECK(same == (id)pf);
            check_fc_payload((NVMTLFunction *)same, 0u, "plain_after_link_stage");
        }

        /* ---- 5. Wave 18B (Item 272) / Wave 18C (Item 273): G1/G2 FC gate parity across all (PHASE15, FC) ---- */
        {
            const struct { const char *p15; const char *fc; int want; } gate_cases[] = {
                { NULL, NULL, 1 },   /* Wave 18C: FC unset is default-ON */
                { "1", NULL, 1 },
                { "1", "0", 0 },     /* strict kill-switch overrides PHASE15=1 */
                { "1", "1", 1 },
                { NULL, "1", 1 },
                { NULL, "true", 0 },
                { "0", "1", 1 },
                { "1", "true", 1 },
                { "true", "1", 1 },
            };
            int parity_ok = 1;
            for (size_t i = 0; i < sizeof gate_cases / sizeof gate_cases[0]; i++) {
                const int g2 = nvmtl_air_nir_fc_selected(gate_cases[i].p15, gate_cases[i].fc);
                const int g1 = nvmtl_g1_runtime_fc_optin_enabled(gate_cases[i].fc, gate_cases[i].p15);
                CHECK(g2 == gate_cases[i].want);
                CHECK(g1 == g2);
                if (g1 != g2 || g2 != gate_cases[i].want) parity_ok = 0;
            }
            printf("fc_gate_parity: %s cases=%zu\n", parity_ok ? "PASS" : "FAIL",
                   sizeof gate_cases / sizeof gate_cases[0]);
        }

        [[NSFileManager defaultManager] removeItemAtPath:cacheDir error:NULL];

        printf("test_wave18a_fc_handoff: %s (%d checks)\n", g_failures ? "FAIL" : "PASS", g_checks);
        return g_failures ? 1 : 0;
    }
}
