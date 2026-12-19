/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Pure-C tessellation SPIR-V synthesis for NVMTL.
 *
 * Metal has no user tessellation control shader: the pipeline takes a
 * post-tessellation vertex function (SPIR-V TessellationEvaluation) plus the
 * Metal tessellation descriptor, and this header synthesizes the Tessellation
 * Control stage and the passthrough Vertex stage that feed it. It is pure C
 * (no Vulkan/ObjC headers) so nvmtl_vk.c and the offline ASan/UBSan tests run
 * exactly the same synthesizer.
 */
#ifndef NVMTL_TESS_SYNTH_H
#define NVMTL_TESS_SYNTH_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_sample_positions.h"

#ifndef NVMTL_NVIN
#define NVMTL_NVIN 31
#endif
#ifndef NVMTL_STRIDE_DYNAMIC
#define NVMTL_STRIDE_DYNAMIC 0xFFFFFFFFu
#endif
#ifndef NVMTL_TESS_VIN_DEFINED
#define NVMTL_TESS_VIN_DEFINED
typedef struct { uint32_t nattr; struct { uint32_t location, buffer, mtlfmt, offset; } attr[NVMTL_NVIN];
                 struct { uint32_t stride, step, rate; } layout[NVMTL_NVIN]; } nvk_vertex_input;
#endif
#ifndef NVMTL_TESS_DESC_DEFINED
#define NVMTL_TESS_DESC_DEFINED
typedef struct { uint32_t patch_type, n, partition, winding, stepfn, scale_en, cpidx; float maxf; int32_t inst_loc; } nvk_tess_desc;
#endif

#define NVMTL_TESS_NVB 8
#define NVMTL_TESS_PC_BYTES 96
_Static_assert(NVMTL_SAMPLE_POSITION_OFFSET >= NVMTL_TESS_PC_BYTES, "fragment and TESC push ranges must not overlap");

typedef struct { uint32_t *w; size_t n, cap; int bad; } nvtsb;
static void nvt_put(nvtsb *b, uint32_t v) {
    if (b->bad) return;
    if (b->n == b->cap) { size_t nc = b->cap ? b->cap * 2 : 256; uint32_t *nw = (uint32_t *)realloc(b->w, nc * 4);
        if (!nw) { b->bad = 1; return; } b->w = nw; b->cap = nc; }
    b->w[b->n++] = v;
}
static void nvt_ins(nvtsb *b, uint32_t op, const uint32_t *a, uint32_t na) { nvt_put(b, ((na + 1) << 16) | op); for (uint32_t i = 0; i < na; i++) nvt_put(b, a[i]); }
#define NVT(b, op, ...) do { const uint32_t a_[] = { __VA_ARGS__ }; nvt_ins((b), (op), a_, (uint32_t)(sizeof a_ / sizeof a_[0])); } while (0)
static void nvt_str(nvtsb *b, uint32_t op, const uint32_t *pre, uint32_t npre, const char *s, const uint32_t *post, uint32_t npost) {
    size_t sl = strlen(s), sw = sl / 4 + 1;
    nvt_put(b, (uint32_t)((1 + npre + sw + npost) << 16) | op);
    for (uint32_t i = 0; i < npre; i++) nvt_put(b, pre[i]);
    for (size_t i = 0; i < sw; i++) { uint32_t v = 0; for (int k = 0; k < 4; k++) { size_t j = i * 4 + k; if (j < sl) v |= (uint32_t)(uint8_t)s[j] << (8 * k); } nvt_put(b, v); }
    for (uint32_t i = 0; i < npost; i++) nvt_put(b, post[i]);
}

