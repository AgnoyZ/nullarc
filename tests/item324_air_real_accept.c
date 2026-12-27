/*
 * NullArc - Item 324 / AIR 2J strict real Apple AIR compute acceptance harness.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * CPU-only, offline consumer of an explicitly supplied genuine AIR artifact.
 * It runs the production strict gateway v3 BUFFER_OPS decoder, strict compile
 * adapter through the external Mesa-built libnullarc_air_nir.dylib, NVSC v2
 * serialization, pure-C strict compute pipeline/offline capture (real native
 * dispatch preparation + PM4 packet-walk gate), an independent semantic
 * evaluator and ABI/binding checks. It never submits GPU work and never loads
 * LLVM/air-opt/legacy translator/Vulkan.
 *
 * Usage: item324_air_real_accept <air-or-wrapper-file> <entry> <work-root> <dylib>
 */
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_compute_capture.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_air_nir_loader.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- forbidden-call instrumentation (shared Item 318/323 headers/logic) ---- */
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

/* ---- instrumented native frontend dlopen boundary ---- */
static int g_dlopen_calls, g_dlopen_bad;
static char g_last_dlopen[PATH_MAX];
void *test_dlopen(const char *path, int flags);
void *test_dlsym(void *handle, const char *sym);
void *test_dlopen(const char *path, int flags)
{
    g_dlopen_calls++;
    if (path) {
        snprintf(g_last_dlopen, sizeof g_last_dlopen, "%s", path);
        static const char *const bad[] = {
            "libLLVM", "air-runtime", "air-opt", "libnvmtl_translate",
            "translate", "libvulkan", "vulkan", "libnvk"
        };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            if (strstr(path, bad[i]) || strstr(path, "libnullarc_air_nir.dylib") == NULL) {
                g_dlopen_bad++;
                g_forbidden_calls++;
                return NULL;
            }
        }
        if (strstr(path, "libnullarc_air_nir.dylib") == NULL) {
            g_dlopen_bad++;
            g_forbidden_calls++;
            return NULL;
        }
    } else {
        g_dlopen_bad++;
        g_forbidden_calls++;
        return NULL;
    }
    return dlopen(path, flags);
}
void *test_dlsym(void *handle, const char *sym)
{
    if (!sym || strstr(sym, "LLVM") || strstr(sym, "vk") || strstr(sym, "xlate") ||
        strstr(sym, "air_opt") || strstr(sym, "air-opt") || strstr(sym, "translate")) {
        g_forbidden_calls++;
        return NULL;
    }
    return dlsym(handle, sym);
}

#define FAIL(...) do { fprintf(stderr, "item324_air_real_accept: REFUSED: " __VA_ARGS__); \
    fputc('\n', stderr); return 1; } while (0)

static uint8_t *read_file_mem(const char *path, size_t *out_len)
{
    *out_len = 0u;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *b = (uint8_t *)malloc((size_t)n ? (size_t)n : 1u);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1u, (size_t)n, f) != (size_t)n) {
        free(b); fclose(f); return NULL;
    }
    fclose(f);
    *out_len = (size_t)n;
    return b;
}

static int mkdir_one(const char *p)
{
    if (mkdir(p, 0700) == 0) return 1;
    return errno == EEXIST;
}

