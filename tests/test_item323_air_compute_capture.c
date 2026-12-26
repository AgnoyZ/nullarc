/*
 * NullArc - Item 323 strict native NVSC compute pipeline + offline capture tests.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored version-2 LLVM bitcode fixtures (test-local writer, no
 * LLVM tools/code/imports) exercise the production gateway v3 BUFFER_OPS subset,
 * strict compile NVSC v2 serialization, the pure-C NVSC pipeline/capture module
 * (real native dispatch preparation + PM4 packet-walk gate, no submission) and
 * an independent reference evaluator. Optional real Mesa NIR/ACO release/debug
 * parity runs when the runner passes a built libnullarc_air_nir.dylib.
 */
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_air_compute_capture.h"
#include "nvmtl_cache_rec.h"
#ifndef ITEM323_NO_FRONTEND
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_isa_cache.h"
#include "nvmtl_air_strict_compile.h"
#include <dlfcn.h>
#endif
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "item323_air_fixture.h"

/* ---- Item 323 test counters, forbidden probes and tiny helpers ---- */
static int g_decode_calls;
static int g_decode_ex_calls;
static int g_text_calls;
static int g_decode_fail;
int g_forbidden_calls;
void *nvmtl_test_forbidden_dlopen(const char *p, int m);
void *nvmtl_test_forbidden_dlsym(void *h, const char *s);
int nvmtl_test_forbidden_posix_spawn(void *pid, const char *path, const void *fa,
                                     const void *attr, char *const argv[], char *const envp[]);
int nvmtl_test_forbidden_LLVMParseBitcodeInContext2(void *c, void *b, void **m);
void *nvmtl_test_forbidden_LLVMRunPasses(void *m, const char *p, void *t, void *o);
int nvmtl_test_forbidden_nvmtl_run_air_opt(const char *i, const char *o);
void *nvmtl_test_forbidden_nvmtl_xlate_ready(void);
void *nvmtl_test_forbidden_dlopen(const char *p, int m)
{ (void)p; (void)m; g_forbidden_calls++; return NULL; }
void *nvmtl_test_forbidden_dlsym(void *h, const char *s)
{ (void)h; (void)s; g_forbidden_calls++; return NULL; }
int nvmtl_test_forbidden_posix_spawn(void *pid, const char *path, const void *fa,
                                     const void *attr, char *const argv[], char *const envp[])
{ (void)pid; (void)path; (void)fa; (void)attr; (void)argv; (void)envp; g_forbidden_calls++; return ENOSYS; }
int nvmtl_test_forbidden_LLVMParseBitcodeInContext2(void *c, void *b, void **m)
{ (void)c; (void)b; (void)m; g_forbidden_calls++; return 1; }
void *nvmtl_test_forbidden_LLVMRunPasses(void *m, const char *p, void *t, void *o)
{ (void)m; (void)p; (void)t; (void)o; g_forbidden_calls++; return NULL; }
int nvmtl_test_forbidden_nvmtl_run_air_opt(const char *i, const char *o)
{ (void)i; (void)o; g_forbidden_calls++; return 0; }
void *nvmtl_test_forbidden_nvmtl_xlate_ready(void)
{ g_forbidden_calls++; return NULL; }

int gw_test_decode_semantic(const uint8_t *air, size_t air_size,
                            nvmtl_air_decode_info_t *info,
                            nvmtl_air_sem_module_t *mod,
                            nvmtl_air_decode_error_t *err);
int gw_test_decode_semantic_ex(const uint8_t *air, size_t air_size, uint32_t flags,
                               nvmtl_air_decode_info_t *info,
                               nvmtl_air_sem_module_t *mod,
                               nvmtl_air_decode_error_t *err);
int gw_test_decode_to_text(const nvmtl_air_sem_module_t *mod,
                           char *out, size_t out_cap, size_t *out_len,
                           nvmtl_air_decode_error_t *err);
static int inject_decode_error(nvmtl_air_decode_info_t *info,
                               nvmtl_air_sem_module_t *mod,
                               nvmtl_air_decode_error_t *err)
{
    if (info) memset(info, 0, sizeof *info);
    if (mod) memset(mod, 0, sizeof *mod);
    if (err) {
        memset(err, 0, sizeof *err);
        err->status = NVMTL_AIR_DECODE_ERR_MALFORMED;
        err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        err->record_code = UINT32_MAX;
        err->abbrev_id = UINT32_MAX;
    }
    return NVMTL_AIR_DECODE_ERR_MALFORMED;
}
int gw_test_decode_semantic(const uint8_t *air, size_t air_size,
                            nvmtl_air_decode_info_t *info,
                            nvmtl_air_sem_module_t *mod,
                            nvmtl_air_decode_error_t *err)
{
    g_decode_calls++;
    if (g_decode_fail) return inject_decode_error(info, mod, err);
    return nvmtl_air_decode_semantic(air, air_size, info, mod, err);
}
int gw_test_decode_semantic_ex(const uint8_t *air, size_t air_size, uint32_t flags,
                               nvmtl_air_decode_info_t *info,
                               nvmtl_air_sem_module_t *mod,
                               nvmtl_air_decode_error_t *err)
{
    g_decode_ex_calls++;
    if (g_decode_fail) return inject_decode_error(info, mod, err);
    return nvmtl_air_decode_semantic_ex(air, air_size, flags, info, mod, err);
}
int gw_test_decode_to_text(const nvmtl_air_sem_module_t *mod,
                           char *out, size_t out_cap, size_t *out_len,
                           nvmtl_air_decode_error_t *err)
{
    g_text_calls++;
    if (g_decode_fail) {
        if (err) {
            memset(err, 0, sizeof *err);
            err->status = NVMTL_AIR_DECODE_ERR_MALFORMED;
            err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
            err->record_code = UINT32_MAX;
            err->abbrev_id = UINT32_MAX;
        }
        if (out && out_cap) out[0] = 0;
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    }
    return nvmtl_air_decode_to_text(mod, out, out_cap, out_len, err);
}
static void reset_counts(void)
{
    g_decode_calls = g_decode_ex_calls = g_text_calls = 0;
    g_decode_fail = 0;
}

