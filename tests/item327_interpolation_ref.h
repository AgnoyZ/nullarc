/*
 * NullArc - Item 327 independent CPU reference for the guarded interpolated
 * vertex-color triangle. SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Deliberately independent of production decoder/compiler code. It reads the
 * raw little-endian interleaved 32-byte vertex layout (float4 clip-space
 * position at byte 0, float4 color at byte 16), performs homogeneous divide,
 * Metal viewport transform, winding, pixel-center coverage, screen-space
 * barycentric coordinates and perspective-correct attribute interpolation in
 * double precision. It is a CPU-only mathematical reference over decoded
 * semantics and can NEVER prove GPU pixel output (no GPU execution,
 * rasterization or framebuffer write is performed).
 */
#ifndef ITEM327_INTERPOLATION_REF_H
#define ITEM327_INTERPOLATION_REF_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define ITEM327_REF_VERTICES 3u
#define ITEM327_REF_VERTEX_BYTES 32u
#define ITEM327_REF_BUFFER_BYTES (ITEM327_REF_VERTICES * ITEM327_REF_VERTEX_BYTES)
#define ITEM327_REF_MAX_W 64u
#define ITEM327_REF_MAX_H 64u
#define ITEM327_REF_MASK_WORDS 64u

typedef struct {
    double x, y, z, w;
} item327_clip_t;

typedef struct {
    double r, g, b, a;
} item327_color_t;

typedef struct {
    double x, y;      /* framebuffer pixel coordinates (origin top-left, y down) */
    double z;         /* Metal NDC depth in [0,1] */
} item327_screen_t;

typedef struct {
    double l0, l1, l2;
} item327_bary_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t count;
    uint32_t min_x, min_y, max_x, max_y;
    uint64_t mask[ITEM327_REF_MASK_WORDS];
    uint64_t checksum;
} item327_coverage_t;

static float item327_ref_load_f32_le(const uint8_t *p)
{
    const uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static int item327_ref_finite4(const double v[4])
{
    return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]) && isfinite(v[3]);
}

/* Independent reference for the interleaved vertex-buffer load:
 * vertex[vertex_id] = { float4 clip position, float4 color } at 32-byte stride. */
static int item327_ref_vertex_from_buffer(const uint8_t buf[ITEM327_REF_BUFFER_BYTES],
                                          uint32_t vertex_id, item327_clip_t *clip,
                                          item327_color_t *color)
{
    if (!buf || !clip || !color || vertex_id >= ITEM327_REF_VERTICES) return 0;
    const uint8_t *p = buf + (size_t)vertex_id * ITEM327_REF_VERTEX_BYTES;
    clip->x = (double)item327_ref_load_f32_le(p + 0u);
    clip->y = (double)item327_ref_load_f32_le(p + 4u);
    clip->z = (double)item327_ref_load_f32_le(p + 8u);
    clip->w = (double)item327_ref_load_f32_le(p + 12u);
    color->r = (double)item327_ref_load_f32_le(p + 16u);
    color->g = (double)item327_ref_load_f32_le(p + 20u);
    color->b = (double)item327_ref_load_f32_le(p + 24u);
    color->a = (double)item327_ref_load_f32_le(p + 28u);
    const double c[4] = { clip->x, clip->y, clip->z, clip->w };
    const double k[4] = { color->r, color->g, color->b, color->a };
    if (!item327_ref_finite4(c) || !item327_ref_finite4(k)) return 0;
    return 1;
}

/* Homogeneous divide: NDC = clip.xyz / clip.w. w == 0 fails closed. */
static int item327_ref_ndc(const item327_clip_t *clip, double ndc[3])
{
    if (!clip || !ndc || clip->w == 0.0 || !isfinite(clip->w)) return 0;
    ndc[0] = clip->x / clip->w;
    ndc[1] = clip->y / clip->w;
    ndc[2] = clip->z / clip->w;
    return isfinite(ndc[0]) && isfinite(ndc[1]) && isfinite(ndc[2]);
}

/* Default Metal full-target viewport (0,0,w,h,znear=0,zfar=1) with y down. */
static int item327_ref_viewport(const double ndc[3], uint32_t width, uint32_t height,
                                item327_screen_t *out)
{
    if (!ndc || !out || width == 0u || height == 0u ||
        width > ITEM327_REF_MAX_W || height > ITEM327_REF_MAX_H)
        return 0;
    out->x = (ndc[0] * 0.5 + 0.5) * (double)width;
    out->y = (0.5 - ndc[1] * 0.5) * (double)height;
    out->z = ndc[2];
    return isfinite(out->x) && isfinite(out->y) && isfinite(out->z);
}