static void set_frontend_env(const char *dylib)
{
    unsetenv("NVMTL_AIR_COMPILER_TEX");
    unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    unsetenv("NVMTL_AIR_COMPILER_ARGBUF");
    unsetenv("NVMTL_AIR_COMPILER_TEX3D");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    unsetenv("NVMTL_COMPUTE_BACKEND");
    unsetenv("NVMTL_AIR_COMPILER");
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    setenv("NVMTL_AIR_STRICT", "1", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    if (dylib) setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    else unsetenv("NVMTL_AIR_NIR_DYLIB");
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
}

/* ---- independent semantic evaluator over the decoded BUFFER_OPS model ---- */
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

static int eval_kernel(const nvmtl_air_sem_module_t *mod, uint32_t bufs[2][4], uint32_t gid)
{
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->inst_count > NVMTL_AIR_SEM_MAX_INSTRS) return 0;
    uint64_t args[NVMTL_AIR_SEM_MAX_PARAMS];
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
        case NVMTL_AIR_SEM_INST_GEP:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            {
                const uint32_t bid = (uint32_t)(a >> 32);
                const uint32_t off = (uint32_t)(a & 0xffffffffu) + (uint32_t)(b * 4u);
                vals[i] = ((uint64_t)bid << 32) | off;
            }
            break;
        case NVMTL_AIR_SEM_INST_LOAD:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a)) return 0;
            {
                const uint32_t bid = (uint32_t)(a >> 32);
                const uint32_t off = (uint32_t)(a & 0xffffffffu);
                if (bid >= 2u || (off % 4u) != 0u || off / 4u >= 4u) return 0;
                vals[i] = bufs[bid][off / 4u];
            }
            break;
        case NVMTL_AIR_SEM_INST_ADD:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            vals[i] = (uint32_t)(a + b);
            break;
        case NVMTL_AIR_SEM_INST_STORE:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            {
                const uint32_t bid = (uint32_t)(b >> 32);
                const uint32_t off = (uint32_t)(b & 0xffffffffu);
                if (bid >= 2u || (off % 4u) != 0u || off / 4u >= 4u) return 0;
                bufs[bid][off / 4u] = (uint32_t)a;
            }
            break;
        default:
            return 0;
        }
    }
    return 1;
}