static int mkdir_one(const char *p)
{
    if (mkdir(p, 0700) == 0) return 1;
    return errno == EEXIST;
}
static int write_file_mem(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    const int ok = len == 0u || fwrite(data, 1u, len, f) == len;
    fclose(f);
    return ok;
}
static uint8_t *read_file_mem(const char *path, size_t *out_len)
{
    *out_len = 0u;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    const long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *b = (uint8_t *)malloc((size_t)n ? (size_t)n : 1u);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1u, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)n;
    return b;
}
static int gateway_path_for(const char *cdir, const fixture_t *fx,
                            uint32_t stage, const char *entry, uint32_t opts,
                            char *path, size_t cap)
{
    char key[65];
    int rc = entry
        ? nullarc_air_gateway_cache_key(fx->data, fx->size, stage, entry, opts, key)
        : nullarc_air_gateway_cache_key_auto(fx->data, fx->size, opts, key);
    if (rc != NVMTL_AIR_GATEWAY_OK) return 0;
    const int w = snprintf(path, cap, "%s/%s/%s%s", cdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE,
                           key, NVMTL_AIR_GATEWAY_CACHE_EXT);
    return w > 0 && (size_t)w < cap;
}

/* ---- independent evaluator over the decoded semantic model ---- */
#define EVAL_MAX_VALS 32u
static int eval_resolve(const nvmtl_air_sem_module_t *mod, const uint64_t *args,
                        const uint64_t *inst_vals,
                        const nvmtl_air_sem_value_t *v, uint64_t *out)
{
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) {
        if (v->index >= mod->functions[0].param_count) return 0;
        *out = args[v->index];
        return 1;
    }
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (v->index >= mod->functions[0].inst_count) return 0;
        *out = inst_vals[v->index];
        return 1;
    }
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (v->index >= mod->const_count) return 0;
        *out = mod->constants[v->index].bits;
        return 1;
    }
    return 0;
}
static int eval_kernel(const nvmtl_air_sem_module_t *mod,
                       uint32_t bufs[2][4], uint32_t gid)
{
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->inst_count > NVMTL_AIR_SEM_MAX_INSTRS) return 0;
    uint64_t args[MAX_PARAMS];
    uint64_t vals[NVMTL_AIR_SEM_MAX_INSTRS];
    memset(args, 0, sizeof args);
    memset(vals, 0, sizeof vals);
    for (uint32_t i = 0; i < fn->param_count; i++) {
        const nvmtl_air_sem_arg_t *a = &fn->arg_info[i];
        if (a->kind == NVMTL_AIR_SEM_ARG_KIND_BUFFER)
            args[i] = ((uint64_t)a->location_index << 32);
        else if (a->kind == NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID)
            args[i] = gid;
        else
            return 0;
    }
    for (uint32_t i = 0; i < fn->inst_count; i++) {
        const nvmtl_air_sem_inst_t *in = &fn->insts[i];
        uint64_t a = 0, b = 0;
        switch (in->kind) {
        case NVMTL_AIR_SEM_INST_CAST:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a)) return 0;
            if (in->opcode == NVMTL_AIR_SEM_CAST_ZEXT) vals[i] = (uint32_t)a;
            else if (in->opcode == NVMTL_AIR_SEM_CAST_SEXT) vals[i] = (uint64_t)(int64_t)(int32_t)a;
            else return 0;
            break;
        case NVMTL_AIR_SEM_INST_GEP: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            const uint32_t bid = (uint32_t)(a >> 32);
            const uint32_t off = (uint32_t)(a & 0xffffffffu);
            const uint32_t noff = off + (uint32_t)(b * 4u);
            vals[i] = ((uint64_t)bid << 32) | noff;
            break;
        }
        case NVMTL_AIR_SEM_INST_LOAD: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a)) return 0;
            const uint32_t bid = (uint32_t)(a >> 32);
            const uint32_t off = (uint32_t)(a & 0xffffffffu);
            if (bid >= 2u || (off % 4u) != 0u || off / 4u >= 4u) return 0;
            vals[i] = bufs[bid][off / 4u];
            break;
        }
        case NVMTL_AIR_SEM_INST_ADD:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            vals[i] = (uint32_t)(a + b);
            break;
        case NVMTL_AIR_SEM_INST_STORE: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            const uint32_t bid = (uint32_t)(b >> 32);
            const uint32_t off = (uint32_t)(b & 0xffffffffu);
            if (bid >= 2u || (off % 4u) != 0u || off / 4u >= 4u) return 0;
            bufs[bid][off / 4u] = (uint32_t)a;
            break;
        }
        default:
            return 0;
        }
    }
    (void)EVAL_MAX_VALS;
    return 1;
}

static void expect_gateway_text(const nvmtl_air_gateway_result_t *r, const char *want)
{
    CHECK(r->text != NULL);
    if (!r->text) return;
    CHECK_EQ(r->text_len, strlen(want));
    CHECK_STR(r->text, want);
}