typedef struct {
    nvtsb caps, ep, deco, glob, fn;
    uint32_t id, glsl, cur;
    uint32_t t_void, t_fn, t_bool, t_u64, t_vec[3][5];
    struct { uint32_t ty, lo, hi, id; } k[96]; int nk;
    struct { uint32_t sc, ty, id; } p[48]; int np;
    int err;
} nvtc;
static uint32_t nvt_id(nvtc *c) { return c->id++; }
static uint32_t nvt_ptr(nvtc *c, uint32_t sc, uint32_t ty) {
    for (int i = 0; i < c->np; i++) if (c->p[i].sc == sc && c->p[i].ty == ty) return c->p[i].id;
    if (c->np == 48) { c->err = 1; return 0; }
    uint32_t id = nvt_id(c); NVT(&c->glob, 32, id, sc, ty); c->p[c->np].sc = sc; c->p[c->np].ty = ty; c->p[c->np++].id = id; return id;
}
static uint32_t nvt_k2(nvtc *c, uint32_t ty, uint32_t lo, uint32_t hi, int wide) {
    for (int i = 0; i < c->nk; i++) if (c->k[i].ty == ty && c->k[i].lo == lo && c->k[i].hi == hi) return c->k[i].id;
    if (c->nk == 96) { c->err = 1; return 0; }
    uint32_t id = nvt_id(c);
    if (wide) NVT(&c->glob, 43, ty, id, lo, hi); else NVT(&c->glob, 43, ty, id, lo);
    c->k[c->nk].ty = ty; c->k[c->nk].lo = lo; c->k[c->nk].hi = hi; c->k[c->nk++].id = id; return id;
}
#define NVT_F 0
#define NVT_I 1
#define NVT_U 2
static uint32_t nvt_ku(nvtc *c, uint32_t v) { return nvt_k2(c, c->t_vec[NVT_U][1], v, 0, 0); }
static uint32_t nvt_ki(nvtc *c, int32_t v) { return nvt_k2(c, c->t_vec[NVT_I][1], (uint32_t)v, 0, 0); }
static uint32_t nvt_kf(nvtc *c, float f) { uint32_t v; memcpy(&v, &f, 4); return nvt_k2(c, c->t_vec[NVT_F][1], v, 0, 0); }
static uint32_t nvt_k64(nvtc *c, uint64_t v) { return nvt_k2(c, c->t_u64, (uint32_t)v, (uint32_t)(v >> 32), 1); }
static uint32_t nvt_op1(nvtc *c, uint32_t op, uint32_t ty, uint32_t a) { uint32_t r = nvt_id(c); NVT(&c->fn, op, ty, r, a); return r; }
static uint32_t nvt_op2(nvtc *c, uint32_t op, uint32_t ty, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, op, ty, r, a, b); return r; }
static uint32_t nvt_ext1(nvtc *c, uint32_t ty, uint32_t inst, uint32_t a) { uint32_t r = nvt_id(c); NVT(&c->fn, 12, ty, r, c->glsl, inst, a); return r; }
static uint32_t nvt_ext2(nvtc *c, uint32_t ty, uint32_t inst, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, 12, ty, r, c->glsl, inst, a, b); return r; }
static uint32_t nvt_sel(nvtc *c, uint32_t ty, uint32_t cond, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, 169, ty, r, cond, a, b); return r; }
static uint32_t nvt_ex(nvtc *c, uint32_t ty, uint32_t comp, uint32_t i) { uint32_t r = nvt_id(c); NVT(&c->fn, 81, ty, r, comp, i); return r; }
static uint32_t nvt_add64(nvtc *c, uint32_t a, uint32_t b) { return nvt_op2(c, 128, c->t_u64, a, b); }
static uint32_t nvt_widen(nvtc *c, uint32_t u32) { return nvt_op1(c, 113, c->t_u64, u32); }
static uint32_t nvt_load32(nvtc *c, uint32_t addr) {
    uint32_t pt = nvt_ptr(c, 5349, c->t_vec[NVT_U][1]), p = nvt_op1(c, 120, pt, addr), v = nvt_id(c);
    NVT(&c->fn, 61, c->t_vec[NVT_U][1], v, p, 2, 4);
    return v;
}
static void nvt_types(nvtc *c, int wide) {
    c->id = 1;
    c->t_void = nvt_id(c); NVT(&c->glob, 19, c->t_void);
    c->t_fn = nvt_id(c); NVT(&c->glob, 33, c->t_fn, c->t_void);
    c->t_bool = nvt_id(c); NVT(&c->glob, 20, c->t_bool);
    c->t_vec[NVT_F][1] = nvt_id(c); NVT(&c->glob, 22, c->t_vec[NVT_F][1], 32);
    c->t_vec[NVT_I][1] = nvt_id(c); NVT(&c->glob, 21, c->t_vec[NVT_I][1], 32, 1);
    c->t_vec[NVT_U][1] = nvt_id(c); NVT(&c->glob, 21, c->t_vec[NVT_U][1], 32, 0);
    if (wide) { c->t_u64 = nvt_id(c); NVT(&c->glob, 21, c->t_u64, 64, 0); }
    for (int k = 0; k < 3; k++) for (uint32_t n = 2; n <= 4; n++) { c->t_vec[k][n] = nvt_id(c); NVT(&c->glob, 23, c->t_vec[k][n], c->t_vec[k][1], n); }
}
static uint32_t *nvt_link(nvtc *c, size_t *outn) {
    nvtsb *s[5] = { &c->caps, &c->ep, &c->deco, &c->glob, &c->fn };
    size_t n = 5; for (int i = 0; i < 5; i++) { if (s[i]->bad) c->err = 1; n += s[i]->n; }
    uint32_t *w = c->err ? NULL : (uint32_t *)malloc(n * 4);
    if (w) {
        w[0] = 0x07230203; w[1] = 0x00010300; w[2] = 0; w[3] = c->id; w[4] = 0;
        size_t o = 5; for (int i = 0; i < 5; i++) { if (s[i]->n) memcpy(w + o, s[i]->w, s[i]->n * 4); o += s[i]->n; }
        *outn = n;
    }
    for (int i = 0; i < 5; i++) free(s[i]->w);
    return w;
}

