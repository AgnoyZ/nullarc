#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the installed CoreDisplay GPUPass offline through the strict production adapter."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src/nmplugin"
METALLIB = Path("/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib")

HARNESS = r'''
#define _DARWIN_C_SOURCE
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nvmtl_air_strict_compile.h"

#define CHECK(test) do { \
    if (!(test)) { fprintf(stderr, "line %d: %s\n", __LINE__, #test); exit(1); } \
} while (0)

static uint32_t u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static const uint8_t *get_air(const uint8_t *lib, size_t size, size_t *air_size)
{
    const uint8_t *air = NULL;
    for (size_t i = 0; i + 20 <= size; i++) {
        const uint8_t *p = lib + i;
        if (u32(p) != 0x0b17c0deu) continue;
        const uint32_t offset = u32(p + 8), length = u32(p + 12);
        if (offset < 20u || offset > size - i || length > size - i - offset) continue;
        nvmtl_air_strict_result_t result;
        int rc = nvmtl_air_strict_air_to_text_expected(p, (size_t)offset + length,
            NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "GPUPass", NULL, 0, &result);
        nvmtl_air_strict_result_free(&result);
        if (rc == 0) {
            CHECK(!air);
            air = p;
            *air_size = (size_t)offset + length;
        }
        i += (size_t)offset + length - 1;
    }
    CHECK(air);
    return air;
}

static int compile(const uint8_t *air, size_t size, const char *cache,
                   const nullarc_air_nir_fc_spec_t specs[2], nvmtl_air_strict_compile_result_t *result)
{
    return nvmtl_air_strict_compile_expected_fc(air, size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                               "GPUPass", cache, 0, specs, 2, NULL, result);
}

static void check_positive(const uint8_t *air, size_t size, const char *cache,
                           uint32_t available, uint32_t optional)
{
    const nullarc_air_nir_fc_spec_t specs[] = {
        {.index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32, .byte_size = 4, .value = {available}},
        {.index = 1, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32, .byte_size = 4, .value = {optional}},
    };
    const int lut = (available & 4u) != 0;
    const uint32_t active_buffers = (optional ? 1u : 0u) | ((available & 1u) << 1) |
        ((available & 2u) << 1) | (lut ? 24u : 0u) | ((available & 16u) << 1);
    const uint32_t params[] = {3, 6, 7, 8, 9, 10};
    const uint32_t spans[] = {4, 84, 64, 4, 4, 64};
    const uint32_t aligns[] = {4, 4, 16, 4, 4, 16};
    uint32_t n_buffers = 0;
    for (uint32_t binding = 0; binding < 6; binding++) n_buffers += (active_buffers >> binding) & 1u;
    uint8_t *blob[2] = {NULL, NULL};
    size_t length[2] = {0, 0};
    for (int pass = 0; pass < 2; pass++) {
        nvmtl_air_strict_compile_result_t result;
        nvmtl_air_nir_telemetry before, after;
        nvmtl_air_nir_telemetry_get(&before);
        int rc = compile(air, size, cache, specs, &result);
        if (rc != 0) fprintf(stderr, "GPUPass {%u,%u} rc=%d: %s (%s)\n", available, optional, rc,
                             result.native_error, result.graphics.diagnostic);
        CHECK(rc == 0 && result.native_status == 0);
        CHECK(result.text.diag.cache_lookup == (pass ? NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT :
                                                       NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS));
        nvmtl_air_nir_telemetry_get(&after);
        if (pass) CHECK(after.cache_hits == before.cache_hits + 1u);
        const nullarc_air_nir_graphics_result_t *g = &result.graphics;
        CHECK(g->wave_size == 32 && g->isa_bytes > 0 && g->instructions > 0);
        CHECK(g->n_buffers == n_buffers && g->n_textures == 1u + lut && g->n_samplers == 1u);
        CHECK(g->user_sgprs == 2 * (n_buffers + 1) && g->desc_table_sgpr_offset == 2 * n_buffers);
        nvmtl_air_nir_gfx_binding_map map;
        CHECK(nvmtl_air_nir_parse_graphics_bindings(result.text.gw.text, g->stage,
              n_buffers, 1u + lut, 1, &map, NULL, 0));
        CHECK(map.n_tex_slots == 2u + lut && map.buffer_unused_mask == 0);
        CHECK(map.tex_slots[0].kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D);
        if (lut) CHECK(map.tex_slots[1].kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_1D_ARRAY);
        CHECK(map.tex_slots[1 + lut].kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER);
        for (uint32_t i = 0; i < map.n_tex_slots; i++) {
            CHECK(map.tex_slots[i].metal_index == (lut && i == 1));
            CHECK(map.tex_slots[i].table_byte_off == i * 32 && !map.tex_slots[i].access_write);
        }
        CHECK(nvmtl_air_strict_compile_serialize(&result, &blob[pass], &length[pass]) == 0);
        const uint8_t *b = blob[pass];
#define WORD(field) u32(b + NVMTL_AIR_NVSC_OFF_##field)
#define BUFFER(field) u32(b + NVMTL_AIR_NVSC_OFF_BUFFER_##field + slot * 4)
        CHECK(length[pass] == NVMTL_AIR_NVSC_HEADER_BYTES + 7 + result.text.gw.text_len + g->isa_bytes);
        CHECK(!memcmp(b, NVMTL_AIR_NVSC_MAGIC, 4) && WORD(VERSION) == NVMTL_AIR_NVSC_VERSION);
        CHECK(WORD(NATIVE_KIND) == NVMTL_AIR_NVSC_NATIVE_GRAPHICS && WORD(NATIVE_STATUS) == 0);
        CHECK(WORD(STAGE) == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT && WORD(LAYOUT_VALID) == 1);
        CHECK(WORD(WAVE_SIZE) == 32 && WORD(N_BUFFERS) == n_buffers);
        const uint32_t features = NVMTL_AIR_NVSC_GFX_FEATURE_HAS_TEXTURES |
            (1u << NVMTL_AIR_NVSC_GFX_NUM_INPUTS_SHIFT) |
            ((1u + lut) << NVMTL_AIR_NVSC_GFX_N_TEXTURES_SHIFT) |
            (1u << NVMTL_AIR_NVSC_GFX_N_SAMPLERS_SHIFT);
        CHECK(WORD(FEATURE_FLAGS) == features && WORD(USER_SGPR_COUNT) == 2 * (n_buffers + 1));
        CHECK(WORD(SCRATCH_PER_WAVE) == g->scratch_bytes_per_wave);
        CHECK(WORD(ISA_LEN) == g->isa_bytes && WORD(GFX_DESC_TABLE_SGPR) == 2 * n_buffers);
        CHECK(!memcmp(b + NVMTL_AIR_NVSC_HEADER_BYTES, "GPUPass", 7));
        CHECK(!memcmp(b + length[pass] - g->isa_bytes, g->isa, g->isa_bytes));
        CHECK(u32(b + length[pass] - 4) == 0xbfb00000u);
        uint32_t slot = 0;
        for (uint32_t binding = 0; binding < 6; binding++) {
            if (!(active_buffers & (1u << binding))) continue;
            CHECK(BUFFER(BINDING) == binding && BUFFER(PARAM) == params[binding]);
            CHECK(BUFFER(TYPE_SIZE) == spans[binding] && BUFFER(TYPE_ALIGN) == aligns[binding]);
            CHECK(BUFFER(ACCESS) == NVMTL_AIR_NVSC_ACCESS_READ && BUFFER(FLAGS) == NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
            const uint8_t *arg = b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + slot * NVMTL_AIR_NVSC_ARG_SLOT_BYTES;
            CHECK(u32(arg) == NULLARC_AIR_NIR_SLOT_BUFFER && u32(arg + 4) == slot);
            CHECK(u32(arg + 8) == 2 * slot && u32(arg + 12) == 2);
            slot++;
        }
#undef BUFFER
#undef WORD
        if (!pass) printf("{%u,%u} ISA=%zu buffers=0x%02x textures=%u samplers=1 scratch=%u\n",
                          available, optional, g->isa_bytes, active_buffers, g->n_textures, g->scratch_bytes_per_wave);
        nvmtl_air_strict_compile_result_free(&result);
    }
    CHECK(length[0] == length[1] && !memcmp(blob[0], blob[1], length[0]));
    free(blob[0]);
    free(blob[1]);
}

static void check_refused(const uint8_t *air, size_t size, const char *cache,
                          const nullarc_air_nir_fc_spec_t specs[2], int status, const char *label)
{
    for (int pass = 0; pass < 2; pass++) {
        nvmtl_air_strict_compile_result_t result;
        CHECK(compile(air, size, cache, specs, &result) == status);
        CHECK(!result.graphics.isa && !result.compute.isa);
        nvmtl_air_strict_compile_result_free(&result);
    }
    if (label) printf("refused %s: %d\n", label, status);
}

static void check_loaded_images(void)
{
    const char *forbidden[] = {"libllvm", "vulkan", "radv", "turnip", "libnvmtl_translate", "gpucompiler"};
    int found = 0;
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (strstr(name, "/libnullarc_air_nir.dylib")) found++;
        for (size_t j = 0; j < sizeof forbidden / sizeof forbidden[0]; j++)
            CHECK(!strcasestr(name, forbidden[j]));
    }
    CHECK(found == 1);
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    const long size = ftell(file);
    CHECK(size > 0 && fseek(file, 0, SEEK_SET) == 0);
    uint8_t *lib = malloc((size_t)size);
    CHECK(lib && fread(lib, 1, (size_t)size, file) == (size_t)size);
    CHECK(fclose(file) == 0);
    size_t air_size = 0;
    const uint8_t *air = get_air(lib, (size_t)size, &air_size);
    const char *cache = argv[2];
    nullarc_air_nir_fc_spec_t specs[] = {
        {.index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32, .byte_size = 4},
        {.index = 1, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32, .byte_size = 4},
    };
    check_refused(air, air_size - 4, cache, specs, NVMTL_AIR_GATEWAY_ERR_CONTAINER, "truncated AIR");
    specs[1].data_type = 3;
    check_refused(air, air_size, cache, specs, NVMTL_AIR_NIR_ERR_UNSUPPORTED, "wrong constant type");
    specs[1].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    specs[1].index = 2;
    check_refused(air, air_size, cache, specs, NVMTL_AIR_NIR_ERR_UNSUPPORTED, "unknown constant index");
    specs[1].index = 1;
    specs[1].value[0] = 1;
    check_refused(air, air_size, cache, specs, NVMTL_AIR_NIR_ERR_UNSUPPORTED, "optional linearization buffer unavailable");
    CHECK(setenv("NVMTL_AIR_COMPILER_FC", "0", 1) == 0);
    specs[1].value[0] = 0;
    check_refused(air, air_size, cache, specs, NVMTL_AIR_NIR_ERR_UNSUPPORTED, "function constants disabled");
    CHECK(unsetenv("NVMTL_AIR_COMPILER_FC") == 0);

    /* The PQ encode bit has no conditional resource predicate. Each other
     * optional feature requires its available bit to enable its resources. */
    const uint32_t resource_features = 1u | 2u | 4u | 16u;
    uint32_t compiled = 0, refused = 0;
    for (uint32_t available = 0; available < 32; available++) {
        for (uint32_t optional = 0; optional < 32; optional++) {
            if (optional & ~available & resource_features) {
                specs[0].value[0] = available;
                specs[1].value[0] = optional;
                check_refused(air, air_size, cache, specs, NVMTL_AIR_NIR_ERR_UNSUPPORTED, NULL);
                refused++;
                continue;
            }
            /* The same guarded, unspecialized AIR is cached across requests.
             * A fresh directory gives each mask an independent cold/warm check. */
            char dir[4096];
            CHECK(snprintf(dir, sizeof dir, "%s/g5.XXXXXX", cache) < (int)sizeof dir);
            CHECK(mkdtemp(dir));
            check_positive(air, air_size, dir, available, optional);
            compiled++;
        }
    }
    CHECK(compiled == 324 && refused == 700);
    check_loaded_images();
    free(lib);
    printf("GPUPass: %u cold/warm specializations, %u refused masks, 5 negative cases, zero forbidden loaded images\n",
           compiled, refused);
    return 0;
}
'''


