#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only regression for bounded AIR CFG decoding and specialization."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import subprocess
import tempfile

from test_track_g11_quartzcore_fixed_frag import quartzcore_slice_and_wrapper


ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src/nmplugin"


class Bitcode:
    def __init__(self):
        self.data = bytearray((0x42, 0x43, 0xC0, 0xDE))
        self.bit = 32
        self.width = 2

    def put(self, value, bits):
        for shift in range(bits):
            byte, bit = divmod(self.bit, 8)
            if bit == 0:
                self.data.append(0)
            self.data[byte] |= ((value >> shift) & 1) << bit
            self.bit += 1

    def vbr(self, value, width=6):
        continuation = 1 << (width - 1)
        while value >= continuation:
            self.put((value & (continuation - 1)) | continuation, width)
            value >>= width - 1
        self.put(value, width)

    def align(self):
        self.put(0, -self.bit % 32)

    @contextmanager
    def block(self, kind, width=2):
        self.put(1, self.width)
        self.vbr(kind, 8)
        self.vbr(width, 4)
        self.align()
        length = self.bit // 8
        self.put(0, 32)
        parent, self.width = self.width, width
        yield
        self.put(0, self.width)
        self.align()
        self.width = parent
        words = (self.bit // 8 - length - 4) // 4
        self.data[length:length + 4] = words.to_bytes(4, "little")

    def record(self, kind, *operands):
        self.put(3, self.width)
        self.vbr(kind)
        self.vbr(len(operands))
        for value in operands:
            self.vbr(value)

    def string(self, kind, value):
        self.record(kind, *value.encode("ascii"))

    def strtab(self, value):
        with self.block(23, 3):
            self.put(2, self.width)
            self.vbr(2, 5)  # Two abbreviation operands.
            self.put(1, 1)
            self.vbr(1, 8)  # Literal string-table record code.
            self.put(0, 1)
            self.put(5, 3)  # Blob encoding.
            self.put(4, self.width)
            self.vbr(len(value))
            self.align()
            for byte in value.encode("ascii"):
                self.put(byte, 8)
            self.align()


class Metadata:
    def __init__(self, bitcode):
        self.bitcode = bitcode
        self.count = 0

    def add(self, kind, *operands):
        self.bitcode.record(kind, *operands)
        self.count += 1
        return self.count  # Node operands use one-based IDs.

    def string(self, value):
        return self.add(1, *value.encode("ascii"))

    def value(self, type_id, value_id):
        return self.add(2, type_id, value_id)

    def node(self, *operands):
        return self.add(3, *operands)

    def named(self, name, node):
        self.bitcode.string(4, name)
        self.bitcode.record(10, node - 1)


def kernel(blocks=70, instructions=700, mutation=None):
    bc = Bitcode()
    with bc.block(8):
        bc.record(1, 2)  # Module version and relative value encoding.
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 5)
            bc.record(2)          # 0: void.
            bc.record(25, 0)      # 1: ptr.
            bc.record(7, 32)      # 2: i32.
            bc.record(21, 0, 2, 2)  # 3: i32 (i32).
            bc.record(7, 8)       # 4: i8.
        bc.record(8, 0, 6, 3, *([0] * 16))  # Value 0: @kernel.
        with bc.block(11):
            bc.record(1, 2)
            bc.record(4, 0)  # Value 1: i32 0.
            bc.record(4, 2)  # Value 2: i32 1.
            bc.record(1, 4)
            bc.record(4, 2)  # Value 3: i8 1.
        with bc.block(15):
            md = Metadata(bc)
            fn = md.value(1, 0)
            zero = md.value(2, 1)
            arg = md.node(zero, md.string("air.arg_type_name"), md.string("uint"),
                          md.string("air.arg_name"), md.string("x"))
            md.named("air.kernel", md.node(fn, md.node(), md.node(arg)))
        with bc.block(12):
            bc.record(1, blocks)
            next_value = 5  # Value 4 is the argument.
            # Enter block 64 before branching to a diamond. A sibling use of
            # an SSA value defined in block 65 crosses a dominator bitset word.
            for block in range(64):
                bc.record(11, block + 1)
            for _ in range(instructions):
                bc.record(2, 1, next_value - 2, 10)  # and the previous value with 1.
                next_value += 1
            switch = [2, 1, 66, 2, 65]
            if mutation == "default":
                switch[2] = blocks
            elif mutation == "case-target":
                switch[4] = blocks
            elif mutation == "case-type":
                switch[3] = 3
            elif mutation == "duplicate":
                switch.extend((2, 66))
            elif mutation == "arity":
                switch.pop()
            bc.record(12, *switch)
            # Both edges converge on block 67. The block 65 result may only
            # be used on that edge, as tested by the switch-dominance case.
            bc.record(2, 1, next_value - 2, 10)
            next_value += 1
            bc.record(11, 67)
            if mutation == "dominance":
                bc.record(2, 1, next_value - 2, 10)
                next_value += 1
            bc.record(11, 67)
            for block in range(67, blocks - 1):
                bc.record(11, block + 1)
            bc.record(10, next_value - 1)  # Return the module's i32 0.
    bc.strtab("kernel")
    return bytes(bc.data)