/* ---- gateway v3 BUFFER_OPS + isolated cache tests (hermetic) ---- */
static void test_gateway_buffer_ops(const char *root)
{
    char cdir[PATH_MAX], v2dir[PATH_MAX], v2file[PATH_MAX], recpath[PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/gw323", root);
    CHECK(mkdir_one(cdir));
    snprintf(v2dir, sizeof v2dir, "%s/air-cache-gateway-v2", cdir);
    CHECK(mkdir_one(v2dir));
    snprintf(v2file, sizeof v2file, "%s/legacy-v2.airgw", v2dir);
    static const char v2sent[] = "legacy v2 gateway namespace sentinel\n";
    CHECK(write_file_mem(v2file, v2sent, sizeof v2sent - 1u));

    struct { void (*mk)(spec_t *, meta_handles_t *); const char *entry; const char *golden;
             uint32_t nbuf; uint32_t access[2]; uint32_t flags[2]; uint32_t has_tp; } cases[] = {
        { make_add_one, "item319_add_one", kGoldenAddOne, 1u, {3u, 0u}, {3u, 0u}, 1u },
        { make_add_seven, "item319_add_seven", kGoldenAddSeven, 1u, {3u, 0u}, {3u, 0u}, 1u },
        { make_two_buffers, "item319_add_two_buffers", kGoldenTwoBuffers, 2u, {2u, 1u}, {3u, 3u}, 1u },
        { make_flagged, "item319_add_flagged", kGoldenFlagged, 2u, {2u, 1u}, {3u, 3u}, 1u },
        { make_at0, "item319_add_at0", kGoldenAt0, 1u, {3u, 0u}, {1u, 0u}, 0u },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        spec_t s; meta_handles_t h; fixture_t fx;
        memset(&s, 0, sizeof s);
        cases[i].mk(&s, &h);
        build_fixture(&s, &fx);
        char entry[64];
        snprintf(entry, sizeof entry, "%s", cases[i].entry);
        /* The fixture struct name is the entry name; golden text matches it. */
        nvmtl_air_gateway_result_t cold, warm, warm2;
        nvmtl_air_gateway_diag_t dc, dw;
        reset_counts();
        g_forbidden_calls = 0;
        const int grc = nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, NULL,
                                                        cdir, 0u, &cold, &dc);
        if (grc != NVMTL_AIR_GATEWAY_OK)
            fprintf(stderr, "DEBUG gateway %s rc=%d dec=%d block=%u rec=%u guard=%d\n",
                    entry, grc, dc.decode_status, dc.decode_block_id, dc.decode_record_code,
                    dc.guard_reason);
        CHECK_EQ(grc, NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&cold, cases[i].golden);
        CHECK_EQ(cold.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(cold.stage, NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
        CHECK_STR(cold.entry_name, entry);
        CHECK_EQ(dc.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
        CHECK_EQ(dc.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(dc.decoder_id, NVMTL_AIR_GATEWAY_DECODER_ID_V3);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK(cold.compute.present == 1u);
        CHECK_EQ(cold.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(cold.compute.n_buffers, cases[i].nbuf);
        CHECK_EQ(cold.compute.n_scalars, 0u);
        CHECK_EQ(cold.compute.has_thread_position, cases[i].has_tp);
        CHECK_EQ(cold.compute.buffer_type_size[0], 4u);
        CHECK_EQ(cold.compute.buffer_type_align[0], 4u);
        for (uint32_t b = 0; b < cases[i].nbuf; b++) {
            CHECK_EQ(cold.compute.buffer_binding[b], b);
            CHECK_EQ(cold.compute.buffer_access[b], cases[i].access[b]);
            CHECK_EQ(cold.compute.buffer_flags[b], cases[i].flags[b]);
        }
        CHECK_EQ(g_decode_calls + g_decode_ex_calls >= 1, 1);
        CHECK_EQ(g_text_calls, 1);
        if (i == 0u) CHECK_EQ(g_decode_ex_calls, 2); /* FLOAT_VECTOR refused + BUFFER_OPS decode */
        nullarc_air_gateway_free(&cold);

        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, NULL,
                                                        cdir, 0u, &warm, &dw),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&warm, cases[i].golden);
        CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(dw.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
        CHECK_EQ(dw.decoder_id, NVMTL_AIR_GATEWAY_DECODER_ID_V3);
        CHECK_EQ(g_decode_calls + g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(warm.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(warm.compute.n_buffers, cases[i].nbuf);
        for (uint32_t b = 0; b < cases[i].nbuf; b++) {
            CHECK_EQ(warm.compute.buffer_access[b], cases[i].access[b]);
            CHECK_EQ(warm.compute.buffer_flags[b], cases[i].flags[b]);
        }
        nullarc_air_gateway_free(&warm);

        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE, entry,
                                                   cdir, 0u, &warm2, &dw),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&warm2, cases[i].golden);
        CHECK_EQ(warm2.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(g_text_calls, 1);
        nullarc_air_gateway_free(&warm2);
        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE, entry,
                                                   cdir, 0u, &warm2, &dw),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&warm2, cases[i].golden);
        CHECK_EQ(warm2.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(g_decode_calls + g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        nullarc_air_gateway_free(&warm2);
    }

    /* Legacy v2 namespace is never touched. */
    size_t v2n = 0u;
    uint8_t *v2b = read_file_mem(v2file, &v2n);
    CHECK(v2b != NULL);
    if (v2b) {
        CHECK_EQ(v2n, sizeof v2sent - 1u);
        CHECK(memcmp(v2b, v2sent, v2n) == 0);
        free(v2b);
    }
    /* v2 directory still only contains the sentinel. */
    {
        DIR *d = opendir(v2dir);
        int count = 0;
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) count++;
            }
            closedir(d);
        }
        CHECK_EQ(count, 1);
    }

    /* Corrupt v3 record is rejected and regenerated; summary-only payload
     * mutation is refused without changing the returned text. */
    {
        spec_t s; meta_handles_t h; fixture_t fx;
        make_add_one(&s, &h);
        build_fixture(&s, &fx);
        CHECK(gateway_path_for(cdir, &fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                               "item319_add_one", 0u, recpath, sizeof recpath));
        CHECK(write_file_mem(recpath, "junk", 4u));
        nvmtl_air_gateway_result_t r; nvmtl_air_gateway_diag_t d;
        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_one", cdir, 0u, &r, &d),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&r, kGoldenAddOne);
        CHECK_EQ(r.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(d.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(d.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(g_decode_ex_calls, 1);
        nullarc_air_gateway_free(&r);

        size_t flen = 0u;
        uint8_t *fb = read_file_mem(recpath, &flen);
        CHECK(fb != NULL);
        if (fb) {
            const uint8_t *pl = NULL; size_t plen = 0u;
            CHECK_EQ(nvmtl_cache_decode(fb, flen, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                        NVMTL_AIR_GATEWAY_RECORD_KIND, &pl, &plen),
                     NVMTL_CACHE_OK);
            if (pl && plen > NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES) {
                uint8_t *mut = (uint8_t *)malloc(plen);
                CHECK(mut != NULL);
                if (mut) {
                    memcpy(mut, pl, plen);
                    nvmtl_cache_put32(mut + NVMTL_AIR_GATEWAY_COMPUTE_SUMMARY_OFFSET + 4u, 9u); /* mode */
                    const size_t rl = nvmtl_cache_encoded_size(plen);
                    uint8_t *rec = (uint8_t *)malloc(rl);
                    CHECK(rec != NULL);
                    if (rec) {
                        CHECK_EQ(nvmtl_cache_encode(rec, rl, mut, plen,
                                                    NVMTL_AIR_GATEWAY_RECORD_KIND), 0);
                        CHECK(write_file_mem(recpath, rec, rl));
                        free(rec);
                    }
                    free(mut);
                }
                reset_counts();
                CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                           NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                           "item319_add_one", cdir, 0u, &r, &d),
                         NVMTL_AIR_GATEWAY_OK);
                expect_gateway_text(&r, kGoldenAddOne);
                CHECK_EQ(r.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
                CHECK_EQ(d.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
                CHECK_EQ(d.cache_reason, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT);
                nullarc_air_gateway_free(&r);
            }
            free(fb);
        }
    }

    /* Unsupported semantics fail closed (read-only buffer with a store). */
    {
        spec_t s; meta_handles_t h; fixture_t fx;
        memset(&s, 0, sizeof s); memset(&h, 0, sizeof h);
        s.name = "item323_ro_store";
        s.triple = "air64_v28-apple-macosx26.7.0";
        s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
        s.declare_blocks = 1u; s.emit_metadata = 1; s.emit_function = 1;
        (void)ty_void(&s); (void)ty_ptr(&s, 1u); (void)ty_i32(&s); (void)ty_i64(&s);
        uint32_t pt[2] = { 1u, 2u };
        s.fn_ty = ty_func(&s, 0u, pt, 2u);
        add_i32_consts(&s);
        const uint64_t i_cast[] = { 1, 3, 1 };
        const uint64_t i_gep[] = { 3, 2, 3, 1 };
        const uint64_t i_load[] = { 1, 2, 3, 0 };
        const uint64_t i_add[] = { 1, 8, 0 };
        const uint64_t i_store[] = { 3, 1, 3, 0 };
        add_inst(&s, 3u, i_cast, 3u);
        add_inst(&s, 43u, i_gep, 4u);
        add_inst(&s, 20u, i_load, 4u);
        add_inst(&s, 2u, i_add, 3u);
        add_inst(&s, 44u, i_store, 4u);
        add_inst(&s, 10u, NULL, 0u);
        add_buf_meta(&s, 2u, VID_C0, VID_C0, VID_C1, VID_C1, VID_C4, VID_C4,
                     "air.read", "buf", &h.buf[0]);
        h.nbuf = 1;
        add_tp_meta(&s, 2u, VID_C1, "tid", &h.tp);
        h.has_tp = 1;
        int args[2] = { h.buf[0].node, h.tp.node };
        finish_kernel_meta(&s, 1u, args, 2, 1, &h);
        build_fixture(&s, &fx);
        nvmtl_air_gateway_result_t r; nvmtl_air_gateway_diag_t d;
        CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, NULL,
                                                        cdir, 0u, &r, &d),
                 NVMTL_AIR_GATEWAY_ERR_DECODE);
        CHECK(r.text == NULL);
        CHECK_EQ(g_forbidden_calls, 0);
    }
}

/* ---- strict NVSC pipeline/capture tests ---- */
static void check_pipeline_capture_add_one(const nvmtl_air_compute_pipeline_t *pipe,
                                           uint64_t expected_isa_fnv)
{
    nvmtl_air_compute_pipeline_info_t info;
    CHECK_EQ(nvmtl_air_compute_pipeline_info(pipe, &info), NVMTL_AIR_COMPUTE_OK);
    CHECK_STR(info.entry_name, "item319_add_one");
    CHECK_EQ(info.stage, NVMTL_AIR_NVSC_STAGE_COMPUTE);
    CHECK_EQ(info.native_kind, NVMTL_AIR_NVSC_NATIVE_COMPUTE);
    CHECK_EQ(info.mode, NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS);
    CHECK_EQ(info.n_buffers, 1u);
    CHECK_EQ(info.n_scalars, 0u);
    CHECK_EQ(info.wave_size, 32u);
    CHECK_EQ(info.isa_bytes >= 4u, 1);
    CHECK_EQ(info.buffer_binding[0], 0u);
    CHECK_EQ(info.buffer_access[0], 3u);
    CHECK_EQ(info.buffer_flags[0], NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED |
                                   NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT);
    CHECK_EQ(info.has_thread_position, 1u);
    CHECK_EQ(info.tg[0], 64u);
    CHECK_EQ(info.tg[1], 1u);
    CHECK_EQ(info.tg[2], 1u);
    if (expected_isa_fnv) CHECK(info.isa_fnv1a64 == expected_isa_fnv);

    nvmtl_air_compute_capture_t *cap = NULL;
    char err[256]; err[0] = 0;
    CHECK_EQ(nvmtl_air_compute_capture_create(&cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    CHECK(cap != NULL);
    if (!cap) return;
    /* Missing pipeline, missing binding, invalid index/alignment/bounds/lifetime. */
    uint32_t grid[3] = { 1u, 1u, 1u }, tg[3] = { 64u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE);
    CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, (nvmtl_air_compute_pipeline_t *)pipe),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_BIND_UNBOUND);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 0u, 256u),
             NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME);
    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x1000u, 0x700000000000ull, 256u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 32u, 0x1000u, 0u, 256u),
             NVMTL_AIR_COMPUTE_ERR_BIND_INDEX);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 1u, 256u),
             NVMTL_AIR_COMPUTE_ERR_BIND_ALIGN);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 0u, 128u),
             NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS);
    uint32_t badtg[3] = { 32u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 0u, 256u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, badtg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG);
    uint32_t badgrid[3] = { 1u, 1u, 2u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, badgrid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID);
    /* 2 grid blocks / 128 threads need 512 bytes; 256 is too short. */
    uint32_t grid2[3] = { 2u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid2, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS);
    /* Resource release before first bind fails; capture-held lifetime succeeds. */
    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x2000u, 0x710000000000ull, 64u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_resource_release(cap, 0x2000u), NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 1u, 0x2000u, 0u, 64u),
             NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME);
    CHECK_EQ(nvmtl_air_compute_capture_resource_release(cap, 0x1000u), NVMTL_AIR_COMPUTE_OK);
    uint32_t refs = 0u;
    CHECK_EQ(nvmtl_air_compute_capture_resource_refs(cap, 0x1000u, &refs), NVMTL_AIR_COMPUTE_OK);
    CHECK(refs >= 1u);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(cap), 1u);
    CHECK_EQ(nvmtl_air_compute_capture_resource_refs(cap, 0x1000u, &refs), NVMTL_AIR_COMPUTE_OK);
    CHECK(refs >= 2u);
    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    nvmtl_air_compute_dispatch_record_t rec;
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &rec), NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(rec.buffer_count, 1u);
    CHECK_EQ(rec.buffer_binding[0], 0u);
    CHECK_EQ(rec.buffer_offset[0], 0u);
    CHECK_EQ(rec.buffer_length[0], 256u);
    CHECK_EQ(rec.buffer_required[0], 256u);
    CHECK_EQ(rec.buffer_access[0], 3u);
    CHECK_EQ(rec.x_threads, 64u);
    CHECK_EQ(rec.pm4_status, (long long)NVMTL_PM4_OK);
    CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS);
    CHECK_EQ(rec.n_user_data, info.user_sgpr_count);
    CHECK_EQ(rec.n_user_data, 2u);
    const uint64_t va = 0x700000000000ull;
    CHECK_EQ(rec.user_data[0], (uint32_t)(va & 0xFFFFFFFFu));
    CHECK_EQ(rec.user_data[1], (uint32_t)(va >> 32));
    CHECK(rec.pipeline.isa_fnv1a64 == info.isa_fnv1a64);
    printf("EVIDENCE item323_add_one isa_bytes=%u instructions=%u vgprs=%u sgprs=%u "
           "rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x user_sgprs=%u buffers=%u binding=%u "
           "access=%u flags=%u tg=%ux%ux%u fnv1a=%016llx pm4_dwords=%u pm4_first=0x%08x pm4_last=0x%08x\n",
           info.isa_bytes, info.instructions, info.vgprs, info.sgprs,
           info.rsrc1, info.rsrc2, info.rsrc3, info.user_sgpr_count, info.n_buffers,
           info.buffer_binding[0], info.buffer_access[0], info.buffer_flags[0],
           info.tg[0], info.tg[1], info.tg[2], (unsigned long long)info.isa_fnv1a64,
           rec.pm4_dwords, rec.pm4_ib[0], rec.pm4_ib[rec.pm4_dwords - 1u]);
    /* dispatchThreads equivalent */
    nvmtl_air_compute_capture_unbind_buffer(cap, 0u);
    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x3000u, 0x720000000000ull, 512u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x3000u, 0u, 512u),
             NVMTL_AIR_COMPUTE_OK);
    uint32_t threads[3] = { 128u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_threads(cap, threads, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(cap), 2u);
    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    nvmtl_air_compute_capture_destroy(cap);
}

