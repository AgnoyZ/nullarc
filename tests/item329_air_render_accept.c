/*
 * NullArc - Item 329 strict native AIR render fixture verifier (CPU-only).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Independent verifier for explicitly generated/imported project-owned AIR
 * render fixtures. It consumes raw/wrapper AIR blobs through the mainline
 * Item 318 strict gateway/compile adapter, Item 325/326 strict render
 * pipeline/capture entry points and the guarded semantic decoder. It never
 * invokes the Apple Metal toolchain, never installs anything, never decodes
 * with LLVM, never calls Vulkan/Turnip/metal2vulkan and never submits GPU
 * work. A positive run records evidence only; no GPU pixels are proven.
 *
 * Usage:
 *   item329_air_render_accept supported <kind> <vs-air> <vs-entry> \
 *       <ps-air> <ps-entry> <work-root> <dylib>
 *   item329_air_render_accept expect-unsupported <kind> <vs-air> <vs-entry> \
 *       <ps-air> <ps-entry> <work-root> <dylib>
 *   item329_air_render_accept refuse <label> <vs-air> <vs-entry> \
 *       <ps-air> <ps-entry> <work-root> <dylib>
 *
 * kind is one of constant, vertex_buffer, color_interp.
 * On refusal the harness prints a structured FIRST_INCOMPATIBILITY line and
 * returns non-zero; expect-unsupported/refuse require the refusal.
 */
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_air_nir_loader.h"
#include "item326_vertex_ref.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- forbidden-call instrumentation (shared Item 318/323 pattern) ---- */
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
            "libLLVM", "LLVM", "air-runtime", "air-opt", "libnvmtl_translate",
            "translate", "libvulkan", "vulkan", "metal2vulkan", "Vk",
            "radeon", "Radeon", "turnip", "Turnip", "libnvk"
        };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            if (strstr(path, bad[i]) || strstr(path, "libnullarc_air_nir.dylib") == NULL) {
                g_dlopen_bad++;
                g_forbidden_calls++;
                return NULL;
            }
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
        strstr(sym, "air_opt") || strstr(sym, "air-opt") || strstr(sym, "translate") ||
        strstr(sym, "metal2vulkan")) {
        g_forbidden_calls++;
        return NULL;
    }
    return dlsym(handle, sym);
}

#define FAIL(...) do { fprintf(stderr, "item329_air_render_accept: REFUSED: " __VA_ARGS__); \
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