def fragment():
    bc = Bitcode()
    names = ""

    def symbol(name):
        nonlocal names
        pair = (len(names), len(name))
        names += name
        return pair

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        bc.string(5, "air.fc_initializer")
        bc.string(5, "air.static_init")
        with bc.block(17):
            bc.record(1, 13)
            bc.record(2)               # 0: void.
            bc.record(25, 0)           # 1: ptr.
            bc.record(7, 32)           # 2: i32.
            bc.record(7, 8)            # 3: i8.
            bc.record(7, 1)            # 4: i1.
            bc.record(3)               # 5: float.
            bc.record(12, 4, 5)        # 6: float4.
            bc.record(12, 2, 5)        # 7: float2.
            bc.record(8, 3, 2)         # 8: i8 addrspace(2)*.
            bc.record(18, 0, 2, 1, 1)  # 9: {i32, ptr, ptr}.
            bc.record(11, 1, 9)        # 10: ctor array.
            bc.record(21, 0, 6, 6, 7)  # 11: float4 (float4, float2).
            bc.record(21, 0, 0)        # 12: void ().
        bc.record(7, *symbol("source"), 3, 11, 6, 3, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0)
        bc.record(7, *symbol("bound"), 3, 10, 7, 3, 1, 0)
        bc.record(7, *symbol("llvm.global_ctors"), 10, 2, 16, 2, 0, 0)
        # Match the installed QuartzCore entry. The gateway uses this name to
        # select the compositor ABI marker for static-init fragments.
        bc.record(8, *symbol("fixed_frag_lpf_cpf"), 11, *([0] * 16))
        bc.record(8, *symbol("initialize"), 12, 0, 0, 3, 0, 0, 2, *([0] * 10))
        with bc.block(11):
            bc.record(1, 3)
            bc.record(3)      # Value 5: i8 undef, FC initializer.
            bc.record(4, 0)   # Value 6: i8 0, bound initializer.
            bc.record(4, 2)   # Value 7: i8 1.
            bc.record(4, 4)   # Value 8: i8 2.
            bc.record(1, 2)
            bc.record(4, 2 * 65535)  # Value 9: ctor priority.
            bc.record(4, 0)   # Value 10: i32 0.
            bc.record(4, 2)   # Value 11: i32 1.
            bc.record(1, 4)
            bc.record(4, 3)   # Value 12: i1 true, required.
            bc.record(1, 1)
            bc.record(2)      # Value 13: ptr null.
            bc.record(1, 9)
            bc.record(7, 9, 4, 13)   # Value 14: constructor entry.
            bc.record(1, 10)
            bc.record(7, 14)  # Value 15: constructor array.
            bc.record(1, 6)
            one = 0x3F800000
            bc.record(22, one, 0, 0, one)  # Value 16: red.
            bc.record(22, 0, one, 0, one)  # Value 17: green.
            bc.record(22, 0, 0, one, one)  # Value 18: blue.
        with bc.block(15):
            md = Metadata(bc)
            zero, one = md.value(2, 10), md.value(2, 11)
            name_key = md.string("air.arg_name")
            type_key = md.string("air.arg_type_name")
            float4 = md.string("float4")
            center = md.string("air.center")
            position = md.node(zero, md.string("air.position"), center,
                               md.string("air.no_perspective"), type_key, float4,
                               name_key, md.string("position"), md.string("air.arg_unused"))
            uv = md.node(one, md.string("air.fragment_input"), md.string("user(uv)"),
                         center, md.string("air.perspective"), type_key, md.string("float2"),
                         name_key, md.string("uv"))
            rt = md.node(md.string("air.render_target"), zero, zero, type_key, float4)
            md.named("air.fragment", md.node(md.value(1, 3), md.node(rt), md.node(position, uv)))
            md.named("air.function_constants", md.node(md.value(8, 0), md.string("uchar"),
                                                      md.string("selector"), zero, md.value(4, 12)))
        with bc.block(12):
            bc.record(1, 71)
            for block in range(64):
                bc.record(11, block + 1)
            bc.record(20, 21 - 1, 3, 1, 0)  # Value 21: load bound.
            bc.record(3, 1, 4, 0)          # Value 22: trunc i8 to i1.
            bc.record(12, 3, 2, 65, 7, 66, 8, 66)
            bc.record(11, 67)  # Block 65, default.
            bc.record(11, 67)  # Block 66, both cases.
            bc.record(16, 6, 2 * (23 - 16), 65, 2 * (23 - 17), 66)
            bc.record(11, 68, 69, 24 - 22)  # Block 67: fold the i1 branch.
            bc.record(11, 70)  # Block 68, selected switch color.
            bc.record(11, 70)  # Block 69, blue.
            bc.record(16, 6, 2 * (24 - 23), 68, 2 * (24 - 18), 69)
            bc.record(10, 1)
        with bc.block(12):
            bc.record(1, 1)
            bc.record(20, 19, 3, 1, 0)
            bc.record(44, 20 - 1, 1, 1, 0)
            bc.record(10)
    bc.strtab(names)
    return bytes(bc.data)