static double item327_ref_area2_ndc(const double ndc[3][3])
{
    if (!ndc) return 0.0;
    const double ax = ndc[1][0] - ndc[0][0];
    const double ay = ndc[1][1] - ndc[0][1];
    const double bx = ndc[2][0] - ndc[0][0];
    const double by = ndc[2][1] - ndc[0][1];
    return ax * by - ay * bx;
}

static double item327_ref_area2_screen(const item327_screen_t tri[3])
{
    if (!tri) return 0.0;
    const double ax = tri[1].x - tri[0].x;
    const double ay = tri[1].y - tri[0].y;
    const double bx = tri[2].x - tri[0].x;
    const double by = tri[2].y - tri[0].y;
    return ax * by - ay * bx;
}

static int item327_ref_triangle_inside_viewport(const item327_screen_t tri[3],
                                                uint32_t width, uint32_t height)
{
    if (!tri || width == 0u || height == 0u) return 0;
    for (uint32_t i = 0; i < ITEM327_REF_VERTICES; i++) {
        if (tri[i].x < 0.0 || tri[i].y < 0.0 ||
            tri[i].x > (double)width || tri[i].y > (double)height)
            return 0;
    }
    return 1;
}

static double item327_ref_edge(const item327_screen_t *a, const item327_screen_t *b,
                               double px, double py)
{
    return (b->x - a->x) * (py - a->y) - (b->y - a->y) * (px - a->x);
}

/* Pixel-center coverage reference (double precision, deterministic). */
static int item327_ref_rasterize(const item327_screen_t tri[3],
                                 uint32_t width, uint32_t height,
                                 item327_coverage_t *out)
{
    if (!tri || !out || width == 0u || height == 0u ||
        width > ITEM327_REF_MAX_W || height > ITEM327_REF_MAX_H)
        return 0;
    memset(out, 0, sizeof *out);
    out->width = width;
    out->height = height;
    out->min_x = width;
    out->min_y = height;
    const double area2 = item327_ref_area2_screen(tri);
    if (area2 == 0.0 || !isfinite(area2)) {
        out->checksum = 14695981039346656037ull;
        return 1;
    }
    uint64_t h = 14695981039346656037ull;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const double px = (double)x + 0.5;
            const double py = (double)y + 0.5;
            const double e0 = item327_ref_edge(&tri[0], &tri[1], px, py);
            const double e1 = item327_ref_edge(&tri[1], &tri[2], px, py);
            const double e2 = item327_ref_edge(&tri[2], &tri[0], px, py);
            const int inside = area2 > 0.0
                                   ? (e0 >= 0.0 && e1 >= 0.0 && e2 >= 0.0)
                                   : (e0 <= 0.0 && e1 <= 0.0 && e2 <= 0.0);
            if (!inside) continue;
            out->count++;
            if (x < out->min_x) out->min_x = x;
            if (y < out->min_y) out->min_y = y;
            if (x > out->max_x) out->max_x = x;
            if (y > out->max_y) out->max_y = y;
            const uint32_t bit = y * width + x;
            out->mask[bit >> 6] |= 1ull << (bit & 63u);
            h ^= (uint64_t)bit + 0x9e3779b97f4a7c15ull;
            h *= 1099511628211ull;
        }
    }
    out->checksum = h;
    return 1;
}

static int item327_ref_coverage_equal(const item327_coverage_t *a,
                                      const item327_coverage_t *b)
{
    if (!a || !b || a->width != b->width || a->height != b->height ||
        a->count != b->count || a->min_x != b->min_x || a->min_y != b->min_y ||
        a->max_x != b->max_x || a->max_y != b->max_y ||
        a->checksum != b->checksum)
        return 0;
    const uint32_t words = (a->width * a->height + 63u) / 64u;
    for (uint32_t i = 0; i < words && i < ITEM327_REF_MASK_WORDS; i++)
        if (a->mask[i] != b->mask[i]) return 0;
    return 1;
}

/* Screen-space barycentric coordinates at (px,py). Returns 1 only when the
 * triangle has non-zero area and the point lies strictly inside (all three
 * weights > 0), so interior interpolation samples avoid edge ties. */
static int item327_ref_barycentric(const item327_screen_t tri[3],
                                   double px, double py, item327_bary_t *out)
{
    if (!tri || !out) return 0;
    const double area2 = item327_ref_area2_screen(tri);
    if (area2 == 0.0 || !isfinite(area2)) return 0;
    const double e0 = item327_ref_edge(&tri[0], &tri[1], px, py);
    const double e1 = item327_ref_edge(&tri[1], &tri[2], px, py);
    const double e2 = item327_ref_edge(&tri[2], &tri[0], px, py);
    const double l0 = e1 / area2;
    const double l1 = e2 / area2;
    const double l2 = e0 / area2;
    if (!isfinite(l0) || !isfinite(l1) || !isfinite(l2)) return 0;
    if (!(l0 > 0.0 && l1 > 0.0 && l2 > 0.0)) return 0;
    out->l0 = l0;
    out->l1 = l1;
    out->l2 = l2;
    return 1;
}