static void case_dir(const char *root, const char *tag, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s/%s", root, tag);
    (void)mkdir(out, 0700);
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
    unsetenv("NVMTL_VENDOR_COMPILER");
    setenv("NVMTL_AIR_STRICT", "1", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    if (dylib) setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    else unsetenv("NVMTL_AIR_NIR_DYLIB");
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
}

static unsigned long long fnv1a64(const uint8_t *p, size_t n)
{
    unsigned long long h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static int dec_type_is_int(const nvmtl_air_sem_module_t *m, uint32_t tid, uint32_t bits)
{
    if (!m || tid >= m->type_count) return 0;
    return m->types[tid].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
           m->types[tid].int_bits == bits;
}

static int dec_type_is_vec4f32(const nvmtl_air_sem_module_t *m, uint32_t tid)
{
    if (!m || tid >= m->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &m->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count != 4u ||
        t->elem_type >= m->type_count)
        return 0;
    const nvmtl_air_sem_type_t *e = &m->types[t->elem_type];
    return e->kind == NVMTL_AIR_SEM_TYPE_FLOAT && e->float_bits == 32u;
}

static int grep_text(const char *text, const char *needle)
{
    return text && needle && strstr(text, needle) != NULL;
}

/* Decode one graphics stage with the guarded semantic decoder and verify the
 * declared stage/entry/return semantics. Returns 1 on success. */
static int check_graphics_semantics(const uint8_t *blob, size_t len,
                                    uint32_t gw_stage, const char *entry,
                                    uint32_t flags, nvmtl_air_sem_module_t *mod_out,
                                    char *why, size_t why_len)
{
    nvmtl_air_decode_info_t di;
    nvmtl_air_decode_error_t de;
    nvmtl_air_sem_module_t mod;
    memset(&di, 0, sizeof di);
    memset(&de, 0, sizeof de);
    memset(&mod, 0, sizeof mod);
    int rc = nvmtl_air_decode_semantic_ex(blob, len, flags, &di, &mod, &de);
    if (rc != NVMTL_AIR_DECODE_OK) {
        snprintf(why, why_len, "semantic decode refused status=%d block=%u record=%u",
                 rc, de.block_id, de.record_code);
        return 0;
    }
    const uint32_t want_stage = gw_stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                                    ? NVMTL_AIR_SEM_STAGE_VERTEX
                                    : NVMTL_AIR_SEM_STAGE_FRAGMENT;
    const char *want_md = gw_stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                              ? "air.vertex" : "air.fragment";
    if (mod.func_count != 1u || mod.air_stage != want_stage ||
        strcmp(mod.air_entry_name, want_md) != 0 ||
        strcmp(mod.functions[0].name, entry) != 0) {
        snprintf(why, why_len, "decoded stage/entry mismatch stage=%u md=%s entry=%s",
                 mod.air_stage, mod.air_entry_name,
                 mod.func_count ? mod.functions[0].name : "(none)");
        return 0;
    }
    if (mod_out) *mod_out = mod;
    return 1;
}

static int check_const_return(const nvmtl_air_sem_module_t *mod,
                              const uint32_t bits[4], char *why, size_t why_len)
{
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->param_count != 0u || fn->inst_count != 0u || fn->return_void ||
        fn->return_const_index == NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_const_index >= mod->const_count) {
        snprintf(why, why_len, "decoded constant function shape mismatch params=%u insts=%u ret_const=%u",
                 fn->param_count, fn->inst_count, fn->return_const_index);
        return 0;
    }
    const nvmtl_air_sem_const_t *c = &mod->constants[fn->return_const_index];
    if (c->kind != NVMTL_AIR_SEM_CONST_VECTOR || c->elem_count != 4u) {
        snprintf(why, why_len, "decoded constant is not a float4 vector kind=%u lanes=%u",
                 c->kind, c->elem_count);
        return 0;
    }
    for (uint32_t i = 0; i < 4u; i++) {
        if ((uint32_t)c->elem_bits[i] != bits[i]) {
            snprintf(why, why_len, "decoded constant lane %u = 0x%08x want 0x%08x",
                     i, (uint32_t)c->elem_bits[i], bits[i]);
            return 0;
        }
    }
    return 1;
}

/* Interpret the decoded VBO VS chain and compare against the independent
 * raw-buffer float4 reference (no hard-coded vector output). */
static int eval_decoded_vs(const nvmtl_air_sem_module_t *mod,
                           const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                           uint32_t vertex_id, float out[4])
{
    if (!mod || !buf || !out || mod->func_count != 1u ||
        mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX)
        return 0;
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->param_count != 2u || fn->inst_count != 3u) return 0;
    const nvmtl_air_sem_inst_t *cast = &fn->insts[0];
    const nvmtl_air_sem_inst_t *gep = &fn->insts[1];
    const nvmtl_air_sem_inst_t *load = &fn->insts[2];
    if (cast->kind != NVMTL_AIR_SEM_INST_CAST || cast->opcode != NVMTL_AIR_SEM_CAST_ZEXT ||
        cast->operand_count != 1u ||
        cast->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        cast->operands[0].index != 1u || !dec_type_is_int(mod, cast->type_id, 64u))
        return 0;
    if (!dec_type_is_vec4f32(mod, gep->elem_type_id) ||
        gep->kind != NVMTL_AIR_SEM_INST_GEP || gep->operand_count != 2u ||
        gep->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        gep->operands[0].index != 0u ||
        gep->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        gep->operands[1].index != 0u)
        return 0;
    if (gep->flags != NVMTL_AIR_SEM_INST_FLAG_INBOUNDS || gep->addrspace != 1u)
        return 0;
    if (load->kind != NVMTL_AIR_SEM_INST_LOAD || load->operand_count != 1u ||
        load->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        load->operands[0].index != 1u ||
        !dec_type_is_vec4f32(mod, load->type_id) ||
        load->flags != 0u || load->align != 16u || load->addrspace != 1u)
        return 0;
    if (fn->return_void || fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_value_id != load->value_id)
        return 0;
    const nvmtl_air_sem_type_t *et = &mod->types[gep->elem_type_id];
    const nvmtl_air_sem_type_t *elem = &mod->types[et->elem_type];
    const uint64_t stride = (uint64_t)(elem->float_bits / 8u) * (uint64_t)et->elem_count;
    const uint64_t offset = (uint64_t)vertex_id * stride;
    if (stride != 16u || offset > (uint64_t)ITEM326_REF_BUFFER_BYTES ||
        offset + stride > (uint64_t)ITEM326_REF_BUFFER_BYTES)
        return 0;
    for (uint32_t c = 0; c < 4u; c++)
        out[c] = item326_ref_load_f32_le(buf + offset + c * 4u);
    return 1;
}

static void build_triangle_buffers(uint8_t buf_a[ITEM326_REF_BUFFER_BYTES],
                                   uint8_t buf_b[ITEM326_REF_BUFFER_BYTES])
{
    /* A: w=1, NDC CCW positive, fully inside the 64x32 viewport. */
    item326_ref_put_vertex(buf_a, 0u, -0.75f, -0.5f, 0.25f, 1.0f);
    item326_ref_put_vertex(buf_a, 1u,  0.75f, -0.5f, 0.25f, 1.0f);
    item326_ref_put_vertex(buf_a, 2u,  0.0f,   0.75f, 0.25f, 1.0f);
    /* B: non-unit w=2 (homogeneous divide), reversed winding, different shape. */
    item326_ref_put_vertex(buf_b, 0u,  0.5f, -1.0f, -0.5f, 2.0f);
    item326_ref_put_vertex(buf_b, 1u, -0.5f, -1.0f, -0.5f, 2.0f);
    item326_ref_put_vertex(buf_b, 2u,  0.0f,  1.0f,  0.5f, 2.0f);
}