typedef struct { uint32_t op, a, b; } nvt_def;
typedef struct { uint32_t var, loc, patch, kind, comps, arrlen; } nvt_in;
typedef struct { uint32_t model, domain, spacing_at, order_at, pid_deco_at, pid_var, pid_kind, maxloc; int has_loc; int nin; nvt_in in[40]; } nvt_tese;
static int nvt_scan_tese(const uint32_t *w, size_t n, nvt_tese *t) {
    memset(t, 0, sizeof *t); t->model = ~0u;
    if (n < 5 || w[0] != 0x07230203) return -1;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return -1;
    nvt_def *d = (nvt_def *)calloc(bound, sizeof *d); uint32_t *loc = (uint32_t *)calloc(bound, 4), *fl = (uint32_t *)calloc(bound, 4);
    if (!d || !loc || !fl) { free(d); free(loc); free(fl); return -1; }
    int rc = 0;
    for (size_t i = 5; i < n; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > n) { rc = -1; break; }
        const uint32_t *o = w + i + 1;
        #define NVT_ID_OK(x) ((x) < bound)
        if (op == 15 && wc >= 3) t->model = o[0];
        else if (op == 16 && wc >= 3) {
            if (o[1] == 22 || o[1] == 24 || o[1] == 25) t->domain = o[1];
            else if (o[1] >= 1 && o[1] <= 3) t->spacing_at = (uint32_t)(i + 2);
            else if (o[1] == 4 || o[1] == 5) t->order_at = (uint32_t)(i + 2);
        } else if (op == 71 && wc >= 3 && NVT_ID_OK(o[0])) {
            if (o[1] == 30 && wc >= 4) loc[o[0]] = o[2] + 1;
            else if (o[1] == 15) fl[o[0]] |= 1;
            else if (o[1] == 11 && wc >= 4) { fl[o[0]] |= 2; if (o[2] == 7) { t->pid_deco_at = (uint32_t)i; t->pid_var = o[0]; } }
        } else if ((op == 21 || op == 22 || op == 23 || op == 28 || op == 32) && wc >= 3 && NVT_ID_OK(o[0])) {
            d[o[0]].op = op; d[o[0]].a = o[1]; d[o[0]].b = wc >= 4 ? o[2] : 0;
        } else if (op == 43 && wc >= 4 && NVT_ID_OK(o[1])) { d[o[1]].op = 43; d[o[1]].a = o[0]; d[o[1]].b = o[2]; }
        else if (op == 59 && wc >= 4 && NVT_ID_OK(o[1]) && o[2] == 1) { d[o[1]].op = 59; d[o[1]].a = o[0]; }
        i += wc;
    }
    for (uint32_t id = 0; rc == 0 && id < bound; id++) {
        if (d[id].op != 59 || !loc[id] || (fl[id] & 2)) continue;
        uint32_t L = loc[id] - 1; if (!t->has_loc || L > t->maxloc) t->maxloc = L; t->has_loc = 1;
        if (t->nin == 40) { rc = -2; break; }
        nvt_in *e = &t->in[t->nin++]; e->var = id; e->loc = L; e->patch = fl[id] & 1;
        uint32_t ty = d[id].a < bound && d[d[id].a].op == 32 ? d[d[id].a].b : 0;
        if (ty < bound && d[ty].op == 28) {
            uint32_t len = d[ty].b; e->arrlen = len < bound && d[len].op == 43 ? d[len].b : 0; ty = d[ty].a;
        }
        e->comps = 1;
        if (ty < bound && d[ty].op == 23) { e->comps = d[ty].b; ty = d[ty].a; }
        if (ty < bound && d[ty].op == 22 && d[ty].a == 32) e->kind = NVT_F;
        else if (ty < bound && d[ty].op == 21 && d[ty].a == 32) e->kind = d[ty].b ? NVT_I : NVT_U;
        else e->kind = 99;
    }
    if (rc == 0 && t->pid_var) {
        uint32_t pt = t->pid_var < bound ? d[t->pid_var].a : 0, ty = pt < bound && d[pt].op == 32 ? d[pt].b : 0;
        t->pid_kind = ty < bound && d[ty].op == 21 && d[ty].a == 32 ? (d[ty].b ? NVT_I : NVT_U) : 99;
    }
    #undef NVT_ID_OK
    free(d); free(loc); free(fl);
    return rc;
}
int nvmtl_spirv_tess_info(const void *spv, size_t bytes, uint32_t *patchType, uint32_t *cps) {
    nvt_tese t; if (!spv || nvt_scan_tese((const uint32_t *)spv, bytes / 4, &t) || t.model != 2) return 0;
    *patchType = t.domain == 22 ? 1 : t.domain == 24 ? 2 : 0; *cps = 0;
    for (int i = 0; i < t.nin; i++) if (!t.in[i].patch && t.in[i].arrlen) { *cps = t.in[i].arrlen; break; }
    return *patchType != 0;
}

static uint32_t *nvmtl_tess_patch_tese(const uint32_t *w, size_t n, uint32_t spacing, uint32_t order, size_t *outn, uint32_t *pidloc, const char **why) {
    nvt_tese t; *pidloc = ~0u;
    if (nvt_scan_tese(w, n, &t)) { *why = "the post-tessellation module does not parse"; return NULL; }
    if (t.model != 2) { *why = "the vertex function is not a post-tessellation (TessellationEvaluation) module"; return NULL; }
    if (!t.spacing_at || !t.order_at) { *why = "the post-tessellation module declares no spacing or vertex order to set"; return NULL; }
    uint32_t *o = (uint32_t *)malloc((n + 3) * 4); if (!o) { *why = "out of memory"; return NULL; }
    size_t at = t.pid_deco_at;
    if (!at) { memcpy(o, w, n * 4); *outn = n; }
    else {
        memcpy(o, w, (at + 4) * 4);
        *pidloc = t.has_loc ? t.maxloc + 1 : 0;
        o[at + 2] = 30; o[at + 3] = *pidloc;
        o[at + 4] = (3u << 16) | 71; o[at + 5] = t.pid_var; o[at + 6] = 15;
        memcpy(o + at + 7, w + at + 4, (n - at - 4) * 4); *outn = n + 3;
    }
    size_t sh = at && t.spacing_at > at ? 3 : 0, oh = at && t.order_at > at ? 3 : 0;
    o[t.spacing_at + sh] = spacing; o[t.order_at + oh] = order;
    return o;
}

