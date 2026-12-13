/* SPDX-License-Identifier: MIT */
/*
 * CPU-only tests for the Metal vertex-amplification → Vulkan multiview planner.
 * No Vulkan, Metal or GPU use.
 */
#include <stdio.h>
#include "../src/nmplugin/nvmtl_vertex_amplification.h"

static int failures;

static void check(const char *name, int ok, const char *detail)
{
    printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", name, detail && *detail ? ": " : "", detail ? detail : "");
    failures += !ok;
}

int main(void)
{
    nvmtl_va_plan p;
    nvmtl_va_limits lim = { .max_render_target_layers = 8, .max_viewports = 8 };

    check("count 0 is refused", nvmtl_va_plan_make(0, NULL, &lim, &p) == -1, "identity is count 1, not 0");
    check("count 3 is refused", nvmtl_va_plan_make(3, NULL, &lim, &p) == -1, "Metal documents two views");
    check("count 1 needs no mapping", nvmtl_va_plan_make(1, NULL, &lim, &p) == 0 && p.view_mask == 1 &&
          p.map[0].render_target_array_index_offset == 0 && p.map[0].viewport_array_index_offset == 0, NULL);
    check("count 1 ignores supplied mappings", nvmtl_va_plan_make(1,
          (nvmtl_va_mapping[]){ { 5, 5 } }, &lim, &p) == 0 &&
          p.map[0].render_target_array_index_offset == 0, "Metal needs no amplification state for one view");

    const nvmtl_va_mapping stereo[2] = { { 0, 0 }, { 1, 1 } };
    check("count 2 stereo layers 0/1", nvmtl_va_plan_make(2, stereo, &lim, &p) == 0 && p.view_mask == 3 &&
          p.map[0].render_target_array_index_offset == 0 && p.map[1].render_target_array_index_offset == 1 &&
          p.max_render_target_offset == 1, NULL);
    check("count 2 stereo needs a viewport array", nvmtl_va_needs_viewport_array(&p) == 1, NULL);

    const nvmtl_va_mapping shifted[2] = { { 1, 0 }, { 2, 0 } };
    check("count 2 with shifted slices", nvmtl_va_plan_make(2, shifted, &lim, &p) == 0 &&
          p.max_render_target_offset == 2 && p.map[1].render_target_array_index_offset == 2, NULL);

    const nvmtl_va_mapping same_layer[2] = { { 0, 0 }, { 0, 0 } };
    check("two views on one slice are refused", nvmtl_va_plan_make(2, same_layer, &lim, &p) == -1,
          "two amplified views cannot resolve to one layer");

    const nvmtl_va_mapping past_end[2] = { { 3, 0 }, { 3, 0 } };
    check("a layer offset past the target is refused", nvmtl_va_plan_make(2, past_end, &lim, &p) == -1, NULL);

    const nvmtl_va_mapping last_pair[2] = { { 3, 0 }, { 4, 0 } };
    nvmtl_va_limits five = { .max_render_target_layers = 5, .max_viewports = 1 };
    check("the last slice index is accepted", nvmtl_va_plan_make(2, last_pair, &five, &p) == 0 &&
          p.max_render_target_offset == 4, NULL);
    nvmtl_va_limits too_small = { .max_render_target_layers = 4, .max_viewports = 8 };
    check("a slice beyond the target is refused", nvmtl_va_plan_make(2, last_pair, &too_small, &p) == -1, NULL);

    const nvmtl_va_mapping bad_vp[2] = { { 0, 2 }, { 1, 0 } };
    nvmtl_va_limits one_vp = { .max_render_target_layers = 8, .max_viewports = 2 };
    check("a viewport index beyond the limit is refused", nvmtl_va_plan_make(2, bad_vp, &one_vp, &p) == -1,
          "index 2 needs three viewports");

    check("count 2 needs explicit mappings", nvmtl_va_plan_make(2, NULL, &lim, &p) == -1, NULL);
    check("default limits of one layer refuse count 2",
          nvmtl_va_plan_make(2, stereo, &(nvmtl_va_limits){ 1, 1 }, &p) == -1, NULL);
    check("null out is refused", nvmtl_va_plan_make(1, NULL, &lim, NULL) == -1, NULL);
    check("null limits are refused", nvmtl_va_plan_make(1, NULL, NULL, &p) == -1, NULL);

    printf(failures ? "test_nmplugin_vertex_amplification: FAIL (%d)\n"
                    : "test_nmplugin_vertex_amplification: OK\n", failures);
    return failures != 0;
}