static void test_synthetic_pipeline_capture(void)
{
    uint8_t blob[NVMTL_AIR_NVSC_HEADER_BYTES + 64u];
    memset(blob, 0, sizeof blob);
    const char *entry = "item323_syn";
    const size_t entry_len = strlen(entry);
    const char *text = "target triple = \"air64\"\n\n";
    const size_t text_len = strlen(text);
    const uint32_t isa = 0xBFB00000u;
    const size_t total = NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len + sizeof isa;
    uint8_t *b = (uint8_t *)calloc(1u, total);
    CHECK(b != NULL);
    if (!b) return;
    memcpy(b + NVMTL_AIR_NVSC_OFF_MAGIC, "NVSC", 4u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_VERSION, NVMTL_AIR_NVSC_VERSION);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_STAGE, NVMTL_AIR_NVSC_STAGE_COMPUTE);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_COMPUTE);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    nvmtl_cache_put64(b + NVMTL_AIR_NVSC_OFF_ISA_LEN, sizeof isa);
    nvmtl_cache_put64(b + NVMTL_AIR_NVSC_OFF_TEXT_LEN, text_len);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 4u); /* 2 user SGPRs at shift 1 */
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_ABI, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 32u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 2u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_N_SCALARS, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_TG0, 64u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_TG1, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_TG2, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_PARAM_COUNT, 2u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE, NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_PARAM, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, 3u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 4u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 4u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS,
                      NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED | NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 0u, NULLARC_AIR_NIR_SLOT_BUFFER);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 4u, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 8u, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 12u, 2u);
    memcpy(b + NVMTL_AIR_NVSC_HEADER_BYTES, entry, entry_len);
    memcpy(b + NVMTL_AIR_NVSC_HEADER_BYTES + entry_len, text, text_len);
    memcpy(b + NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len, &isa, sizeof isa);

    nvmtl_air_compute_pipeline_t *p = NULL;
    char err[256]; err[0] = 0;
    CHECK_EQ(nvmtl_air_compute_pipeline_create(b, total, &p, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    CHECK(p != NULL);
    if (p) {
        nvmtl_air_compute_pipeline_info_t info;
        CHECK_EQ(nvmtl_air_compute_pipeline_info(p, &info), NVMTL_AIR_COMPUTE_OK);
        CHECK_STR(info.entry_name, entry);
        CHECK_EQ(info.n_buffers, 1u);
        CHECK_EQ(info.has_thread_position, 1u);
        CHECK_EQ(info.isa_bytes, 4u);

        /* Negative NVSC parse mutations. */
        struct { size_t off; uint32_t val; int want; const char *label; } muts[] = {
            { NVMTL_AIR_NVSC_OFF_VERSION, 99u, NVMTL_AIR_COMPUTE_ERR_NVSC_VERSION, "version" },
            { NVMTL_AIR_NVSC_OFF_STAGE, NVMTL_AIR_NVSC_STAGE_VERTEX, NVMTL_AIR_COMPUTE_ERR_NVSC_STAGE, "stage" },
            { NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_GRAPHICS, NVMTL_AIR_COMPUTE_ERR_NVSC_KIND, "kind" },
            { NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 16u, NVMTL_AIR_COMPUTE_ERR_NVSC_ISA, "wave" },
            { NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 0u, NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY, "summary" },
            { NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 0u, NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT, "layout" },
            { NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, 9u, NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY, "access" },
            { NVMTL_AIR_NVSC_OFF_RESERVED_END, 1u, NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD, "reserved" },
        };
        for (size_t i = 0; i < sizeof muts / sizeof muts[0]; i++) {
            uint8_t *m = (uint8_t *)malloc(total);
            CHECK(m != NULL);
            if (!m) continue;
            memcpy(m, b, total);
            nvmtl_cache_put32(m + muts[i].off, muts[i].val);
            nvmtl_air_compute_pipeline_t *bad = NULL;
            char e2[256]; e2[0] = 0;
            const int rc = nvmtl_air_compute_pipeline_create(m, total, &bad, e2, sizeof e2);
            CHECK_EQ(rc, muts[i].want);
            CHECK(bad == NULL);
            CHECK(e2[0] != 0);
            free(m);
        }
        {
            uint8_t *m = (uint8_t *)malloc(total);
            CHECK(m != NULL);
            if (m) {
                memcpy(m, b, total);
                m[0] = 'X';
                nvmtl_air_compute_pipeline_t *bad = NULL; char e2[64]; e2[0] = 0;
                CHECK_EQ(nvmtl_air_compute_pipeline_create(m, total, &bad, e2, sizeof e2),
                         NVMTL_AIR_COMPUTE_ERR_NVSC_MAGIC);
                free(m);
            }
        }
        {
            uint8_t *m = (uint8_t *)malloc(total - 1u);
            CHECK(m != NULL);
            if (m) {
                memcpy(m, b, total - 1u);
                nvmtl_air_compute_pipeline_t *bad = NULL; char e2[64]; e2[0] = 0;
                CHECK_EQ(nvmtl_air_compute_pipeline_create(m, total - 1u, &bad, e2, sizeof e2),
                         NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE);
                free(m);
            }
        }
        {
            uint8_t *m = (uint8_t *)malloc(total);
            CHECK(m != NULL);
            if (m) {
                memcpy(m, b, total);
                nvmtl_cache_put32(m + total - 4u, 0u); /* corrupt ISA endpgm */
                nvmtl_air_compute_pipeline_t *bad = NULL; char e2[64]; e2[0] = 0;
                CHECK_EQ(nvmtl_air_compute_pipeline_create(m, total, &bad, e2, sizeof e2),
                         NVMTL_AIR_COMPUTE_ERR_NVSC_ISA);
                free(m);
            }
        }

        /* Capture and real native dispatch/PM4 gate on the synthetic pipeline. */
        nvmtl_air_compute_capture_t *cap = NULL;
        CHECK_EQ(nvmtl_air_compute_capture_create(&cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
        if (cap) {
            CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, p), NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x55u, 0x600000000000ull, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x55u, 0u, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            uint32_t g[3] = { 1u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
            CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, g, t, err, sizeof err),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_validate(cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
            nvmtl_air_compute_dispatch_record_t rec;
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &rec), NVMTL_AIR_COMPUTE_OK);
            CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS);
            CHECK_EQ(rec.user_data[0], 0u);
            CHECK_EQ(rec.user_data[1], 0x6000u);
            nvmtl_air_compute_capture_destroy(cap);
        }
        /* Pipeline release while a capture holds it keeps it valid. */
        nvmtl_air_compute_capture_t *cap2 = NULL;
        CHECK_EQ(nvmtl_air_compute_capture_create(&cap2, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
        if (cap2) {
            CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap2, p), NVMTL_AIR_COMPUTE_OK);
            nvmtl_air_compute_pipeline_destroy(p);
            p = NULL;
            CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap2, 0x66u, 0x610000000000ull, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap2, 0u, 0x66u, 0u, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            uint32_t g[3] = { 1u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
            CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap2, g, t, err, sizeof err),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_validate(cap2, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
            nvmtl_air_compute_capture_destroy(cap2);
        }
    }
    if (p) nvmtl_air_compute_pipeline_destroy(p);
    free(b);
}

#ifndef ITEM323_NO_FRONTEND
static int g_dlopen_calls, g_dlopen_forbidden;
static char g_last_dlopen[PATH_MAX];
void *test_dlopen(const char *path, int flags);
void *test_dlsym(void *handle, const char *sym);
void *test_dlopen(const char *path, int flags)
{
    g_dlopen_calls++;
    if (path) {
        size_t n = strlen(path);
        if (n >= sizeof g_last_dlopen) n = sizeof g_last_dlopen - 1u;
        memcpy(g_last_dlopen, path, n); g_last_dlopen[n] = 0;
        static const char *const bad[] = { "libLLVM", "air-runtime", "air-opt", "libnvmtl_translate",
            "translate", "libvulkan", "vulkan", "libnvk" };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
            if (strstr(path, bad[i])) { g_dlopen_forbidden++; g_forbidden_calls++; }
    }
    return dlopen(path, flags);
}
void *test_dlsym(void *handle, const char *sym) { return dlsym(handle, sym); }

static void set_frontend_env(const char *dylib)
{
    unsetenv("NVMTL_AIR_COMPILER_TEX"); unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    unsetenv("NVMTL_AIR_COMPILER_ARGBUF"); unsetenv("NVMTL_AIR_COMPILER_TEX3D");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT"); unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    unsetenv("NVMTL_COMPUTE_BACKEND"); unsetenv("NVMTL_AIR_COMPILER");
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    if (dylib) setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1); else unsetenv("NVMTL_AIR_NIR_DYLIB");
    nvmtl_air_nir_loader_reset(); nvmtl_air_nir_telemetry_reset();
    g_dlopen_calls = 0; g_dlopen_forbidden = 0; g_last_dlopen[0] = 0;
}