typedef struct { uint8_t fmt, kind, bits, comps, bgra; } nvt_fmt;
static const nvt_fmt k_nvt_fmt[] = {
    { 1, 4, 8, 2, 0 }, { 2, 4, 8, 3, 0 }, { 3, 4, 8, 4, 0 }, { 4, 5, 8, 2, 0 }, { 5, 5, 8, 3, 0 }, { 6, 5, 8, 4, 0 },
    { 7, 2, 8, 2, 0 }, { 8, 2, 8, 3, 0 }, { 9, 2, 8, 4, 0 }, { 10, 3, 8, 2, 0 }, { 11, 3, 8, 3, 0 }, { 12, 3, 8, 4, 0 },
    { 13, 4, 16, 2, 0 }, { 14, 4, 16, 3, 0 }, { 15, 4, 16, 4, 0 }, { 16, 5, 16, 2, 0 }, { 17, 5, 16, 3, 0 }, { 18, 5, 16, 4, 0 },
    { 19, 2, 16, 2, 0 }, { 20, 2, 16, 3, 0 }, { 21, 2, 16, 4, 0 }, { 22, 3, 16, 2, 0 }, { 23, 3, 16, 3, 0 }, { 24, 3, 16, 4, 0 },
    { 25, 1, 16, 2, 0 }, { 26, 1, 16, 3, 0 }, { 27, 1, 16, 4, 0 }, { 28, 0, 32, 1, 0 }, { 29, 0, 32, 2, 0 }, { 30, 0, 32, 3, 0 },
    { 31, 0, 32, 4, 0 }, { 32, 5, 32, 1, 0 }, { 33, 5, 32, 2, 0 }, { 34, 5, 32, 3, 0 }, { 35, 5, 32, 4, 0 }, { 36, 4, 32, 1, 0 },
    { 37, 4, 32, 2, 0 }, { 38, 4, 32, 3, 0 }, { 39, 4, 32, 4, 0 }, { 42, 2, 8, 4, 1 }, { 45, 4, 8, 1, 0 }, { 46, 5, 8, 1, 0 },
    { 47, 2, 8, 1, 0 }, { 48, 3, 8, 1, 0 }, { 49, 4, 16, 1, 0 }, { 50, 5, 16, 1, 0 }, { 51, 2, 16, 1, 0 }, { 52, 3, 16, 1, 0 },
    { 53, 1, 16, 1, 0 },
};
static const nvt_fmt *nvt_fmt_of(uint32_t f) { for (size_t i = 0; i < sizeof k_nvt_fmt / sizeof k_nvt_fmt[0]; i++) if (k_nvt_fmt[i].fmt == f) return &k_nvt_fmt[i]; return NULL; }
static int nvt_fmt_class(const nvt_fmt *f) { return f->kind <= 3 ? NVT_F : f->kind == 4 ? NVT_U : NVT_I; }