def main():
    env = {key: val for key, val in os.environ.items() if not key.startswith(("NVMTL_", "DYLD_"))}
    with tempfile.TemporaryDirectory(prefix="track-g5-") as path:
        work = Path(path)
        source, binary = work / "gpupass.c", work / "gpupass"
        source.write_text(HARNESS, encoding="utf-8")
        if provided := os.environ.get("ITEM327_NIR_DYLIB"):
            dylib = Path(provided).resolve(strict=True)
        else:
            dylib = work / "libnullarc_air_nir.dylib"
            subprocess.run(["sh", ROOT / "tools/stage3_air_nir_poc/build_dylib.sh", dylib],
                           check=True, env=env, timeout=180)
        sources = ["nvmtl_air_decode.c", "nvmtl_air_gateway.c", "nvmtl_air_loader_strict.c",
                   "nvmtl_air_strict_compile.c", "nvmtl_air_nir_loader.c"]
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1",
                        "-Wall", "-Wextra", "-Werror", "-Wl,-dead_strip", "-I", SRC,
                        source, *(SRC / name for name in sources), "-o", binary],
                       check=True, env=env, timeout=180)
        (work / "isa").mkdir()
        env.update(NVMTL_AIR_NIR_DYLIB=str(dylib), NVMTL_AIR_NIR_CACHE="1",
                   NVMTL_AIR_NIR_CACHE_DIR=str(work / "isa"))
        subprocess.run([binary, METALLIB, work], check=True, env=env, timeout=180)


if __name__ == "__main__":
    main()