typedef struct {
    double ndc[3][3];
    item326_screen_t scr[3];
    double area_ndc;
    double area_screen;
    item326_coverage_t cov;
} geom_t;

static int geom_from_buffer(const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                            uint32_t w, uint32_t h, geom_t *g)
{
    memset(g, 0, sizeof *g);
    for (uint32_t i = 0; i < 3u; i++) {
        item326_clip_t clip;
        if (!item326_ref_clip_from_buffer(buf, i, &clip)) return 0;
        if (!item326_ref_ndc(&clip, g->ndc[i])) return 0;
        if (!item326_ref_viewport(g->ndc[i], w, h, &g->scr[i])) return 0;
    }
    g->area_ndc = item326_ref_area2_ndc(g->ndc);
    g->area_screen = item326_ref_area2_screen(g->scr);
    return item326_ref_rasterize(g->scr, w, h, &g->cov);
}

static int geom_from_decoded(const nvmtl_air_sem_module_t *mod,
                             const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                             uint32_t w, uint32_t h, geom_t *g)
{
    memset(g, 0, sizeof *g);
    for (uint32_t i = 0; i < 3u; i++) {
        float v[4];
        if (!eval_decoded_vs(mod, buf, i, v)) return 0;
        item326_clip_t clip = { (double)v[0], (double)v[1], (double)v[2], (double)v[3] };
        if (!item326_ref_ndc(&clip, g->ndc[i])) return 0;
        if (!item326_ref_viewport(g->ndc[i], w, h, &g->scr[i])) return 0;
    }
    g->area_ndc = item326_ref_area2_ndc(g->ndc);
    g->area_screen = item326_ref_area2_screen(g->scr);
    return item326_ref_rasterize(g->scr, w, h, &g->cov);
}

static int check_vbo_semantics(const nvmtl_air_sem_module_t *mod,
                               char *why, size_t why_len)
{
    const uint32_t w = 64u, h = 32u;
    uint8_t buf_a[ITEM326_REF_BUFFER_BYTES], buf_b[ITEM326_REF_BUFFER_BYTES];
    build_triangle_buffers(buf_a, buf_b);
    geom_t ra, da, rb, db;
    if (!geom_from_buffer(buf_a, w, h, &ra) || !geom_from_buffer(buf_b, w, h, &rb)) {
        snprintf(why, why_len, "independent raw-buffer reference failed");
        return 0;
    }
    if (!geom_from_decoded(mod, buf_a, w, h, &da) ||
        !geom_from_decoded(mod, buf_b, w, h, &db)) {
        snprintf(why, why_len, "decoded VS chain does not match the guarded vertex_id float4 load shape");
        return 0;
    }
    for (int which = 0; which < 2; which++) {
        const geom_t *ref = which ? &rb : &ra;
        const geom_t *dec = which ? &db : &da;
        if (memcmp(ref->ndc, dec->ndc, sizeof ref->ndc) != 0) {
            snprintf(why, why_len, "decoded NDC differs from raw-buffer reference (input %c)",
                     which ? 'B' : 'A');
            return 0;
        }
        if (ref->area_ndc != dec->area_ndc || ref->area_screen != dec->area_screen ||
            !item326_ref_coverage_equal(&ref->cov, &dec->cov)) {
            snprintf(why, why_len, "decoded winding/coverage differs from reference (input %c)",
                     which ? 'B' : 'A');
            return 0;
        }
    }
    if (!(ra.area_ndc > 0.0 && ra.area_screen < 0.0) ||
        !(rb.area_ndc < 0.0 && rb.area_screen > 0.0)) {
        snprintf(why, why_len, "reference winding sign invariant failed (A=%.4f B=%.4f)",
                 ra.area_ndc, rb.area_ndc);
        return 0;
    }
    if (!(ra.cov.count > 0u && rb.cov.count > 0u && ra.cov.count != rb.cov.count) ||
        !item326_ref_triangle_inside_viewport(ra.scr, w, h) ||
        !item326_ref_triangle_inside_viewport(rb.scr, w, h)) {
        snprintf(why, why_len, "reference coverage/viewport invariant failed (covA=%u covB=%u)",
                 ra.cov.count, rb.cov.count);
        return 0;
    }
    return 1;
}