/* Perspective-correct interpolation of per-vertex colors at a sample point:
 *   mu_i = (lambda_i / w_i) / sum_j (lambda_j / w_j)
 *   color = sum_i mu_i * color_i
 * Also returns the affine (screen-linear) color for contrast in affine_out
 * when non-NULL. Rejects w == 0 / non-finite or a zero weight sum. */
static int item327_ref_interpolate(const item327_clip_t clip[3],
                                   const item327_color_t color[3],
                                   const item327_bary_t *bary,
                                   item327_color_t *out,
                                   item327_color_t *affine_out)
{
    if (!clip || !color || !bary || !out) return 0;
    const double lam[3] = { bary->l0, bary->l1, bary->l2 };
    double w_i[3] = { 0.0, 0.0, 0.0 };
    double sum = 0.0;
    for (uint32_t i = 0; i < 3u; i++) {
        if (!isfinite(clip[i].w) || clip[i].w == 0.0) return 0;
        w_i[i] = lam[i] / clip[i].w;
        sum += w_i[i];
    }
    if (!isfinite(sum) || sum == 0.0) return 0;
    item327_color_t c;
    item327_color_t aff;
    const double mu[3] = { w_i[0] / sum, w_i[1] / sum, w_i[2] / sum };
    c.r = mu[0] * color[0].r + mu[1] * color[1].r + mu[2] * color[2].r;
    c.g = mu[0] * color[0].g + mu[1] * color[1].g + mu[2] * color[2].g;
    c.b = mu[0] * color[0].b + mu[1] * color[1].b + mu[2] * color[2].b;
    c.a = mu[0] * color[0].a + mu[1] * color[1].a + mu[2] * color[2].a;
    aff.r = lam[0] * color[0].r + lam[1] * color[1].r + lam[2] * color[2].r;
    aff.g = lam[0] * color[0].g + lam[1] * color[1].g + lam[2] * color[2].g;
    aff.b = lam[0] * color[0].b + lam[1] * color[1].b + lam[2] * color[2].b;
    aff.a = lam[0] * color[0].a + lam[1] * color[1].a + lam[2] * color[2].a;
    const double check[8] = { c.r, c.g, c.b, c.a,
                              aff.r, aff.g, aff.b, aff.a };
    for (unsigned i = 0; i < 8u; i++)
        if (!isfinite(check[i])) return 0;
    *out = c;
    if (affine_out) *affine_out = aff;
    return 1;
}

static int __attribute__((unused)) item327_ref_color_equal(const item327_color_t *a, const item327_color_t *b)
{
    return a && b && a->r == b->r && a->g == b->g && a->b == b->b && a->a == b->a;
}

static double item327_ref_color_max_diff(const item327_color_t *a, const item327_color_t *b)
{
    if (!a || !b) return INFINITY;
    double d = fabs(a->r - b->r);
    if (fabs(a->g - b->g) > d) d = fabs(a->g - b->g);
    if (fabs(a->b - b->b) > d) d = fabs(a->b - b->b);
    if (fabs(a->a - b->a) > d) d = fabs(a->a - b->a);
    return d;
}

static void item327_ref_put_f32_le(uint8_t *p, float v)
{
    uint32_t u;
    memcpy(&u, &v, sizeof u);
    p[0] = (uint8_t)(u & 0xFFu);
    p[1] = (uint8_t)((u >> 8) & 0xFFu);
    p[2] = (uint8_t)((u >> 16) & 0xFFu);
    p[3] = (uint8_t)((u >> 24) & 0xFFu);
}

static void item327_ref_put_vertex(uint8_t buf[ITEM327_REF_BUFFER_BYTES],
                                   uint32_t vid,
                                   float x, float y, float z, float w,
                                   float r, float g, float b, float a)
{
    uint8_t *p = buf + (size_t)vid * ITEM327_REF_VERTEX_BYTES;
    item327_ref_put_f32_le(p + 0u, x);
    item327_ref_put_f32_le(p + 4u, y);
    item327_ref_put_f32_le(p + 8u, z);
    item327_ref_put_f32_le(p + 12u, w);
    item327_ref_put_f32_le(p + 16u, r);
    item327_ref_put_f32_le(p + 20u, g);
    item327_ref_put_f32_le(p + 24u, b);
    item327_ref_put_f32_le(p + 28u, a);
}

#endif /* ITEM327_INTERPOLATION_REF_H */