static uint64_t fnv1a64(const uint8_t *b, size_t n)
{
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s <air-or-wrapper> <entry> <work-root> <dylib>\n", argv[0]);
        return 2;
    }
    const char *air_path = argv[1];
    const char *entry = argv[2];
    const char *root = argv[3];
    const char *dylib = argv[4];
    if (!mkdir_one(root)) FAIL("cannot create work root %s", root);
    char cdir[PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/gateway-cache", root);
    if (!mkdir_one(cdir)) FAIL("cannot create cache dir %s", cdir);

    size_t air_size = 0u;
    uint8_t *air = read_file_mem(air_path, &air_size);
    if (!air || air_size == 0u) FAIL("cannot read AIR artifact %s", air_path);

    set_frontend_env(dylib);
    g_forbidden_calls = 0;
    g_dlopen_calls = 0;
    g_dlopen_bad = 0;
    g_last_dlopen[0] = 0;

    nvmtl_air_strict_compile_result_t cr;
    memset(&cr, 0, sizeof cr);
    int rc = nvmtl_air_strict_compile_expected(air, air_size,
                                               NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               entry, cdir, 0u, &cr);
    if (rc != NVMTL_AIR_GATEWAY_OK || cr.status != NVMTL_AIR_GATEWAY_OK)
        FAIL("strict gateway/compile refused status=%d gw=%d guard=%d decode=%d block=%u rec=%u "
             "native_status=%d native_error=%s",
             rc, cr.status, (int)cr.text.diag.guard_reason, cr.text.diag.decode_status,
             cr.text.diag.decode_block_id, cr.text.diag.decode_record_code,
             cr.native_status, cr.native_error);
    if (cr.native_kind != NVMTL_AIR_STRICT_NATIVE_COMPUTE ||
        cr.native_status != NULLARC_AIR_NIR_OK)
        FAIL("strict compile native stage refused kind=%u status=%d error=%s",
             cr.native_kind, cr.native_status, cr.native_error);
    if (!cr.text.gw.text || cr.text.gw.text_len == 0u ||
        strstr(cr.text.gw.text, entry) == NULL ||
        strstr(cr.text.gw.text, "air.kernel") == NULL)
        FAIL("strict canonical gateway text missing entry/air.kernel");
    if (cr.text.gw.compute.present != 1u ||
        cr.text.gw.compute.mode != NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS)
        FAIL("gateway v3 compute summary did not select BUFFER_OPS");
    if (cr.text.gw.compute.n_buffers != 1u || cr.text.gw.compute.n_scalars != 0u ||
        cr.text.gw.compute.has_thread_position != 1u ||
        cr.text.gw.compute.buffer_binding[0] != 0u ||
        cr.text.gw.compute.buffer_access[0] != NVMTL_AIR_SEM_ACCESS_READ_WRITE ||
        cr.text.gw.compute.buffer_type_size[0] != 4u ||
        cr.text.gw.compute.buffer_type_align[0] != 4u)
        FAIL("gateway compute summary ABI/binding mismatch (buffers=%u scalars=%u tp=%u "
             "binding=%u access=%u size=%u align=%u)",
             cr.text.gw.compute.n_buffers, cr.text.gw.compute.n_scalars,
             cr.text.gw.compute.has_thread_position,
             cr.text.gw.compute.buffer_binding[0], cr.text.gw.compute.buffer_access[0],
             cr.text.gw.compute.buffer_type_size[0], cr.text.gw.compute.buffer_type_align[0]);

    /* ---- independent semantic decode + evaluator on the same real artifact ---- */
    {
        nvmtl_air_decode_info_t di;
        nvmtl_air_sem_module_t dm;
        nvmtl_air_decode_error_t de;
        memset(&di, 0, sizeof di); memset(&dm, 0, sizeof dm); memset(&de, 0, sizeof de);
        int drc = nvmtl_air_decode_semantic_ex(air, air_size, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                                               &di, &dm, &de);
        if (drc != NVMTL_AIR_DECODE_OK)
            FAIL("semantic decode refused status=%d block=%u rec=%u", drc,
                 de.block_id, de.record_code);
        if (dm.func_count != 1u || strcmp(dm.functions[0].name, entry) != 0)
            FAIL("decoded function/entry mismatch");
        if (dm.functions[0].arg_info_count != 2u ||
            dm.functions[0].arg_info[0].kind != NVMTL_AIR_SEM_ARG_KIND_BUFFER ||
            dm.functions[0].arg_info[1].kind != NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID)
            FAIL("decoded argument kinds mismatch");
        if (dm.functions[0].arg_info[0].access != NVMTL_AIR_SEM_ACCESS_READ_WRITE ||
            dm.functions[0].arg_info[0].location_index != 0u ||
            dm.functions[0].arg_info[0].type_size != 4u ||
            dm.functions[0].arg_info[0].type_align != 4u)
            FAIL("decoded buffer descriptor mismatch");
        uint32_t bufs[2][4] = {
            { 10u, 0xffffffffu, 0u, 0x80000000u },
            { 0u, 0u, 0u, 0u },
        };
        for (uint32_t gid = 0; gid < 4u; gid++) {
            if (!eval_kernel(&dm, bufs, gid))
                FAIL("independent evaluator could not execute decoded kernel gid=%u", gid);
        }
        if (bufs[0][0] != 11u || bufs[0][1] != 0u || bufs[0][2] != 1u ||
            bufs[0][3] != 0x80000001u)
            FAIL("independent semantic output mismatch: {%u,%u,%u,0x%08x}",
                 bufs[0][0], bufs[0][1], bufs[0][2], bufs[0][3]);
    }

    /* ---- strict compile layout/ISA checks ---- */
    if (!cr.compute.isa || cr.compute.isa_bytes < 4u ||
        (cr.compute.isa_bytes % 4u) != 0u)
        FAIL("strict compile produced no valid ISA");
    uint32_t last_insn = 0u;
    memcpy(&last_insn, cr.compute.isa + cr.compute.isa_bytes - 4u, sizeof last_insn);
    if (last_insn != 0xBFB00000u)
        FAIL("strict compile ISA does not end in s_endpgm (0x%08x)", last_insn);
    if (cr.compute.wave_size != 32u || cr.compute.layout_valid != 1u ||
        cr.compute.n_buffers != 1u || cr.compute.n_scalars != 0u ||
        cr.compute.user_sgpr_count != 2u ||
        cr.compute.buffer_binding[0] != 0u ||
        cr.compute.buffer_type_size[0] != 4u ||
        cr.compute.buffer_type_align[0] != 4u ||
        cr.compute.arg_slots[0].kind != NULLARC_AIR_NIR_SLOT_BUFFER ||
        cr.compute.arg_slots[0].offset != 0u || cr.compute.arg_slots[0].size != 2u)
        FAIL("strict compile layout/ABI mismatch wave=%u layout=%u buffers=%u scalars=%u "
             "user_sgprs=%u binding=%u size=%u align=%u",
             cr.compute.wave_size, cr.compute.layout_valid, cr.compute.n_buffers,
             cr.compute.n_scalars, cr.compute.user_sgpr_count,
             cr.compute.buffer_binding[0], cr.compute.buffer_type_size[0],
             cr.compute.buffer_type_align[0]);

    uint8_t *blob = NULL;
    size_t blob_len = 0u;
    if (nvmtl_air_strict_compile_serialize(&cr, &blob, &blob_len) != 0 || !blob)
        FAIL("NVSC v2 serialization failed");
    nvmtl_air_compute_pipeline_t *pipe = NULL;
    char perr[256];
    perr[0] = 0;
    int prc = nvmtl_air_compute_pipeline_create(blob, blob_len, &pipe, perr, sizeof perr);
    free(blob);
    if (prc != NVMTL_AIR_COMPUTE_OK || !pipe)
        FAIL("strict NVSC pipeline create refused rc=%d err=%s", prc, perr);
    nvmtl_air_compute_pipeline_info_t info;
    if (nvmtl_air_compute_pipeline_info(pipe, &info) != NVMTL_AIR_COMPUTE_OK)
        FAIL("pipeline info failed");
    if (strcmp(info.entry_name, entry) != 0 ||
        info.n_buffers != 1u || info.has_thread_position != 1u ||
        info.buffer_binding[0] != 0u || info.buffer_access[0] != 3u ||
        info.buffer_type_size[0] != 4u || info.buffer_type_align[0] != 4u ||
        info.user_sgpr_count != 2u || info.tg[0] != 64u ||
        info.tg[1] != 1u || info.tg[2] != 1u ||
        info.arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT ||
        info.isa_bytes != cr.compute.isa_bytes)
        FAIL("pipeline layout/ABI mismatch entry=%s buffers=%u binding=%u access=%u tg=%ux%ux%u",
             info.entry_name, info.n_buffers, info.buffer_binding[0],
             info.buffer_access[0], info.tg[0], info.tg[1], info.tg[2]);
    if (info.isa_fnv1a64 != fnv1a64(cr.compute.isa, cr.compute.isa_bytes))
        FAIL("pipeline ISA FNV mismatch");

    /* ---- offline capture through real native dispatch prep + PM4 walk gate ---- */
    nvmtl_air_compute_capture_t *cap = NULL;
    char cerr[256];
    cerr[0] = 0;
    if (nvmtl_air_compute_capture_create(&cap, cerr, sizeof cerr) != NVMTL_AIR_COMPUTE_OK)
        FAIL("capture create refused: %s", cerr);
    if (nvmtl_air_compute_capture_set_pipeline(cap, pipe) != NVMTL_AIR_COMPUTE_OK)
        FAIL("capture set_pipeline refused");
    const uint64_t token = 0x1000u;
    const uint64_t base = 0x700000000000ull;
    if (nvmtl_air_compute_capture_resource_add(cap, token, base, 256u) != NVMTL_AIR_COMPUTE_OK)
        FAIL("capture resource_add refused");
    if (nvmtl_air_compute_capture_bind_buffer(cap, 0u, token, 0u, 256u) != NVMTL_AIR_COMPUTE_OK)
        FAIL("capture bind_buffer refused");
    uint32_t grid[3] = { 1u, 1u, 1u }, tg[3] = { 64u, 1u, 1u };
    if (nvmtl_air_compute_capture_dispatch(cap, grid, tg, cerr, sizeof cerr) != NVMTL_AIR_COMPUTE_OK)
        FAIL("capture dispatch refused: %s", cerr);
    if (nvmtl_air_compute_capture_validate(cap, cerr, sizeof cerr) != NVMTL_AIR_COMPUTE_OK)
        FAIL("capture validate refused: %s", cerr);
    nvmtl_air_compute_dispatch_record_t rec;
    memset(&rec, 0, sizeof rec);
    if (nvmtl_air_compute_capture_dispatch_record(cap, 0u, &rec) != NVMTL_AIR_COMPUTE_OK)
        FAIL("capture dispatch_record refused");
    if (rec.buffer_count != 1u || rec.buffer_binding[0] != 0u ||
        rec.buffer_offset[0] != 0u || rec.buffer_required[0] != 256u ||
        rec.buffer_access[0] != 3u || rec.n_user_data != 2u ||
        rec.user_data[0] != (uint32_t)(base & 0xffffffffu) ||
        rec.user_data[1] != (uint32_t)(base >> 32) ||
        rec.pm4_status != NVMTL_PM4_OK || rec.pm4_dwords == 0u ||
        rec.pm4_dwords > NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS ||
        rec.pm4_ib[rec.pm4_dwords - 1u] != 0xFFFF1000u)
        FAIL("offline capture ABI/PM4 mismatch buffers=%u binding=%u required=%llu "
             "user_sgprs=%u pm4=%d dwords=%u last=0x%08x",
             rec.buffer_count, rec.buffer_binding[0],
             (unsigned long long)rec.buffer_required[0], rec.n_user_data,
             (int)rec.pm4_status, rec.pm4_dwords,
             rec.pm4_dwords ? rec.pm4_ib[rec.pm4_dwords - 1u] : 0u);

    if (g_forbidden_calls != 0 || g_dlopen_bad != 0)
        FAIL("forbidden runtime call observed forbidden=%d dlopen_bad=%d",
             g_forbidden_calls, g_dlopen_bad);
    if (g_dlopen_calls < 1 || strstr(g_last_dlopen, "libnullarc_air_nir.dylib") == NULL)
        FAIL("native frontend dylib was not loaded exactly");

    printf("semantics=ok\n");
    printf("EVIDENCE_ITEM324_C isa_bytes=%u instructions=%u vgprs=%u sgprs=%u "
           "rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x user_sgprs=%u buffers=%u "
           "binding=%u access=%u flags=%u tg=%ux%ux%u required=%llu "
           "fnv1a=%016llx pm4_dwords=%u pm4_first=0x%08x pm4_last=0x%08x\n",
           info.isa_bytes, info.instructions, info.vgprs, info.sgprs,
           info.rsrc1, info.rsrc2, info.rsrc3, info.user_sgpr_count, info.n_buffers,
           info.buffer_binding[0], info.buffer_access[0], info.buffer_flags[0],
           info.tg[0], info.tg[1], info.tg[2],
           (unsigned long long)rec.buffer_required[0],
           (unsigned long long)info.isa_fnv1a64,
           rec.pm4_dwords, rec.pm4_ib[0], rec.pm4_ib[rec.pm4_dwords - 1u]);

    nvmtl_air_compute_capture_destroy(cap);
    nvmtl_air_compute_pipeline_destroy(pipe);
    nvmtl_air_strict_compile_result_free(&cr);
    free(air);
    return 0;
}