static void print_incompatibility(const char *stage_tag, const char *entry,
                                  const uint8_t *blob, size_t blob_len,
                                  int rc, const nvmtl_air_strict_compile_result_t *cr)
{
    printf("FIRST_INCOMPATIBILITY stage=%s entry=%s rc=%d status=%d guard=%u guard_reason=\"%s\" "
           "decode_status=%d decode_block=%u decode_record=%u native_kind=%u native_status=%d "
           "native_error=\"%s\" source_bytes=%zu source_fnv1a=%016llx\n",
           stage_tag, entry ? entry : "", rc, cr->status,
           cr->text.diag.guard_reason,
           nvmtl_air_strict_guard_reason_str((int)cr->text.diag.guard_reason),
           cr->text.diag.decode_status, cr->text.diag.decode_block_id,
           cr->text.diag.decode_record_code, cr->native_kind, cr->native_status,
           cr->native_error[0] ? cr->native_error : "-", blob_len,
           fnv1a64(blob, blob_len));
    fflush(stdout);
}

static int compile_stage(const char *root, const char *tag, const uint8_t *blob,
                         size_t blob_len, uint32_t stage, const char *entry,
                         nvmtl_air_strict_compile_result_t *cr,
                         char *why, size_t why_len)
{
    char d[PATH_MAX];
    case_dir(root, tag, d, sizeof d);
    memset(cr, 0, sizeof *cr);
    int rc = nvmtl_air_strict_compile_expected(blob, blob_len, stage, entry, d, 0u, cr);
    if (rc != NVMTL_AIR_GATEWAY_OK || cr->status != NVMTL_AIR_GATEWAY_OK) {
        print_incompatibility(stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ? "vertex" : "fragment",
                              entry, blob, blob_len, rc, cr);
        snprintf(why, why_len, "%s strict compile refused rc=%d status=%d guard=%s decode=%d",
                 stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ? "vertex" : "fragment",
                 rc, cr->status,
                 nvmtl_air_strict_guard_reason_str((int)cr->text.diag.guard_reason),
                 cr->text.diag.decode_status);
        return rc != 0 ? rc : cr->status;
    }
    if (cr->native_kind != NVMTL_AIR_STRICT_NATIVE_GRAPHICS ||
        cr->native_status != NULLARC_AIR_NIR_OK) {
        snprintf(why, why_len, "strict compile native graphics refused kind=%u status=%d error=%s",
                 cr->native_kind, cr->native_status,
                 cr->native_error[0] ? cr->native_error : "-");
        return -1;
    }
    if (!cr->text.gw.text || cr->text.gw.text_len == 0u ||
        strstr(cr->text.gw.text, entry) == NULL) {
        snprintf(why, why_len, "strict canonical gateway text missing entry %s", entry);
        return -1;
    }
    return 0;
}

static int expect_refusal_attempt(const char *root, const char *tag, const uint8_t *blob,
                                  size_t blob_len, uint32_t stage, const char *entry)
{
    char d[PATH_MAX];
    case_dir(root, tag, d, sizeof d);
    nvmtl_air_strict_compile_result_t cr;
    memset(&cr, 0, sizeof cr);
    int rc = nvmtl_air_strict_compile_expected(blob, blob_len, stage, entry, d, 0u, &cr);
    int accepted = (rc == NVMTL_AIR_GATEWAY_OK && cr.status == NVMTL_AIR_GATEWAY_OK);
    if (accepted)
        print_incompatibility(stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ? "vertex" : "fragment",
                              entry, blob, blob_len, rc, &cr);
    nvmtl_air_strict_compile_result_free(&cr);
    return accepted ? 0 : 1;
}

static void *alloc_aligned(size_t align, size_t len)
{
    void *p = NULL;
    if (posix_memalign(&p, align, len) != 0) return NULL;
    memset(p, 0, len);
    return p;
}