static uint32_t nvt_pull(nvtc *c, const nvt_fmt *f, uint32_t addr, uint32_t kind, uint32_t m) {
    uint32_t wd[4] = { 0 }, comp[4] = { 0 }, nw = (f->comps * f->bits / 8 + 3) / 4, F = c->t_vec[NVT_F][1], U = c->t_vec[NVT_U][1], I = c->t_vec[NVT_I][1];
    for (uint32_t i = 0; i < nw; i++) wd[i] = nvt_load32(c, i ? nvt_add64(c, addr, nvt_k64(c, 4 * i)) : addr);
    for (uint32_t k = 0; k < f->comps; k++) {
        uint32_t word = wd[k * f->bits / 32], off = (k * f->bits) % 32;
        float scale = f->kind == 2 ? (float)((1u << f->bits) - 1) : f->kind == 3 ? (float)((1u << (f->bits - 1)) - 1) : 1.0f;
        switch (f->kind) {
        case 0: comp[k] = nvt_op1(c, 124, F, word); break;
        case 1: comp[k] = nvt_ex(c, F, nvt_ext1(c, c->t_vec[NVT_F][2], 62, word), off / 16); break;
        case 2: comp[k] = nvt_op2(c, 133, F, nvt_op1(c, 112, F, f->bits == 32 ? word :
                    ({ uint32_t r = nvt_id(c); NVT(&c->fn, 203, U, r, word, nvt_ku(c, off), nvt_ku(c, f->bits)); r; })), nvt_kf(c, 1.0f / scale)); break;
        case 3: { uint32_t s = nvt_id(c); NVT(&c->fn, 202, I, s, nvt_op1(c, 124, I, word), nvt_ku(c, off), nvt_ku(c, f->bits));
                  comp[k] = nvt_ext2(c, F, 40, nvt_op2(c, 133, F, nvt_op1(c, 111, F, s), nvt_kf(c, 1.0f / scale)), nvt_kf(c, -1.0f)); break; }
        case 4: if (f->bits == 32) comp[k] = word; else { comp[k] = nvt_id(c); NVT(&c->fn, 203, U, comp[k], word, nvt_ku(c, off), nvt_ku(c, f->bits)); } break;
        default: { uint32_t iw = nvt_op1(c, 124, I, word); if (f->bits == 32) comp[k] = iw;
                   else { comp[k] = nvt_id(c); NVT(&c->fn, 202, I, comp[k], iw, nvt_ku(c, off), nvt_ku(c, f->bits)); } break; }
        }
    }
    if (f->bgra) { uint32_t s = comp[0]; comp[0] = comp[2]; comp[2] = s; }
    uint32_t have = (uint32_t)nvt_fmt_class(f), v[4];
    for (uint32_t j = 0; j < m; j++) {
        if (j < f->comps) v[j] = have == kind ? comp[j] : nvt_op1(c, 124, c->t_vec[kind][1], comp[j]);
        else v[j] = kind == NVT_F ? nvt_kf(c, j == 3 ? 1.0f : 0.0f) : kind == NVT_I ? nvt_ki(c, j == 3) : nvt_ku(c, j == 3);
    }
    if (m == 1) return v[0];
    uint32_t r = nvt_id(c);
    if (m == 2) NVT(&c->fn, 80, c->t_vec[kind][2], r, v[0], v[1]);
    else if (m == 3) NVT(&c->fn, 80, c->t_vec[kind][3], r, v[0], v[1], v[2]);
    else NVT(&c->fn, 80, c->t_vec[kind][4], r, v[0], v[1], v[2], v[3]);
    return r;
}
static uint32_t nvt_load_if(nvtc *c, uint32_t cond, uint32_t addr, uint32_t other) {
    uint32_t lt = nvt_id(c), lm = nvt_id(c), from = c->cur;
    NVT(&c->fn, 247, lm, 0); NVT(&c->fn, 250, cond, lt, lm);
    NVT(&c->fn, 248, lt); c->cur = lt; uint32_t v = nvt_load32(c, addr); NVT(&c->fn, 249, lm);
    NVT(&c->fn, 248, lm); uint32_t r = nvt_id(c); NVT(&c->fn, 245, c->t_vec[NVT_U][1], r, v, lt, other, from); c->cur = lm;
    return r;
}

static uint32_t *nvmtl_tess_make_vs(size_t *n) {
    nvtc c; memset(&c, 0, sizeof c); nvt_types(&c, 0);
    NVT(&c.caps, 17, 1); NVT(&c.caps, 14, 0, 1);
    uint32_t I = c.t_vec[NVT_I][1], U2 = c.t_vec[NVT_U][2];
    uint32_t pin = nvt_ptr(&c, 1, I), pout = nvt_ptr(&c, 3, U2);
    uint32_t vi = nvt_id(&c), ii = nvt_id(&c), out = nvt_id(&c), main_ = nvt_id(&c);
    NVT(&c.glob, 59, pin, vi, 1); NVT(&c.glob, 59, pin, ii, 1); NVT(&c.glob, 59, pout, out, 3);
    NVT(&c.deco, 71, vi, 11, 42); NVT(&c.deco, 71, ii, 11, 43); NVT(&c.deco, 71, out, 30, 0);
    { const uint32_t pre[2] = { 0, main_ }, post[3] = { vi, ii, out }; nvt_str(&c.ep, 15, pre, 2, "main", post, 3); }
    NVT(&c.fn, 54, c.t_void, main_, 0, c.t_fn); NVT(&c.fn, 248, nvt_id(&c));
    uint32_t a = nvt_id(&c), b = nvt_id(&c); NVT(&c.fn, 61, I, a, vi); NVT(&c.fn, 61, I, b, ii);
    uint32_t v = nvt_id(&c); NVT(&c.fn, 80, U2, v, nvt_op1(&c, 124, c.t_vec[NVT_U][1], a), nvt_op1(&c, 124, c.t_vec[NVT_U][1], b));
    NVT(&c.fn, 62, out, v); NVT(&c.fn, 253); NVT(&c.fn, 56);
    return nvt_link(&c, n);
}