static void test_real_frontend(const char *root, const char *dylib_path)
{
    set_frontend_env(dylib_path);
    spec_t s; meta_handles_t h; fixture_t fx;
    make_add_one(&s, &h); build_fixture(&s, &fx);
    char cdir[PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/strict323", root);
    CHECK(mkdir_one(cdir));
    reset_counts(); g_forbidden_calls = 0;
    nvmtl_air_strict_compile_result_t cr;
    const int rc = nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                     NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                     "item319_add_one", cdir, 0u, &cr);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr.native_kind, NVMTL_AIR_STRICT_NATIVE_COMPUTE);
    CHECK_EQ(cr.native_status, NVMTL_AIR_NIR_OK);
    CHECK_STR(cr.native_error, "");
    CHECK_EQ(g_forbidden_calls, 0);
    CHECK_EQ(g_dlopen_forbidden, 0);
    CHECK(g_dlopen_calls >= 1);
    CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
    CHECK_EQ(cr.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    expect_gateway_text(&cr.text.gw, kGoldenAddOne);
    CHECK(cr.compute.isa != NULL && cr.compute.isa_bytes >= 4u);
    CHECK_EQ(cr.compute.wave_size, 32u);
    CHECK_EQ(cr.compute.layout_valid, 1u);
    CHECK_EQ(cr.compute.n_buffers, 1u);
    CHECK_EQ(cr.compute.n_scalars, 0u);
    CHECK_EQ(cr.compute.user_sgpr_count, 2u);
    CHECK_EQ(cr.compute.buffer_binding[0], 0u);
    CHECK_EQ(cr.compute.buffer_type_size[0], 4u);
    CHECK_EQ(cr.compute.buffer_type_align[0], 4u);
    CHECK_EQ(cr.compute.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(cr.compute.arg_slots[0].offset, 0u);
    CHECK_EQ(cr.compute.arg_slots[0].size, 2u);
    CHECK_EQ(cr.text.gw.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
    CHECK_EQ(cr.text.gw.compute.buffer_access[0], 3u);

    /* Independent semantic reference: out[i] = in[i] + 1 with wrap. */
    {
        nvmtl_air_decode_info_t di; nvmtl_air_sem_module_t dm; nvmtl_air_decode_error_t de;
        CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &di, &dm, &de),
                 NVMTL_AIR_DECODE_OK);
        uint32_t bufs[2][4] = { { 10u, 0xffffffffu, 0u, 0x80000000u }, { 0, 0, 0, 0 } };
        for (uint32_t gid = 0; gid < 4u; gid++) CHECK(eval_kernel(&dm, bufs, gid));
        CHECK_EQ(bufs[0][0], 11u);
        CHECK_EQ(bufs[0][1], 0u);
        CHECK_EQ(bufs[0][2], 1u);
        CHECK_EQ(bufs[0][3], 0x80000001u);
    }

    uint8_t *blob = NULL; size_t blob_len = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&cr, &blob, &blob_len), 0);
    CHECK(blob != NULL && blob_len > NVMTL_AIR_NVSC_HEADER_BYTES);
    if (blob) {
        CHECK_EQ(memcmp(blob, "NVSC", 4), 0);
        CHECK_EQ(blob[4], NVMTL_AIR_NVSC_VERSION);
        CHECK_EQ(nvmtl_cache_get32(blob + NVMTL_AIR_NVSC_OFF_STAGE), NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
        CHECK_EQ(nvmtl_cache_get32(blob + NVMTL_AIR_NVSC_OFF_NATIVE_KIND), NVMTL_AIR_NVSC_NATIVE_COMPUTE);
        CHECK_EQ(nvmtl_cache_get32(blob + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE),
                 NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(nvmtl_cache_get64(blob + NVMTL_AIR_NVSC_OFF_ISA_LEN), (uint64_t)cr.compute.isa_bytes);
        CHECK(memcmp(blob + blob_len - cr.compute.isa_bytes, cr.compute.isa, cr.compute.isa_bytes) == 0);
        uint64_t fnv = 14695981039346656037ull;
        for (size_t i = 0; i < cr.compute.isa_bytes; i++) { fnv ^= cr.compute.isa[i]; fnv *= 1099511628211ull; }
        nvmtl_air_compute_pipeline_t *pipe = NULL;
        char perr[256]; perr[0] = 0;
        const int prc = nvmtl_air_compute_pipeline_create(blob, blob_len, &pipe, perr, sizeof perr);
        CHECK_EQ(prc, NVMTL_AIR_COMPUTE_OK);
        if (prc == NVMTL_AIR_COMPUTE_OK && pipe) {
            nvmtl_air_compute_pipeline_info_t info;
            CHECK_EQ(nvmtl_air_compute_pipeline_info(pipe, &info), NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(info.isa_bytes, cr.compute.isa_bytes);
            CHECK_EQ(info.rsrc1, cr.compute.rsrc1);
            CHECK_EQ(info.rsrc2, cr.compute.rsrc2);
            CHECK_EQ(info.rsrc3, cr.compute.rsrc3);
            CHECK_EQ(info.instructions, cr.compute.instructions);
            CHECK(info.isa_fnv1a64 == fnv);
            check_pipeline_capture_add_one(pipe, fnv);
            nvmtl_air_compute_pipeline_destroy(pipe);
        }
        free(blob);
    }
    /* Wrong entry/stage fail closed with guard before native compile. */
    {
        nvmtl_air_strict_compile_result_t badcr;
        int brc = nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                    NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                    "wrong_entry", cdir, 0u, &badcr);
        CHECK(brc != NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(badcr.text.diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
        nvmtl_air_strict_compile_result_free(&badcr);
        brc = nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "item319_add_one", cdir, 0u, &badcr);
        CHECK(brc != NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
    }
    /* Warm gateway cache still runs real native compile and bypasses decoder. */
    {
        reset_counts(); g_dlopen_calls = 0; g_forbidden_calls = 0;
        nvmtl_air_strict_compile_result_t warm;
        CHECK_EQ(nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_one", cdir, 0u, &warm),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(warm.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(warm.text.gw.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(g_decode_calls, 0);
        CHECK_EQ(g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK(warm.compute.isa != NULL && warm.compute.isa_bytes >= 4u);
        nvmtl_air_strict_compile_result_free(&warm);
    }
    nvmtl_air_strict_compile_result_free(&cr);
    /* two buffers and at0 compile + capture contract */
    {
        spec_t s2; meta_handles_t h2; fixture_t f2;
        make_two_buffers(&s2, &h2); build_fixture(&s2, &f2);
        char d2[PATH_MAX]; snprintf(d2, sizeof d2, "%s/strict323_two", root); CHECK(mkdir_one(d2));
        nvmtl_air_strict_compile_result_t c2;
        CHECK_EQ(nvmtl_air_strict_compile_expected(f2.data, f2.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_two_buffers", d2, 0u, &c2),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&c2.text.gw, kGoldenTwoBuffers);
        uint8_t *b2 = NULL; size_t l2 = 0u;
        CHECK_EQ(nvmtl_air_strict_compile_serialize(&c2, &b2, &l2), 0);
        if (b2) {
            nvmtl_air_compute_pipeline_t *p2 = NULL; char e2[128]; e2[0] = 0;
            CHECK_EQ(nvmtl_air_compute_pipeline_create(b2, l2, &p2, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
            if (p2) {
                nvmtl_air_compute_capture_t *cap = NULL;
                CHECK_EQ(nvmtl_air_compute_capture_create(&cap, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
                if (cap) {
                    CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, p2), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x11u, 0x500000000000ull, 512u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x22u, 0x510000000000ull, 512u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x11u, 0u, 512u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 1u, 0x22u, 0u, 512u), NVMTL_AIR_COMPUTE_OK);
                    uint32_t g[3] = { 1u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, g, t, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
                    nvmtl_air_compute_dispatch_record_t r2;
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &r2), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(r2.n_user_data, 4u);
                    CHECK_EQ(r2.buffer_access[0], 2u); /* out write */
                    CHECK_EQ(r2.buffer_access[1], 1u); /* in read */
                    CHECK_EQ(r2.buffer_required[0], 256u);
                    CHECK_EQ(r2.buffer_required[1], 256u);
                    CHECK_EQ(r2.user_data[0], 0x00000000u);
                    CHECK_EQ(r2.user_data[1], 0x5000u);
                    CHECK_EQ(r2.user_data[2], 0x00000000u);
                    CHECK_EQ(r2.user_data[3], 0x5100u);
                    printf("EVIDENCE item323_two_buffers isa_bytes=%zu instructions=%u user_sgprs=%u "
                           "buffers=%u bindings=%u,%u access=%u,%u flags=%u,%u pm4_dwords=%u fnv1a=%016llx\n",
                           c2.compute.isa_bytes, c2.compute.instructions, c2.compute.user_sgpr_count,
                           c2.compute.n_buffers, c2.compute.buffer_binding[0], c2.compute.buffer_binding[1],
                           c2.text.gw.compute.buffer_access[0], c2.text.gw.compute.buffer_access[1],
                           c2.text.gw.compute.buffer_flags[0], c2.text.gw.compute.buffer_flags[1],
                           r2.pm4_dwords, (unsigned long long)r2.pipeline.isa_fnv1a64);
                    nvmtl_air_compute_capture_destroy(cap);
                }
                nvmtl_air_compute_pipeline_destroy(p2);
            }
            free(b2);
        }
        nvmtl_air_strict_compile_result_free(&c2);
    }
    {
        spec_t s3; meta_handles_t h3; fixture_t f3;
        make_at0(&s3, &h3); build_fixture(&s3, &f3);
        char d3[PATH_MAX]; snprintf(d3, sizeof d3, "%s/strict323_at0", root); CHECK(mkdir_one(d3));
        nvmtl_air_strict_compile_result_t c3;
        CHECK_EQ(nvmtl_air_strict_compile_expected(f3.data, f3.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_at0", d3, 0u, &c3),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&c3.text.gw, kGoldenAt0);
        CHECK_EQ(c3.text.gw.compute.has_thread_position, 0u);
        CHECK_EQ(c3.text.gw.compute.buffer_flags[0], NVMTL_AIR_GATEWAY_BUFFER_FLAG_ACCESSED);
        uint8_t *b3 = NULL; size_t l3 = 0u;
        CHECK_EQ(nvmtl_air_strict_compile_serialize(&c3, &b3, &l3), 0);
        if (b3) {
            nvmtl_air_compute_pipeline_t *p3 = NULL; char e3[128]; e3[0] = 0;
            CHECK_EQ(nvmtl_air_compute_pipeline_create(b3, l3, &p3, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
            if (p3) {
                nvmtl_air_compute_capture_t *cap = NULL;
                CHECK_EQ(nvmtl_air_compute_capture_create(&cap, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
                if (cap) {
                    CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, p3), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x33u, 0x520000000000ull, 4u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x33u, 0u, 4u), NVMTL_AIR_COMPUTE_OK);
                    uint32_t g[3] = { 3u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, g, t, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
                    nvmtl_air_compute_dispatch_record_t r3;
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &r3), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(r3.buffer_required[0], 4u);
                    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
                    printf("EVIDENCE item323_at0 isa_bytes=%zu instructions=%u user_sgprs=%u "
                           "buffers=%u required=%llu flags=%u pm4_dwords=%u fnv1a=%016llx\n",
                           c3.compute.isa_bytes, c3.compute.instructions, c3.compute.user_sgpr_count,
                           c3.compute.n_buffers, (unsigned long long)r3.buffer_required[0],
                           c3.text.gw.compute.buffer_flags[0], r3.pm4_dwords,
                           (unsigned long long)r3.pipeline.isa_fnv1a64);
                    nvmtl_air_compute_capture_destroy(cap);
                }
                nvmtl_air_compute_pipeline_destroy(p3);
            }
            free(b3);
        }
        nvmtl_air_strict_compile_result_free(&c3);
    }
    set_frontend_env(dylib_path);
}
#endif

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <temp-root> [libnullarc_air_nir.dylib]\n", argv[0]);
        return 2;
    }
    const char *root = argv[1];
    (void)mkdir_one(root);
    test_gateway_buffer_ops(root);
    test_synthetic_pipeline_capture();
#ifndef ITEM323_NO_FRONTEND
    if (argc >= 3 && argv[2][0]) {
        test_real_frontend(root, argv[2]);
    } else {
        printf("test_item323_air_compute_capture: SKIP real Mesa frontend compile "
               "(no built libnullarc_air_nir.dylib passed)\n");
    }
#else
    (void)argc; (void)argv;
    printf("test_item323_air_compute_capture: SKIP real Mesa frontend compile "
           "(built without frontend)\n");
#endif
    printf("item323 checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