HARNESS = r'''
#define _DARWIN_C_SOURCE
#include "nvmtl_air_decode.h"
#include "nvmtl_air_strict_compile.h"
#include <errno.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)

static unsigned spawn_calls;
static int block_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attrs, char *const args[], char *const env[])
{
    (void)pid; (void)path; (void)actions; (void)attrs; (void)args; (void)env;
    ++spawn_calls;
    return EPERM;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement; const void *original; } spawn_hooks[] = {
    {(const void *)block_spawn, (const void *)posix_spawn},
    {(const void *)block_spawn, (const void *)posix_spawnp},
};

static uint32_t u32(const uint8_t *data)
{
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 |
           (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static int check_compile(const uint8_t *data, size_t size, const char *cache)
{
    nullarc_air_nir_fc_spec_t spec = {.index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8,
                                     .byte_size = 1, .value = {1}};
    uint8_t *payload[2] = {0};
    size_t length[2] = {0};
    for (unsigned pass = 0; pass < 2; pass++) {
        nvmtl_air_strict_compile_result_t result;
        nvmtl_air_nir_telemetry before, after;
        nvmtl_air_nir_telemetry_get(&before);
        const int rc = nvmtl_air_strict_compile_expected_fc(data, size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                             "fixed_frag_lpf_cpf", cache, 0, &spec, 1, NULL, &result);
        if (rc) fprintf(stderr, "strict compile %d: %s (%s), decode %d block %u record %u guard %u g(stage=%u buf=%u arg=%u slots=%u tex=%u samp=%u in=%u out=%u sgpr=%u desc=%u col=%08x mask=%08x)\n",
                        rc, result.native_error, result.graphics.diagnostic, result.text.diag.decode_status,
                        result.text.diag.decode_block_id, result.text.diag.decode_record_code,
                        result.text.diag.guard_reason, result.graphics.stage, result.graphics.n_buffers,
                        result.graphics.arg_abi, result.graphics.n_arg_slots, result.graphics.n_textures,
                        result.graphics.n_samplers, result.graphics.num_inputs, result.graphics.num_outputs,
                        result.graphics.user_sgprs, result.graphics.desc_table_sgpr_offset,
                        result.graphics.spi_shader_col_format, result.graphics.cb_shader_mask);
        CHECK(rc == 0);
        CHECK(result.text.diag.cache_lookup == (pass ? NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT :
                                                       NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS));
        nvmtl_air_nir_telemetry_get(&after);
        if (pass) CHECK(after.cache_hits == before.cache_hits + 1);
        CHECK(result.graphics.wave_size == 32 && result.graphics.isa_bytes > 0);
        CHECK(nvmtl_air_strict_compile_serialize(&result, &payload[pass], &length[pass]) == 0);
        const uint8_t *p = payload[pass];
        CHECK(length[pass] == NVMTL_AIR_NVSC_HEADER_BYTES + strlen("fixed_frag_lpf_cpf") +
                              result.text.gw.text_len + result.graphics.isa_bytes);
        CHECK(!memcmp(p, NVMTL_AIR_NVSC_MAGIC, 4));
        CHECK(u32(p + NVMTL_AIR_NVSC_OFF_VERSION) == NVMTL_AIR_NVSC_VERSION);
        CHECK(u32(p + NVMTL_AIR_NVSC_OFF_STAGE) == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
        CHECK(u32(p + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID) == 1);
        CHECK(u32(p + length[pass] - 4) == 0xbfb00000u);
        nvmtl_air_strict_compile_result_free(&result);
    }
    CHECK(length[0] == length[1] && !memcmp(payload[0], payload[1], length[0]));
    free(payload[0]);
    free(payload[1]);

    const char *forbidden[] = {"libllvm", "vulkan", "radv", "turnip", "libnvmtl_translate", "gpucompiler"};
    unsigned frontend = 0;
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        frontend += strstr(name, "/libnullarc_air_nir.dylib") != NULL;
        for (size_t j = 0; j < sizeof forbidden / sizeof forbidden[0]; j++) CHECK(!strcasestr(name, forbidden[j]));
    }
    CHECK(frontend == 1 && spawn_calls == 0);
    printf("Hand-authored fragment: GFX11 NVSC cold/warm parity, forbidden_images=0 spawn=0\n");
    return 0;
}

int main(int argc, char **argv)
{
    CHECK(argc == 6);
    const int expected = atoi(argv[2]);
    const uint32_t blocks = (uint32_t)strtoul(argv[3], NULL, 10);
    const uint32_t flags = (uint32_t)strtoul(argv[4], NULL, 10);
    uint8_t data[256 * 1024];
    FILE *file = fopen(argv[1], "rb");
    CHECK(file);
    const size_t size = fread(data, 1, sizeof data, file);
    CHECK(feof(file));
    CHECK(fclose(file) == 0);
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int static_init = (flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0;
    const int rc = static_init ? nvmtl_air_fragment_static_init_decode_ex(data, size, flags, &info, mod, &err) :
                                nvmtl_air_decode_semantic_ex(data, size, flags, &info, mod, &err);
    if (rc != expected) fprintf(stderr, "%s: decode %d expected %d, block %u record %u bit %zu\n",
                                argv[1], rc, expected, err.block_id, err.record_code, err.bit_offset);
    CHECK(rc == expected && err.status == expected);
    if (rc == 0 && blocks == 0u) {
        /* Track G20-A: the installed QuartzCore fixed_frag_lpf_cpf wrapper now
         * closes under the scalable static-init decoder flags. Verify the
         * golden module/function counts instead of the former boundary. */
        CHECK(static_init);
        CHECK(mod->func_count == 77u && mod->declaration_count == 74u &&
              mod->global_count == 154u && mod->type_count == 211u &&
              mod->const_count == 1461u);
        CHECK(mod->has_static_init == 1u);
        CHECK(mod->functions[1].block_count == 546u);
        CHECK(mod->cfg_storage != NULL);
    } else if (rc == 0) {
        CHECK(mod->func_count == (static_init ? 2u : 1u) && mod->functions[0].block_count == blocks);
        CHECK(mod->cfg_storage != NULL);
        char *out = malloc(NVMTL_AIR_SEM_MAX_SCALABLE_TEXT);
        CHECK(out);
        size_t length = 0;
        CHECK(nvmtl_air_decode_to_text(mod, out, NVMTL_AIR_SEM_MAX_SCALABLE_TEXT, &length, &err) == 0);
        CHECK(length == strlen(out));
        CHECK(strstr(out, "bb67:"));
        if (static_init) {
            CHECK(strstr(out, "switch i8") && strstr(out, "phi <4 x float>"));
            nvmtl_air_static_spec_t spec = {.index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8,
                                            .byte_size = 1, .value = {1}};
            mod->static_specs = &spec;
            CHECK(nvmtl_air_decode_to_text(mod, out, NVMTL_AIR_SEM_MAX_SCALABLE_TEXT, &length, &err) == -20);
            CHECK(err.status == -20 && length == 0 && out[0] == 0);
            mod->static_spec_count = 1;
            spec.data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL;
            CHECK(nvmtl_air_decode_to_text(mod, out, NVMTL_AIR_SEM_MAX_SCALABLE_TEXT, &length, &err) == -20);
            CHECK(err.status == -20 && length == 0 && out[0] == 0);
            spec.data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8;
            char colors[3][256];
            for (unsigned selector = 1; selector <= 3; selector++) {
                spec.value[0] = selector;
                CHECK(nvmtl_air_decode_to_text(mod, out, NVMTL_AIR_SEM_MAX_SCALABLE_TEXT, &length, &err) == 0);
                CHECK(length == strlen(out));
                CHECK(!strstr(out, "switch ") && !strstr(out, "  br ") && !strstr(out, "phi "));
                CHECK(!strstr(out, "@initialize") && !strstr(out, "air.function_constants"));
                const char *ret = strstr(out, "ret <4 x float>");
                CHECK(ret);
                const char *end = strchr(ret, '\n');
                CHECK(end && (size_t)(end - ret) < sizeof colors[0]);
                snprintf(colors[selector - 1], sizeof colors[0], "%.*s", (int)(end - ret), ret);
            }
            CHECK(strcmp(colors[0], colors[1]) && strcmp(colors[1], colors[2]) && strcmp(colors[2], colors[0]));
            CHECK(check_compile(data, size, argv[5]) == 0);
        } else {
            CHECK(strstr(out, "switch i32") && strstr(out, "i32 1, label %bb65"));
            CHECK(strstr(out, "ret i32 0"));
        }
        mod->static_specs = NULL;
        mod->static_spec_count = 0;
        CHECK(nvmtl_air_decode_to_text(mod, out, 32, &length, &err) == NVMTL_AIR_DECODE_ERR_OVERSIZE);
        CHECK(length == 0 && out[0] == 0);
        free(out);
    } else {
        CHECK(mod->cfg_storage == NULL);
        if (static_init && expected == NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE) {
            printf("Installed QuartzCore fixed_frag_lpf_cpf: scalable decode=%d block=%u record=%u bit=%zu\n",
                   rc, err.block_id, err.record_code, err.bit_offset);
            CHECK(err.block_id == 11u && err.record_code == 1u && err.bit_offset == 220196u);
        }
    }
    nvmtl_air_sem_release_cfg(mod);
    free(mod);
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()
    env = {key: value for key, value in os.environ.items() if not key.startswith(("NVMTL_", "DYLD_"))}
    env["UBSAN_OPTIONS"] = "halt_on_error=1"
    dylib = ROOT / "build/item328_native_standalone/libnullarc_air_nir.dylib"
    if not dylib.is_file():
        parser.error("build the real-Mesa strict compiler first")
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    scalable = 4096 | 1  # SCALABLE_CFG | FLOAT_VECTOR.
    with tempfile.TemporaryDirectory(prefix="track-g12-") as directory:
        work = Path(directory)
        (work / "text").mkdir()
        (work / "isa").mkdir()
        env.update(NVMTL_AIR_NIR_DYLIB=str(dylib), NVMTL_AIR_COMPILER_FC="1",
                   NVMTL_AIR_NIR_CACHE="1", NVMTL_AIR_NIR_CACHE_DIR=str(work / "isa"))
        source, binary = work / "cfg.c", work / "cfg"
        source.write_text(HARNESS, encoding="utf-8")
        sources = ("nvmtl_air_decode.c", "nvmtl_air_gateway.c", "nvmtl_air_loader_strict.c",
                   "nvmtl_air_strict_compile.c", "nvmtl_air_nir_loader.c")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-Wl,-dead_strip", "-I", SRC, source,
                        *(SRC / name for name in sources), "-o", binary], check=True, env=env)
        cases = {
            "wide": (kernel(), 0, 70, scalable),
            "block-limit": (kernel(blocks=1024), 0, 1024, scalable),
            "instruction-limit": (kernel(instructions=4026), 0, 70, scalable),
            "over-block-limit": (kernel(blocks=1025), -22, 0, scalable),
            "over-instruction-limit": (kernel(instructions=4027), -22, 0, scalable),
            "legacy-block-limit": (kernel(), -22, 0, scalable & ~4096),
            "truncated": (kernel()[:-1], -16, 0, scalable),
            "specialized": (fragment(), 0, 71, 4096 | 2048),
        }
        for mutation in ("default", "case-target", "case-type", "duplicate", "dominance", "arity"):
            cases[mutation] = (kernel(mutation=mutation), -9 if mutation == "arity" else -20, 0, scalable)
        for name, (data, expected, blocks, flags) in cases.items():
            path = work / (name + ".bc")
            path.write_bytes(data)
            subprocess.run([binary, path, str(expected), str(blocks), str(flags), work / "text"],
                           check=True, env=env)
        wrapper, _ = quartzcore_slice_and_wrapper()
        path = work / "quartzcore.air"
        path.write_bytes(wrapper)
        subprocess.run([binary, path, "0", "0", str(4096 | 2048), work / "text"], check=True, env=env)
    print(f"Track G12: {len(cases)} hand-authored CFG cases passed")


if __name__ == "__main__":
    main()