static int run_supported(const char *root, const char *dylib, const char *kind,
                         uint8_t *vs_air, size_t vs_len, const char *vs_entry,
                         uint8_t *ps_air, size_t ps_len, const char *ps_entry)
{
    char why[512];
    why[0] = 0;
    g_forbidden_calls = 0;
    g_dlopen_calls = 0;
    g_dlopen_bad = 0;
    g_last_dlopen[0] = 0;
    set_frontend_env(dylib);

    nvmtl_air_strict_compile_result_t cvs, cps;
    memset(&cvs, 0, sizeof cvs);
    memset(&cps, 0, sizeof cps);
    if (compile_stage(root, "vs", vs_air, vs_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                      vs_entry, &cvs, why, sizeof why) != 0)
        FAIL("%s", why);
    if (compile_stage(root, "ps", ps_air, ps_len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                      ps_entry, &cps, why, sizeof why) != 0)
        FAIL("%s", why);

    const int is_vbo = strcmp(kind, "vertex_buffer") == 0;
    const int is_const = strcmp(kind, "constant") == 0;
    if (!is_vbo && !is_const)
        FAIL("supported mode does not accept kind %s", kind);

    /* Independent semantic decode over the same artifact bytes. */
    nvmtl_air_sem_module_t vs_mod, ps_mod;
    memset(&vs_mod, 0, sizeof vs_mod);
    memset(&ps_mod, 0, sizeof ps_mod);
    uint32_t vs_flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                        (is_vbo ? NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO : 0u);
    if (!check_graphics_semantics(vs_air, vs_len, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                  vs_entry, vs_flags, &vs_mod, why, sizeof why))
        FAIL("vertex semantic check failed: %s", why);
    if (!check_graphics_semantics(ps_air, ps_len, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                  ps_entry, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                  &ps_mod, why, sizeof why))
        FAIL("fragment semantic check failed: %s", why);

    if (is_const) {
        static const uint32_t vs_bits[4] = { 0x3f000000u, 0xbf000000u, 0x3e800000u, 0x3f800000u };
        static const uint32_t ps_bits[4] = { 0x3dcccccdU, 0x3f000000u, 0x3e800000u, 0x3f800000u };
        if (!check_const_return(&vs_mod, vs_bits, why, sizeof why))
            FAIL("constant VS semantics mismatch: %s", why);
        if (!check_const_return(&ps_mod, ps_bits, why, sizeof why))
            FAIL("constant PS semantics mismatch: %s", why);
        if (!grep_text(cvs.text.gw.text, "!\"air.position\"") ||
            !grep_text(cps.text.gw.text, "!\"air.render_target\""))
            FAIL("constant gateway text missing air.position/air.render_target");
        if (!grep_text(cvs.text.gw.text, "vertex float4") &&
            !grep_text(cvs.text.gw.text, "define <4 x float>"))
            FAIL("constant VS gateway text missing canonical function signature");
    } else {
        static const uint32_t ps_bits[4] = { 0x3e800000u, 0x3f000000u, 0x3f400000u, 0x3f800000u };
        if (!check_const_return(&ps_mod, ps_bits, why, sizeof why))
            FAIL("vertex_buffer PS semantics mismatch: %s", why);
        if (!check_vbo_semantics(&vs_mod, why, sizeof why))
            FAIL("vertex_buffer VS semantics mismatch: %s", why);
        if (!grep_text(cvs.text.gw.text, "load <4 x float>, ptr addrspace(1)") ||
            !grep_text(cvs.text.gw.text, "ret <4 x float> %") ||
            grep_text(cvs.text.gw.text, "ret <4 x float> <"))
            FAIL("vertex_buffer VS gateway text is not the guarded vertex_id load/ret shape");
        if (!grep_text(cvs.text.gw.text, "!\"air.vertex_id\"") ||
            !grep_text(cvs.text.gw.text, "!\"air.buffer\""))
            FAIL("vertex_buffer VS gateway text missing air.vertex_id/air.buffer metadata");
        /* The VBO instruction chain is refused without its explicit opt-in flag. */
        nvmtl_air_decode_info_t di;
        nvmtl_air_decode_error_t de;
        nvmtl_air_sem_module_t nm;
        memset(&di, 0, sizeof di);
        memset(&de, 0, sizeof de);
        memset(&nm, 0, sizeof nm);
        int nrc = nvmtl_air_decode_semantic_ex(vs_air, vs_len,
                                               NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                               &di, &nm, &de);
        if (nrc == NVMTL_AIR_DECODE_OK)
            FAIL("VBO artifact decoded without VERTEX_VBO opt-in");
    }

    /* Wrong stage/entry must be refused by the guarded gateway before any
     * native frontend load (no fallback). */
    {
        int dl_before = g_dlopen_calls;
        if (!expect_refusal_attempt(root, "neg_vs_as_fragment", vs_air, vs_len,
                                    NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, vs_entry))
            FAIL("vertex artifact accepted as fragment stage");
        if (!expect_refusal_attempt(root, "neg_wrong_entry", vs_air, vs_len,
                                    NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                    "item329_wrong_entry"))
            FAIL("vertex artifact accepted under wrong entry name");
        if (!expect_refusal_attempt(root, "neg_ps_as_vertex", ps_air, ps_len,
                                    NVMTL_AIR_GATEWAY_STAGE_VERTEX, ps_entry))
            FAIL("fragment artifact accepted as vertex stage");
        if (g_dlopen_calls != dl_before)
            FAIL("wrong stage/entry attempt reached the native frontend (dlopen %d -> %d)",
                 dl_before, g_dlopen_calls);
    }

    uint8_t *vs_blob = NULL, *ps_blob = NULL;
    size_t vs_blob_len = 0u, ps_blob_len = 0u;
    if (nvmtl_air_strict_compile_serialize(&cvs, &vs_blob, &vs_blob_len) != 0 || !vs_blob)
        FAIL("VS NVSC serialization failed");
    if (nvmtl_air_strict_compile_serialize(&cps, &ps_blob, &ps_blob_len) != 0 || !ps_blob)
        FAIL("PS NVSC serialization failed");

    nvmtl_air_render_pipeline_t *pipe = NULL;
    char err[256];
    err[0] = 0;
    int prc = nvmtl_air_render_pipeline_create(vs_blob, vs_blob_len, ps_blob, ps_blob_len,
                                               &pipe, err, sizeof err);
    if (prc != NVMTL_AIR_RENDER_OK || !pipe)
        FAIL("strict render pipeline create refused rc=%d err=%s", prc, err);
    nvmtl_air_render_pipeline_info_t info;
    memset(&info, 0, sizeof info);
    if (nvmtl_air_render_pipeline_info(pipe, &info) != NVMTL_AIR_RENDER_OK)
        FAIL("render pipeline info failed");
    if (strcmp(info.vs.entry_name, vs_entry) != 0 ||
        strcmp(info.ps.entry_name, ps_entry) != 0)
        FAIL("pipeline entry mismatch vs=%s ps=%s", info.vs.entry_name, info.ps.entry_name);
    if (info.vs.isa_bytes != cvs.graphics.isa_bytes ||
        info.ps.isa_bytes != cps.graphics.isa_bytes ||
        info.vs.isa_fnv1a64 != fnv1a64(cvs.graphics.isa, cvs.graphics.isa_bytes) ||
        info.ps.isa_fnv1a64 != fnv1a64(cps.graphics.isa, cps.graphics.isa_bytes))
        FAIL("pipeline ISA parity with strict compile failed");
    if (is_vbo) {
        if (info.has_vertex_buffer != 1u || info.vertex_buffer_binding != 1u ||
            info.vertex_buffer_type_size != 16u || info.vertex_buffer_type_align != 16u ||
            info.vs.user_sgprs != 2u)
            FAIL("VBO pipeline ABI mismatch has_vb=%u binding=%u size=%u align=%u user_sgprs=%u",
                 info.has_vertex_buffer, info.vertex_buffer_binding,
                 info.vertex_buffer_type_size, info.vertex_buffer_type_align,
                 info.vs.user_sgprs);
    } else {
        if (info.has_vertex_buffer != 0u || info.vs.user_sgprs != 0u)
            FAIL("constant pipeline unexpectedly declares vertex buffer/USER_DATA");
    }
    if (info.has_fragment_buffer != 0u || info.ps.user_sgprs != 0u ||
        info.ps.spi_shader_col_format != 4u || info.ps.cb_shader_mask != 0xfu)
        FAIL("PS ABI mismatch has_fb=%u user_sgprs=%u col_fmt=%u cb_mask=0x%x",
             info.has_fragment_buffer, info.ps.user_sgprs,
             info.ps.spi_shader_col_format, info.ps.cb_shader_mask);

    const uint32_t W = 64u, H = 32u, PITCH = 256u;
    uint8_t *target = (uint8_t *)alloc_aligned(4096, (size_t)PITCH * H);
    if (!target) FAIL("target allocation failed");
    memset(target, 0x5a, (size_t)PITCH * H);
    uint8_t buf_a[ITEM326_REF_BUFFER_BYTES], buf_b[ITEM326_REF_BUFFER_BYTES];
    build_triangle_buffers(buf_a, buf_b);
    uint8_t *vbuf = NULL;
    if (is_vbo) {
        vbuf = (uint8_t *)alloc_aligned(256, ITEM326_REF_BUFFER_BYTES);
        if (!vbuf) FAIL("vertex buffer allocation failed");
        memcpy(vbuf, buf_a, sizeof buf_a);
    }

    nvmtl_air_render_capture_t *cap = NULL;
    err[0] = 0;
    if (nvmtl_air_render_capture_create(&cap, err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("render capture create refused: %s", err);
    if (nvmtl_air_render_capture_resource_add(cap, 0x10u,
                                              (uint64_t)(uintptr_t)target,
                                              (uint64_t)PITCH * H) != NVMTL_AIR_RENDER_OK)
        FAIL("capture target resource add refused");
    if (is_vbo &&
        nvmtl_air_render_capture_resource_add(cap, 0x20u,
                                              (uint64_t)(uintptr_t)vbuf,
                                              ITEM326_REF_BUFFER_BYTES) != NVMTL_AIR_RENDER_OK)
        FAIL("capture vertex buffer resource add refused");
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    if (nvmtl_air_render_capture_begin_pass(cap, 0x10u, W, H, PITCH,
                                            NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                            NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                            NVMTL_AIR_RENDER_STORE_STORE,
                                            clear, err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture begin_pass refused: %s", err);
    if (nvmtl_air_render_capture_set_pipeline(cap, pipe, err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture set_pipeline refused: %s", err);
    float vp[6] = { 0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f };
    if (nvmtl_air_render_capture_set_viewport(cap, vp, err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture set_viewport refused: %s", err);
    uint32_t sc[4] = { 0u, 0u, W, H };
    if (nvmtl_air_render_capture_set_scissor(cap, sc, err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture set_scissor refused: %s", err);
    if (is_vbo &&
        nvmtl_air_render_capture_bind_buffer(cap, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                             info.vertex_buffer_binding, 0x20u, 0u,
                                             ITEM326_REF_BUFFER_BYTES,
                                             err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture bind_buffer refused: %s", err);
    if (nvmtl_air_render_capture_draw(cap, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                      err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture draw refused: %s", err);
    if (nvmtl_air_render_capture_end(cap, err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture end refused: %s", err);
    if (nvmtl_air_render_capture_validate(cap, err, sizeof err) != NVMTL_AIR_RENDER_OK)
        FAIL("capture validate refused: %s", err);
    nvmtl_air_render_draw_record_t rec;
    memset(&rec, 0, sizeof rec);
    if (nvmtl_air_render_capture_draw_record(cap, 0u, &rec) != NVMTL_AIR_RENDER_OK)
        FAIL("capture draw_record refused");
    if (rec.primitive_type != NVMTL_AIR_RENDER_PRIM_TRIANGLE || rec.vertex_count != 3u ||
        rec.instance_count != 1u || rec.g1_draws_emitted != 1u ||
        rec.g1_emitted_attr_ring != 1u || rec.g1_emitted_clear_quad != 0u ||
        rec.pm4_dwords == 0u || rec.pm4_dwords > NVMTL_AIR_RENDER_MAX_PM4_DWORDS)
        FAIL("capture record invariants mismatch prim=%u count=%u draws=%u attr=%u pm4=%u",
             rec.primitive_type, rec.vertex_count, rec.g1_draws_emitted,
             rec.g1_emitted_attr_ring, rec.pm4_dwords);
    if (is_vbo) {
        if (rec.vertex_buffer_count != 1u || rec.vertex_binding != 1u ||
            rec.vertex_offset != 0u || rec.vertex_length != ITEM326_REF_BUFFER_BYTES ||
            rec.vertex_required != ITEM326_REF_BUFFER_BYTES)
            FAIL("capture vertex buffer record mismatch count=%u binding=%u len=%llu req=%llu",
                 rec.vertex_buffer_count, rec.vertex_binding,
                 (unsigned long long)rec.vertex_length,
                 (unsigned long long)rec.vertex_required);
    } else if (rec.vertex_buffer_count != 0u) {
        FAIL("constant capture unexpectedly bound a vertex buffer");
    }
    /* CPU-only capture: host target and vertex buffer bytes stay untouched. */
    for (size_t i = 0; i < (size_t)PITCH * H; i++) {
        if (target[i] != 0x5au) FAIL("capture mutated host target bytes at %zu", i);
    }
    if (is_vbo && memcmp(vbuf, buf_a, sizeof buf_a) != 0)
        FAIL("capture mutated host vertex buffer bytes");

    if (g_forbidden_calls != 0 || g_dlopen_bad != 0)
        FAIL("forbidden runtime call observed forbidden=%d dlopen_bad=%d",
             g_forbidden_calls, g_dlopen_bad);
    if (g_dlopen_calls < 1 || strstr(g_last_dlopen, "libnullarc_air_nir.dylib") == NULL)
        FAIL("native frontend dylib was not loaded (calls=%d)", g_dlopen_calls);

    printf("EVIDENCE_ITEM329_C sample=%s vs_entry=%s vs_isa=%u vs_fnv=%016llx "
           "vs_rsrc1=%08x vs_rsrc2=%08x ps_entry=%s ps_isa=%u ps_fnv=%016llx "
           "ps_rsrc1=%08x user_sgprs=%u binding=%u size=%u align=%u "
           "pos_fmt=%u col_fmt=%u cb_mask=%u vb_required=%llu pm4_dwords=%u "
           "load=%u clear_quad=%u semantics=ok cpu_reference_only=1 "
           "gpu_pixels_not_proven=1\n",
           kind, vs_entry, info.vs.isa_bytes, (unsigned long long)info.vs.isa_fnv1a64,
           info.vs.rsrc1, info.vs.rsrc2, ps_entry,
           info.ps.isa_bytes, (unsigned long long)info.ps.isa_fnv1a64,
           info.ps.rsrc1, info.vs.user_sgprs, info.vertex_buffer_binding,
           info.vertex_buffer_type_size, info.vertex_buffer_type_align,
           info.vs.spi_shader_pos_format, info.ps.spi_shader_col_format,
           info.ps.cb_shader_mask, (unsigned long long)rec.vertex_required,
           rec.pm4_dwords, rec.load_action, rec.g1_emitted_clear_quad);

    nvmtl_air_render_capture_destroy(cap);
    nvmtl_air_render_pipeline_destroy(pipe);
    free(vs_blob);
    free(ps_blob);
    free(target);
    free(vbuf);
    nvmtl_air_strict_compile_result_free(&cvs);
    nvmtl_air_strict_compile_result_free(&cps);
    return 0;
}

static int run_expect_unsupported(const char *root, const char *dylib, const char *kind,
                                  uint8_t *vs_air, size_t vs_len, const char *vs_entry,
                                  uint8_t *ps_air, size_t ps_len, const char *ps_entry)
{
    char why[512];
    why[0] = 0;
    g_forbidden_calls = 0;
    g_dlopen_calls = 0;
    g_dlopen_bad = 0;
    g_last_dlopen[0] = 0;
    set_frontend_env(dylib);

    nvmtl_air_strict_compile_result_t cr;
    memset(&cr, 0, sizeof cr);
    int rc_vs = compile_stage(root, "unsupported_vs", vs_air, vs_len,
                              NVMTL_AIR_GATEWAY_STAGE_VERTEX, vs_entry, &cr, why, sizeof why);
    const char *first_stage = "vertex";
    int first_rc = rc_vs;
    if (rc_vs == 0) {
        nvmtl_air_strict_compile_result_free(&cr);
        memset(&cr, 0, sizeof cr);
        int rc_ps = compile_stage(root, "unsupported_ps", ps_air, ps_len,
                                  NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, ps_entry,
                                  &cr, why, sizeof why);
        first_stage = "fragment";
        first_rc = rc_ps;
        if (rc_ps == 0) {
            nvmtl_air_strict_compile_result_free(&cr);
            FAIL("declared unsupported sample %s was accepted by strict compile (no incompatibility recorded)",
                 kind);
        }
    }
    nvmtl_air_strict_compile_result_free(&cr);
    if (g_forbidden_calls != 0 || g_dlopen_bad != 0)
        FAIL("unsupported sample attempted forbidden runtime fallback forbidden=%d dlopen_bad=%d",
             g_forbidden_calls, g_dlopen_bad);
    if (g_dlopen_calls != 0)
        FAIL("unsupported sample reached the native frontend before guarded refusal (dlopen=%d)",
             g_dlopen_calls);
    (void)first_stage;
    (void)first_rc;
    printf("EVIDENCE_ITEM329_C sample=%s unsupported=1 first_incompatibility_recorded=1 "
           "declared_unsupported=1 semantics=refused cpu_reference_only=1 "
           "gpu_pixels_not_proven=1\n", kind);
    return 0;
}

static int run_refuse(const char *root, const char *dylib, const char *label,
                      uint8_t *vs_air, size_t vs_len, const char *vs_entry)
{
    char why[512];
    why[0] = 0;
    g_forbidden_calls = 0;
    g_dlopen_calls = 0;
    g_dlopen_bad = 0;
    g_last_dlopen[0] = 0;
    set_frontend_env(dylib);
    nvmtl_air_strict_compile_result_t cr;
    memset(&cr, 0, sizeof cr);
    int rc = compile_stage(root, "refuse", vs_air, vs_len,
                           NVMTL_AIR_GATEWAY_STAGE_VERTEX, vs_entry, &cr, why, sizeof why);
    nvmtl_air_strict_compile_result_free(&cr);
    if (rc == 0)
        FAIL("expected-refusal input %s was accepted by strict compile", label);
    if (g_forbidden_calls != 0 || g_dlopen_bad != 0 || g_dlopen_calls != 0)
        FAIL("refused input %s attempted fallback forbidden=%d dlopen=%d dlopen_bad=%d",
             label, g_forbidden_calls, g_dlopen_calls, g_dlopen_bad);
    printf("EVIDENCE_ITEM329_C negative=%s refused=1 first_incompatibility_recorded=1 "
           "declared_unsupported=1 semantics=refused cpu_reference_only=1 "
           "gpu_pixels_not_proven=1\n", label);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 9) {
        fprintf(stderr, "usage: %s <supported|expect-unsupported|refuse> <kind|label> "
                        "<vs-air> <vs-entry> <ps-air> <ps-entry> <work-root> <dylib>\n",
                argv[0]);
        return 2;
    }
    const char *mode = argv[1];
    const char *kind = argv[2];
    const char *vs_path = argv[3];
    const char *vs_entry = argv[4];
    const char *ps_path = argv[5];
    const char *ps_entry = argv[6];
    const char *root = argv[7];
    const char *dylib = argv[8];
    if (!mkdir_one(root))
        FAIL("cannot create work root %s", root);

    size_t vs_len = 0u, ps_len = 0u;
    uint8_t *vs_air = read_file_mem(vs_path, &vs_len);
    if (!vs_air || vs_len == 0u) FAIL("cannot read VS artifact %s", vs_path);
    uint8_t *ps_air = read_file_mem(ps_path, &ps_len);
    if (strcmp(mode, "refuse") != 0 && (!ps_air || ps_len == 0u))
        FAIL("cannot read PS artifact %s", ps_path);

    int rc;
    if (strcmp(mode, "supported") == 0) {
        rc = run_supported(root, dylib, kind, vs_air, vs_len, vs_entry,
                           ps_air, ps_len, ps_entry);
    } else if (strcmp(mode, "expect-unsupported") == 0) {
        rc = run_expect_unsupported(root, dylib, kind, vs_air, vs_len, vs_entry,
                                    ps_air, ps_len, ps_entry);
    } else if (strcmp(mode, "refuse") == 0) {
        rc = run_refuse(root, dylib, kind, vs_air, vs_len, vs_entry);
    } else {
        FAIL("unknown mode %s", mode);
    }
    free(vs_air);
    free(ps_air);
    nvmtl_air_nir_loader_reset();
    return rc;
}
