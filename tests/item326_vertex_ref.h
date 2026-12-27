/*
 * NullArc - Item 326 independent CPU geometric reference for the guarded
 * vertex-buffer triangle. SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * This header is deliberately independent of production decoder/compiler
 * code: it reads the raw little-endian float4 vertex buffer layout, performs
 * homogeneous divide, viewport transform, winding and pixel-center coverage
 * using double-precision math, and returns deterministic results. It is a
 * CPU-only mathematical reference over decoded VS semantics and can NEVER
 * prove GPU pixel output (no GPU execution or rasterization is performed).
 */
#ifndef ITEM326_VERTEX_REF_H
#define ITEM326_VERTEX_REF_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define ITEM326_REF_VERTICES 3u
#define ITEM326_REF_VERTEX_BYTES 16u
#define ITEM326_REF_BUFFER_BYTES (ITEM326_REF_VERTICES * ITEM326_REF_VERTEX_BYTES)
#define ITEM326_REF_MAX_W 64u
#define ITEM326_REF_MAX_H 64u
#define ITEM326_REF_MASK_WORDS 64u

typedef struct {
    double x, y, z, w;
} item326_clip_t;

typedef struct {
    double x, y;      /* framebuffer pixel coordinates (origin top-left, y down) */
    double z;         /* Metal NDC depth in [0,1] */
} item326_screen_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t count;
    uint32_t min_x, min_y, max_x, max_y;
    uint64_t mask[ITEM326_REF_MASK_WORDS];
    uint64_t checksum;
} item326_coverage_t;

