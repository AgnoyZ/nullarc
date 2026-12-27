/*
 * NullArc - Item 330 AIR corpus test fixture generator.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Reuses the mainline Item 323 hand-authored version-2 bitcode fixture
 * (tests/item323_air_fixture.h, item319_add_one BUFFER_OPS compute shape) to
 * emit one raw AIR bitcode file for the Item 330 corpus tool's own synthetic
 * MTLB end-to-end test. No MSL compiler, no LLVM and no system binary is used.
 *
 * Usage: item330_fixture_gen <output.raw>
 */
#include "item323_air_fixture.h"

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    spec_t s;
    meta_handles_t h;
    fixture_t fx;
    memset(&s, 0, sizeof s);
    memset(&h, 0, sizeof h);
    memset(&fx, 0, sizeof fx);
    make_add_one(&s, &h);
    build_fixture(&s, &fx);
    if (g_failures != 0 || fx.size == 0) return 3;
    FILE *f = fopen(argv[1], "wb");
    if (!f) return 4;
    if (fwrite(fx.data, 1u, fx.size, f) != fx.size) { fclose(f); return 5; }
    fclose(f);
    return 0;
}
