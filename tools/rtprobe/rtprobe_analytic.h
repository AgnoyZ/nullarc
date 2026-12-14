/* SPDX-License-Identifier: MIT */
#pragma once
/*
 * Analytic ray/triangle reference used by tools/rtprobe.
 *
 * The GPU probe casts the same rays through VK_KHR_ray_query and this header
 * computes the expected hit/miss and barycentrics on the CPU. Keeping the
 * reference in a header lets tests/test_rtprobe_analytic.c exercise it with
 * ASan/UBSan and without a GPU or Vulkan.
 *
 * Barycentric convention (Vulkan / GLSL): a committed triangle hit with
 * barycentrics (u, v) is at
 *     hit = (1 - u - v) * v0 + u * v1 + v * v2.
 * Rays are not culled, matching the shader's gl_RayFlagsNoneEXT.
 */

typedef struct rtprobe_hit {
    int hit;      /* 1 when the ray crosses the triangle in [tmin, tmax]. */
    float u, v;   /* Barycentrics; only meaningful when hit. */
    float t;      /* Ray parameter of the intersection. */
} rtprobe_hit;

static inline rtprobe_hit rtprobe_ray_triangle(const float o[3], const float d[3],
                                               const float v0[3], const float v1[3], const float v2[3],
                                               float tmin, float tmax)
{
    rtprobe_hit r = {0, 0.0f, 0.0f, 0.0f};
    const float e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]};
    const float e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
    const float p[3] = {d[1] * e2[2] - d[2] * e2[1],
                        d[2] * e2[0] - d[0] * e2[2],
                        d[0] * e2[1] - d[1] * e2[0]};
    const float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
    /* No culling: a degenerate or edge-on triangle simply misses. */
    if (det == 0.0f)
        return r;
    const float inv = 1.0f / det;
    const float tv[3] = {o[0] - v0[0], o[1] - v0[1], o[2] - v0[2]};
    const float u = (tv[0] * p[0] + tv[1] * p[1] + tv[2] * p[2]) * inv;
    if (u < 0.0f || u > 1.0f)
        return r;
    const float q[3] = {tv[1] * e1[2] - tv[2] * e1[1],
                        tv[2] * e1[0] - tv[0] * e1[2],
                        tv[0] * e1[1] - tv[1] * e1[0]};
    const float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) * inv;
    if (v < 0.0f || u + v > 1.0f)
        return r;
    const float t = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
    if (!(t >= tmin && t <= tmax))
        return r;
    r.hit = 1;
    r.u = u;
    r.v = v;
    r.t = t;
    return r;
}