static uint32_t *nvmtl_tess_make_tcs(const nvt_tese *t, const nvk_tess_desc *td, const nvk_vertex_input *vin, uint32_t pidloc,
                                     uint32_t *vbmap, uint32_t *nvb, size_t *n, char *why, size_t wl) {
    nvtc c; memset(&c, 0, sizeof c); nvt_types(&c, 1);
    uint32_t F = c.t_vec[NVT_F][1], U = c.t_vec[NVT_U][1], I = c.t_vec[NVT_I][1], U64 = c.t_u64, quad = td->patch_type == 2;
    *nvb = 0;
    struct { const nvt_in *in; const nvt_fmt *f; uint32_t off, slot, stride, step; int sys; } pl[40]; int npl = 0;
    int inst_found = 0;
    for (int i = 0; i < t->nin; i++) {
        const nvt_in *e = &t->in[i];
        if (e->loc == pidloc && e->patch) continue;
        if (e->kind == 99) { snprintf(why, wl, "TESE input Location %u is not a 32-bit scalar/vector", e->loc); goto refuse; }
        if (!e->patch && e->arrlen != td->n) { snprintf(why, wl, "TESE control-point input Location %u has %u elements, the patch has %u", e->loc, e->arrlen, td->n); goto refuse; }
        int a = -1; for (uint32_t k = 0; vin && k < vin->nattr; k++) if (vin->attr[k].location == e->loc) a = (int)k;
        int is_inst = e->patch && ((td->inst_loc >= 0 && (uint32_t)td->inst_loc == e->loc) ||
                                   (td->inst_loc < 0 && a < 0 && !inst_found && e->comps == 1 && e->kind != NVT_F));
        if (is_inst) { if (e->comps != 1 || e->kind == NVT_F) { snprintf(why, wl, "instance_id Location %u is not an integer scalar", e->loc); goto refuse; }
            pl[npl].in = e; pl[npl++].sys = 1; inst_found = 1; continue; }
        if (a < 0) { snprintf(why, wl, "TESE reads Location %u and the vertex descriptor has no attribute %u", e->loc, e->loc); goto refuse; }
        const nvt_fmt *f = nvt_fmt_of(vin->attr[a].mtlfmt);
        if (!f) { snprintf(why, wl, "attribute %u: MTLVertexFormat %u is not carried for tessellation", e->loc, vin->attr[a].mtlfmt); goto refuse; }
        if ((nvt_fmt_class(f) == NVT_F) != (e->kind == NVT_F)) { snprintf(why, wl, "attribute %u: format %u and the shader's type disagree on float vs integer", e->loc, vin->attr[a].mtlfmt); goto refuse; }
        uint32_t b = vin->attr[a].buffer, step = vin->layout[b].step, rate = vin->layout[b].rate;
        if (step == 1) { snprintf(why, wl, "attribute %u: buffer %u steps PER VERTEX, which a post-tessellation function cannot fetch", e->loc, b); goto refuse; }
        if (step == 2 && rate != 1) { snprintf(why, wl, "attribute %u: per-instance step rate %u is not carried for tessellation", e->loc, rate); goto refuse; }
        if (step && vin->layout[b].stride == NVMTL_STRIDE_DYNAMIC) { snprintf(why, wl, "attribute %u: buffer %u has a dynamic stride "
            "(MTLBufferLayoutStrideDynamic), which the tessellation pull does not carry", e->loc, b); goto refuse; }
        if (vin->attr[a].offset & 3 || (step && vin->layout[b].stride & 3)) { snprintf(why, wl, "attribute %u: offset/stride not 4-byte aligned", e->loc); goto refuse; }
        uint32_t s = 0; while (s < *nvb && vbmap[s] != b) s++;
        if (s == *nvb) { if (*nvb == NVMTL_TESS_NVB) { snprintf(why, wl, "more than %d vertex buffers feed one tessellation pipeline", NVMTL_TESS_NVB); goto refuse; } vbmap[(*nvb)++] = b; }
        pl[npl].in = e; pl[npl].f = f; pl[npl].off = vin->attr[a].offset; pl[npl].slot = s; pl[npl].stride = step ? vin->layout[b].stride : 0;
        pl[npl].step = step; pl[npl++].sys = 0;
    }

    NVT(&c.caps, 17, 1); NVT(&c.caps, 17, 3); NVT(&c.caps, 17, 11); NVT(&c.caps, 17, 5347);
    { const uint32_t none[1] = { 0 }; nvt_str(&c.caps, 10, none, 0, "SPV_KHR_physical_storage_buffer", none, 0);
      c.glsl = nvt_id(&c); const uint32_t pre[1] = { c.glsl }; nvt_str(&c.caps, 11, pre, 1, "GLSL.std.450", none, 0); }
    NVT(&c.caps, 14, 5348, 1);
    uint32_t arr8 = nvt_id(&c); NVT(&c.glob, 28, arr8, U64, nvt_ku(&c, NVMTL_TESS_NVB)); NVT(&c.deco, 71, arr8, 6, 8);
    uint32_t pcs = nvt_id(&c); NVT(&c.glob, 30, pcs, U64, U64, U64, U, F, arr8);
    NVT(&c.deco, 71, pcs, 2);
    { const uint32_t offs[6] = { 0, 8, 16, 24, 28, 32 }; for (uint32_t m = 0; m < 6; m++) NVT(&c.deco, 72, pcs, m, 35, offs[m]); }
    uint32_t pc = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 9, pcs), pc, 9);
    uint32_t inids_t = nvt_id(&c); NVT(&c.glob, 28, inids_t, c.t_vec[NVT_U][2], nvt_ku(&c, 32));
    uint32_t inids = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 1, inids_t), inids, 1); NVT(&c.deco, 71, inids, 30, 0);
    uint32_t invid = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 1, I), invid, 1); NVT(&c.deco, 71, invid, 11, 8);
    uint32_t f4 = nvt_id(&c); NVT(&c.glob, 28, f4, F, nvt_ku(&c, 4)); uint32_t f2 = nvt_id(&c); NVT(&c.glob, 28, f2, F, nvt_ku(&c, 2));
    uint32_t outer = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, f4), outer, 3); NVT(&c.deco, 71, outer, 11, 11); NVT(&c.deco, 71, outer, 15);
    uint32_t inner = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, f2), inner, 3); NVT(&c.deco, 71, inner, 11, 12); NVT(&c.deco, 71, inner, 15);
    uint32_t iface[48]; uint32_t nif = 0; iface[nif++] = inids; iface[nif++] = invid; iface[nif++] = outer; iface[nif++] = inner;
    uint32_t outv[40], pidout = 0;
    for (int i = 0; i < npl; i++) {
        const nvt_in *e = pl[i].in; uint32_t ty = c.t_vec[e->kind][e->comps];
        if (!e->patch) { uint32_t at = nvt_id(&c); NVT(&c.glob, 28, at, ty, nvt_ku(&c, td->n)); ty = at; }
        outv[i] = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, ty), outv[i], 3); NVT(&c.deco, 71, outv[i], 30, e->loc);
        if (e->patch) NVT(&c.deco, 71, outv[i], 15);
        iface[nif++] = outv[i];
    }
    if (pidloc != ~0u && t->pid_kind == 99) { snprintf(why, wl, "the post-tessellation patch_id is not a 32-bit integer"); goto refuse; }
    if (pidloc != ~0u) { pidout = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, c.t_vec[t->pid_kind][1]), pidout, 3); NVT(&c.deco, 71, pidout, 30, pidloc); NVT(&c.deco, 71, pidout, 15); iface[nif++] = pidout; }
    uint32_t main_ = nvt_id(&c);
    { const uint32_t pre[2] = { 1, main_ }; nvt_str(&c.ep, 15, pre, 2, "main", iface, nif); }
    NVT(&c.ep, 16, main_, 26, td->n);

    NVT(&c.fn, 54, c.t_void, main_, 0, c.t_fn); c.cur = nvt_id(&c); NVT(&c.fn, 248, c.cur);
    uint32_t pu64 = nvt_ptr(&c, 9, U64), pu32 = nvt_ptr(&c, 9, U), pf32 = nvt_ptr(&c, 9, F);
    #define NVT_PC(ptrty, ty, ...) ({ uint32_t p_ = nvt_id(&c), v_ = nvt_id(&c); NVT(&c.fn, 65, ptrty, p_, pc, __VA_ARGS__); NVT(&c.fn, 61, ty, v_, p_); v_; })
    uint32_t fac = NVT_PC(pu64, U64, nvt_ku(&c, 0)), cpx = NVT_PC(pu64, U64, nvt_ku(&c, 1)), pix = NVT_PC(pu64, U64, nvt_ku(&c, 2));
    uint32_t istr = NVT_PC(pu32, U, nvt_ku(&c, 3)), scl = NVT_PC(pf32, F, nvt_ku(&c, 4));
    uint32_t ids = ({ uint32_t p_ = nvt_id(&c), v_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 1, c.t_vec[NVT_U][2]), p_, inids, nvt_ku(&c, 0)); NVT(&c.fn, 61, c.t_vec[NVT_U][2], v_, p_); v_; });
    uint32_t pos = nvt_ex(&c, U, ids, 0), iid = nvt_ex(&c, U, ids, 1);
    uint32_t inv = ({ uint32_t v_ = nvt_id(&c); NVT(&c.fn, 61, I, v_, invid); nvt_op1(&c, 124, U, v_); });
    uint32_t z64 = nvt_k64(&c, 0);
    uint32_t pid = nvt_load_if(&c, nvt_op2(&c, 171, c.t_bool, pix, z64),
                               nvt_add64(&c, pix, nvt_op2(&c, 132, U64, nvt_widen(&c, pos), nvt_k64(&c, 4))), pos);
    uint32_t cpv = nvt_op2(&c, 128, U, nvt_op2(&c, 132, U, pid, nvt_ku(&c, td->n)), inv);
    if (td->cpidx) {
        uint32_t w4 = td->cpidx == 1 ? 2 : 4, byte = nvt_op2(&c, 132, U64, nvt_widen(&c, cpv), nvt_k64(&c, w4));
        uint32_t ea = nvt_add64(&c, cpx, byte), wa = nvt_op2(&c, 199, U64, ea, nvt_k64(&c, ~3ull));
        uint32_t word = nvt_load_if(&c, nvt_op2(&c, 171, c.t_bool, cpx, z64), wa, cpv);
        if (td->cpidx == 1) {
            uint32_t sh = nvt_op2(&c, 132, U, nvt_op2(&c, 199, U, nvt_op1(&c, 113, U, ea), nvt_ku(&c, 2)), nvt_ku(&c, 8));
            uint32_t hv = nvt_id(&c); NVT(&c.fn, 203, U, hv, word, sh, nvt_ku(&c, 16));
            cpv = nvt_sel(&c, U, nvt_op2(&c, 171, c.t_bool, cpx, z64), hv, cpv);
        } else cpv = word;
    }
    for (int i = 0; i < npl; i++) {
        const nvt_in *e = pl[i].in; uint32_t ty = c.t_vec[e->kind][e->comps], val;
        if (pl[i].sys) val = e->kind == NVT_U ? iid : nvt_op1(&c, 124, I, iid);
        else {
            uint32_t idx = pl[i].step == 4 ? cpv : pl[i].step == 3 ? pid : pl[i].step == 2 ? iid : nvt_ku(&c, 0);
            uint32_t vb = NVT_PC(pu64, U64, nvt_ku(&c, 5), nvt_ku(&c, pl[i].slot));
            uint32_t addr = nvt_add64(&c, nvt_add64(&c, vb, nvt_op2(&c, 132, U64, nvt_widen(&c, idx), nvt_k64(&c, pl[i].stride))), nvt_k64(&c, pl[i].off));
            val = nvt_pull(&c, pl[i].f, addr, e->kind, e->comps);
        }
        if (e->patch) NVT(&c.fn, 62, outv[i], val);
        else { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, ty), p_, outv[i], inv); NVT(&c.fn, 62, p_, val); }
    }
    if (pidout) NVT(&c.fn, 62, pidout, t->pid_kind == NVT_U ? pid : nvt_op1(&c, 124, I, pid));
    uint32_t fsz = quad ? 12 : 8, fa = fac;
    if (td->stepfn & 2) fa = nvt_add64(&c, fa, nvt_op2(&c, 132, U64, nvt_widen(&c, iid), nvt_widen(&c, istr)));
    /* Per-patch factors are indexed by the patch id (patchIndexBuffer when bound, else draw order), matching
       the control-point index buffer and the patch_id handed to the post-tessellation function. */
    if (td->stepfn & 1) fa = nvt_add64(&c, fa, nvt_op2(&c, 132, U64, nvt_widen(&c, pid), nvt_k64(&c, fsz)));
    uint32_t h[3], e[6], ne = quad ? 4 : 3, ni = quad ? 2 : 1;
    for (uint32_t k = 0; k < (quad ? 3u : 2u); k++) h[k] = nvt_ext1(&c, c.t_vec[NVT_F][2], 62, nvt_load32(&c, k ? nvt_add64(&c, fa, nvt_k64(&c, 4 * k)) : fa));
    for (uint32_t k = 0; k < ne + ni; k++) e[k] = nvt_ex(&c, F, h[k / 2], k % 2);
    /* Tessellation levels that are NaN, infinite or <= 0 are undefined in Vulkan, and RADV's HS vote only
       discards a patch on a bad OUTER level (inner levels have no effect on the vote). A NaN/negative inner
       level would reach the GFX11 tessellator unchanged. Clamp every factor to a finite [0, max] value:
       invalid inner levels become 1 (the tessellator's minimum), and a patch with any invalid outer level is
       zeroed as a whole so RADV discards it before tessellation. */
    float maxf = td->maxf;
    if (!(maxf >= 1.0f)) maxf = 1.0f;
    if (maxf > 64.0f) maxf = 64.0f;
    uint32_t kmax = nvt_kf(&c, maxf), z = nvt_kf(&c, 0.0f), one = nvt_kf(&c, 1.0f);
    for (uint32_t k = 0; k < ne + ni; k++) {
        uint32_t x = e[k];
        if (td->scale_en) x = nvt_op2(&c, 133, F, x, scl);
        /* Ordered compare: +Inf and > max clamp to max; NaN stays NaN for the positivity test below. */
        x = nvt_sel(&c, F, nvt_op2(&c, 186, c.t_bool, x, kmax), kmax, x);
        uint32_t pos = nvt_op2(&c, 186, c.t_bool, x, z); /* ordered x > 0: false for NaN, <= 0 and -Inf */
        uint32_t safe = nvt_sel(&c, F, pos, x, one);
        if (td->partition == 0) {
            uint32_t r = nvt_ext1(&c, F, 29, nvt_ext1(&c, F, 9, nvt_ext1(&c, F, 30, safe)));
            /* Pow2 partition rounds up to the next power of two, minimum 1. */
            safe = nvt_sel(&c, F, nvt_op2(&c, 186, c.t_bool, r, one), r, one);
        }
        e[k] = nvt_sel(&c, F, pos, safe, k < ne ? z : one);
    }
    uint32_t ok = 0;
    for (uint32_t k = 0; k < ne; k++) {
        uint32_t g = nvt_op2(&c, 186, c.t_bool, e[k], z);
        ok = k ? nvt_op2(&c, 167, c.t_bool, ok, g) : g;
    }
    for (uint32_t k = 0; k < ne + ni; k++) {
        uint32_t x = nvt_sel(&c, F, ok, e[k], z);
        uint32_t p_ = nvt_id(&c), dst = k < ne ? outer : inner, di = k < ne ? k : k - ne;
        NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, dst, nvt_ki(&c, (int32_t)di)); NVT(&c.fn, 62, p_, x);
    }
    for (uint32_t k = ne; k < 4; k++) { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, outer, nvt_ki(&c, (int32_t)k)); NVT(&c.fn, 62, p_, z); }
    if (!quad) { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, inner, nvt_ki(&c, 1)); NVT(&c.fn, 62, p_, z); }
    NVT(&c.fn, 253); NVT(&c.fn, 56);
    #undef NVT_PC
    uint32_t *out = nvt_link(&c, n);
    if (!out) snprintf(why, wl, "out of memory building the tessellation control stage");
    return out;
refuse:
    free(c.caps.w); free(c.ep.w); free(c.deco.w); free(c.glob.w); free(c.fn.w);
    return NULL;
}

#endif /* NVMTL_TESS_SYNTH_H */
