/* SPDX-License-Identifier: MIT */
/*
 * CPU-only tests for the analytic reference used by tools/rtprobe.
 * No Vulkan, GPU or plugin involvement.
 */
#include <stdio.h>
#include <math.h>
#include "../tools/rtprobe/rtprobe_analytic.h"

static int failures;

static void expect_hit(const char *name, const float o[3], const float d[3],
                       float tmin, float tmax, int want_hit, float want_u, float want_v)
{
    const float v0[3] = {-0.5f, -0.5f, 0.0f};
    const float v1[3] = {0.5f, -0.5f, 0.0f};
    const float v2[3] = {0.0f, 0.5f, 0.0f};
    rtprobe_hit h = rtprobe_ray_triangle(o, d, v0, v1, v2, tmin, tmax);
    int ok = h.hit == want_hit;
    if (ok && want_hit)
        ok = fabsf(h.u - want_u) < 1e-6f && fabsf(h.v - want_v) < 1e-6f && fabsf(h.t - 1.0f) < 1e-6f;
    if (!ok)
        failures++;
    printf("%s %s: hit=%d u=%.6f v=%.6f t=%.6f (want hit=%d u=%.6f v=%.6f)\n",
           ok ? "ok  " : "FAIL", name, h.hit, h.u, h.v, h.t, want_hit, want_u, want_v);
}

int main(void)
{
    const float down[3] = {0.0f, 0.0f, -1.0f};
    const float up[3] = {0.0f, 0.0f, 1.0f};
    const float sideways[3] = {0.0f, 1.0f, 0.0f};

    float o_center[3] = {0.0f, 0.0f, 1.0f};
    float o_v0[3] = {-0.5f, -0.5f, 1.0f};
    float o_v1[3] = {0.5f, -0.5f, 1.0f};
    float o_v2[3] = {0.0f, 0.5f, 1.0f};
    float o_out[3] = {0.49f, 0.49f, 1.0f};
    float o_below[3] = {0.0f, -0.6f, 1.0f};
    float o_behind[3] = {0.0f, 0.0f, -1.0f};
    float o_near[3] = {0.0f, 0.0f, 0.0005f};
    float o_side[3] = {0.0f, -1.0f, 0.0f};

    expect_hit("centre", o_center, down, 0.001f, 100.0f, 1, 0.25f, 0.5f);
    expect_hit("corner v0", o_v0, down, 0.001f, 100.0f, 1, 0.0f, 0.0f);
    expect_hit("corner v1", o_v1, down, 0.001f, 100.0f, 1, 1.0f, 0.0f);
    expect_hit("corner v2", o_v2, down, 0.001f, 100.0f, 1, 0.0f, 1.0f);
    expect_hit("outside diagonal", o_out, down, 0.001f, 100.0f, 0, 0.0f, 0.0f);
    expect_hit("below triangle", o_below, down, 0.001f, 100.0f, 0, 0.0f, 0.0f);
    expect_hit("backface is not culled", o_behind, up, 0.001f, 100.0f, 1, 0.25f, 0.5f);
    expect_hit("closer than tmin", o_near, down, 0.001f, 100.0f, 0, 0.0f, 0.0f);
    expect_hit("parallel ray", o_side, sideways, 0.001f, 100.0f, 0, 0.0f, 0.0f);
    expect_hit("beyond tmax", o_center, down, 0.001f, 0.5f, 0, 0.0f, 0.0f);
    expect_hit("tmin inclusive", o_center, down, 1.0f, 100.0f, 1, 0.25f, 0.5f);
    expect_hit("tmax inclusive", o_center, down, 0.001f, 1.0f, 1, 0.25f, 0.5f);

    /* Degenerate triangle must miss rather than divide by zero. */
    {
        const float v0[3] = {0.0f, 0.0f, 0.0f};
        const float v1[3] = {1.0f, 0.0f, 0.0f};
        const float v2[3] = {2.0f, 0.0f, 0.0f};
        rtprobe_hit h = rtprobe_ray_triangle(o_center, down, v0, v1, v2, 0.001f, 100.0f);
        if (h.hit) {
            failures++;
            printf("FAIL degenerate triangle: reported a hit\n");
        } else {
            printf("ok   degenerate triangle: miss\n");
        }
    }

    printf(failures ? "test_rtprobe_analytic: FAIL (%d)\n" : "test_rtprobe_analytic: OK\n", failures);
    return failures != 0;
}