static float item326_ref_load_f32_le(const uint8_t *p)
{
    const uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

/* Independent reference for VS(buffer, vertex_id): float4 row at
 * vertex_id * 16 bytes. Returns 0 for out-of-range vertex ids or non-finite
 * components. */
static int item326_ref_clip_from_buffer(const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                                        uint32_t vertex_id, item326_clip_t *out)
{
    if (!buf || !out || vertex_id >= ITEM326_REF_VERTICES) return 0;
    const uint8_t *p = buf + (size_t)vertex_id * ITEM326_REF_VERTEX_BYTES;
    item326_clip_t c;
    c.x = (double)item326_ref_load_f32_le(p + 0u);
    c.y = (double)item326_ref_load_f32_le(p + 4u);
    c.z = (double)item326_ref_load_f32_le(p + 8u);
    c.w = (double)item326_ref_load_f32_le(p + 12u);
    if (!isfinite(c.x) || !isfinite(c.y) || !isfinite(c.z) || !isfinite(c.w))
        return 0;
    *out = c;
    return 1;
}

/* Homogeneous divide: NDC = clip.xyz / clip.w. w == 0 fails closed. */
static int item326_ref_ndc(const item326_clip_t *clip, double ndc[3])
{
    if (!clip || !ndc || clip->w == 0.0 || !isfinite(clip->w)) return 0;
    ndc[0] = clip->x / clip->w;
    ndc[1] = clip->y / clip->w;
    ndc[2] = clip->z / clip->w;
    return isfinite(ndc[0]) && isfinite(ndc[1]) && isfinite(ndc[2]);
}

/* Default Metal full-target viewport (0,0,w,h,znear=0,zfar=1) with y down. */
static int item326_ref_viewport(const double ndc[3], uint32_t width, uint32_t height,
                                item326_screen_t *out)
{
    if (!ndc || !out || width == 0u || height == 0u ||
        width > ITEM326_REF_MAX_W || height > ITEM326_REF_MAX_H)
        return 0;
    out->x = (ndc[0] * 0.5 + 0.5) * (double)width;
    out->y = (0.5 - ndc[1] * 0.5) * (double)height;
    out->z = ndc[2]; /* Metal NDC z [0,1] -> [znear,zfar] = [0,1] */
    return isfinite(out->x) && isfinite(out->y) && isfinite(out->z);
}

/* Twice the signed area of the NDC triangle (x right, y up). */
static double item326_ref_area2_ndc(const double ndc[3][3])
{
    if (!ndc) return 0.0;
    const double ax = ndc[1][0] - ndc[0][0];
    const double ay = ndc[1][1] - ndc[0][1];
    const double bx = ndc[2][0] - ndc[0][0];
    const double by = ndc[2][1] - ndc[0][1];
    return ax * by - ay * bx;
}

/* Twice the signed area of the framebuffer triangle (x right, y down). */
static double item326_ref_area2_screen(const item326_screen_t tri[3])
{
    if (!tri) return 0.0;
    const double ax = tri[1].x - tri[0].x;
    const double ay = tri[1].y - tri[0].y;
    const double bx = tri[2].x - tri[0].x;
    const double by = tri[2].y - tri[0].y;
    return ax * by - ay * bx;
}

static int item326_ref_triangle_inside_viewport(const item326_screen_t tri[3],
                                                uint32_t width, uint32_t height)
{
    if (!tri || width == 0u || height == 0u) return 0;
    for (uint32_t i = 0; i < ITEM326_REF_VERTICES; i++) {
        if (tri[i].x < 0.0 || tri[i].y < 0.0 ||
            tri[i].x > (double)width || tri[i].y > (double)height)
            return 0;
    }
    return 1;
}

static double item326_ref_edge(const item326_screen_t *a, const item326_screen_t *b,
                               double px, double py)
{
    return (b->x - a->x) * (py - a->y) - (b->y - a->y) * (px - a->x);
}

/* Pixel-center coverage reference (double precision, deterministic).
 * Pixel (x,y) is covered when its center (x+0.5,y+0.5) lies on the same side
 * of all three edges as the triangle orientation (edge zero counts as inside
 * consistently for both orientations). No rasterization outside [0,width) x
 * [0,height) is considered. A zero-area triangle covers no pixels. */
static int item326_ref_rasterize(const item326_screen_t tri[3],
                                 uint32_t width, uint32_t height,
                                 item326_coverage_t *out)
{
    if (!tri || !out || width == 0u || height == 0u ||
        width > ITEM326_REF_MAX_W || height > ITEM326_REF_MAX_H)
        return 0;
    memset(out, 0, sizeof *out);
    out->width = width;
    out->height = height;
    out->min_x = width;
    out->min_y = height;
    const double area2 = item326_ref_area2_screen(tri);
    if (area2 == 0.0 || !isfinite(area2)) {
        out->checksum = 14695981039346656037ull;
        return 1;
    }
    uint64_t h = 14695981039346656037ull;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const double px = (double)x + 0.5;
            const double py = (double)y + 0.5;
            const double e0 = item326_ref_edge(&tri[0], &tri[1], px, py);
            const double e1 = item326_ref_edge(&tri[1], &tri[2], px, py);
            const double e2 = item326_ref_edge(&tri[2], &tri[0], px, py);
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

static int item326_ref_coverage_equal(const item326_coverage_t *a,
                                      const item326_coverage_t *b)
{
    if (!a || !b || a->width != b->width || a->height != b->height ||
        a->count != b->count || a->min_x != b->min_x || a->min_y != b->min_y ||
        a->max_x != b->max_x || a->max_y != b->max_y ||
        a->checksum != b->checksum)
        return 0;
    const uint32_t words = (a->width * a->height + 63u) / 64u;
    for (uint32_t i = 0; i < words && i < ITEM326_REF_MASK_WORDS; i++)
        if (a->mask[i] != b->mask[i]) return 0;
    return 1;
}

/* Encode a float4 vertex buffer row in little-endian layout. */
static void item326_ref_put_f32_le(uint8_t *p, float v)
{
    uint32_t u;
    memcpy(&u, &v, sizeof u);
    p[0] = (uint8_t)(u & 0xFFu);
    p[1] = (uint8_t)((u >> 8) & 0xFFu);
    p[2] = (uint8_t)((u >> 16) & 0xFFu);
    p[3] = (uint8_t)((u >> 24) & 0xFFu);
}

static void item326_ref_put_vertex(uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                                   uint32_t vid, float x, float y, float z, float w)
{
    uint8_t *p = buf + (size_t)vid * ITEM326_REF_VERTEX_BYTES;
    item326_ref_put_f32_le(p + 0u, x);
    item326_ref_put_f32_le(p + 4u, y);
    item326_ref_put_f32_le(p + 8u, z);
    item326_ref_put_f32_le(p + 12u, w);
}

#endif /* ITEM326_VERTEX_REF_H */
