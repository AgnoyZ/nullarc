#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only coverage for static-init FC GEP queries and scalable vertex undef."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from test_track_g12_quartzcore_ubershader import Bitcode, Metadata

SRC = Path(__file__).resolve().parents[1] / "src/nmplugin"
SCALABLE = 4096
GRAPHICS = 1 | 8 | 256
STATIC = GRAPHICS | SCALABLE | 2048


def fc_fragment(lanes, gep_code, mutation=None):
    bc = Bitcode()
    names = ""

    def symbol(name):
        nonlocal names
        pair = len(names), len(name)
        names += name
        return pair

    addrspace = 1 if mutation == "addrspace" else 2
    # A name of a different length is rejected during function-body decoding
    # by the provisional FC signature tag (name_size check); a same-length
    # impostor is admitted provisionally and rejected by the STRTAB-backed
    # static-init validation.
    callee = ("air.unrecognized_constant_predicate" if mutation == "callee"
              else "air.no_function_constant_defined"
              if mutation == "callee-finalize"
              else "air.is_function_constant_defined")

    def emit_call(next_value):
        with bc.block(11):
            bc.record(1, 9)
            bc.record(gep_code, 8, 10, 0, 2, 11, 2, 12 if mutation == "offset" else 11)
        bc.record(34, 1, 0x8001, 15, next_value + 1 - 5, 1)

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        bc.string(5, "air.fc_initializer")
        bc.string(5, "air.static_init")
        with bc.block(10):
            bc.record(3, 1, 0xFFFFFFFF, 0, 18, 0, 20, 0, 61)
        with bc.block(9):
            bc.record(2, 1)
        with bc.block(17):
            bc.record(1, 17)
            bc.record(2)               # 0: void.
            bc.record(25, 0)           # 1: ptr.
            bc.record(7, 32)           # 2: i32.
            bc.record(7, 8)            # 3: i8.
            bc.record(7, 1)            # 4: i1.
            bc.record(3)               # 5: float.
            bc.record(12, 4, 5)        # 6: float4.
            bc.record(12, 2, 5)        # 7: float2.
            bc.record(12, lanes, 3)    # 8: uchar2 or uchar4.
            bc.record(8, 3, addrspace)  # 9: pointer to first FC lane.
            bc.record(8, 8, addrspace)  # 10: pointer to FC storage.
            bc.record(8, 4, 2)         # 11: pointer to predicate storage.
            bc.record(18, 0, 2, 1, 1)   # 12: ctor entry.
            bc.record(11, 1, 12)        # 13: ctor array.
            bc.record(21, 0, 0)         # 14: void ().
            bc.record(21, 0, 4, 9)      # 15: i1 (ptr).
            bc.record(21, 0, 6, 6, 7)   # 16: float4 (float4, float2).
        bc.record(7, *symbol("selector"), 8, (addrspace << 2) | 3, 7, 3,
                  lanes.bit_length(), 0 if mutation == "section" else 1,
                  0, 0, 0, 1, 0, 0, 0, 1, 0, 0)  # Value 0.
        bc.record(7, *symbol("bound"), 4, 10, 8, 3, 1, 0)  # Value 1.
        bc.record(7, *symbol("llvm.global_ctors"), 13, 2, 16, 2, 0, 0)  # Value 2.
        bc.record(8, *symbol("initialize"), 14, 0, 0, 3, 0, 0, 2, *([0] * 10))  # Value 3.
        bc.record(8, *symbol("fragment"), 16, *([0] * 16))  # Value 4.
        bc.record(8, *symbol(callee), 15, 0, 1, 0, 1, *([0] * 11))  # Value 5.
        with bc.block(11):
            bc.record(1, 8)
            bc.record(3)  # Value 6: FC initializer.
            bc.record(1, 4)
            bc.record(2)  # Value 7: initial bound value and optional FC marker.
            bc.record(1, 6)
            one = 0x3F800000
            bc.record(22, one, 0, 0, one)  # Value 8: red.
            bc.record(22, 0, one, 0, one)  # Value 9: green.
            bc.record(1, 2)
            bc.record(4, 2 * 65535)  # Value 10: ctor priority.
            bc.record(4, 0)          # Value 11: i32 0.
            bc.record(4, 2)          # Value 12: i32 1.
            bc.record(1, 1)
            bc.record(2)  # Value 13: ptr null.
            bc.record(1, 12)
            bc.record(7, 10, 3, 13)  # Value 14: ctor entry.
            bc.record(1, 13)
            bc.record(7, 14)  # Value 15: ctor array.
        with bc.block(15):
            md = Metadata(bc)
            zero, one = md.value(2, 11), md.value(2, 12)
            name = md.string("air.arg_name")
            type_name = md.string("air.arg_type_name")
            float4 = md.string("float4")
            center = md.string("air.center")
            position = md.node(zero, md.string("air.position"), center,
                               md.string("air.no_perspective"), type_name, float4,
                               name, md.string("position"), md.string("air.arg_unused"))
            uv = md.node(one, md.string("air.fragment_input"), md.string("user(uv)"),
                         center, md.string("air.perspective"), type_name, md.string("float2"),
                         name, md.string("uv"))
            rt = md.node(md.string("air.render_target"), zero, zero, type_name, float4)
            md.named("air.fragment", md.node(md.value(1, 4), md.node(rt), md.node(position, uv)))
            md.named("air.function_constants", md.node(md.value(10, 0), md.string(f"uchar{lanes}"),
                                                      md.string("selector"), zero, md.value(4, 7)))
        with bc.block(12):
            bc.record(1, 1)
            if mutation != "outside-ctor":
                emit_call(16)  # Local values 16 (GEP) and 17 (query).
                bc.record(44, 18 - 1, 1, 1, 0)  # Store query result in bound.
            bc.record(10)
        with bc.block(12):
            bc.record(1, 4)
            if mutation == "outside-ctor":
                emit_call(18)  # Values 16 and 17 are the fragment arguments.
            bc.record(20, 18 - 1, 4, 1, 0)  # Value 18: load bound.
            bc.record(11, 1, 2, 1)
            bc.record(11, 3)
            bc.record(11, 3)
            bc.record(16, 6, 2 * (19 - 8), 1, 2 * (19 - 9), 2)
            bc.record(10, 1)
    bc.strtab(names)
    return bytes(bc.data)


def vertex(mutation=None, fields=13):
    bc = Bitcode()
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 8)
            bc.record(25, 0)              # 0: ptr.
            bc.record(7, 32)              # 1: i32.
            bc.record(3)                  # 2: float.
            bc.record(12, 4, 2)           # 3: float4.
            bc.record(12, 2, 1)           # 4: int2.
            bc.record(18, 1, 2)           # 5: nested struct candidate.
            shape = ([3, 2, 1, 4] * 5)[:fields]
            if mutation == "pointer":
                shape[-1] = 0
            elif mutation == "nested":
                shape[-1] = 5
            bc.record(18, 1, *shape)      # 6: packed vertex output.
            bc.record(21, 0, 6, 6)       # 7: output (output).
        bc.record(8, 0, 6, 7, *([0] * 16))  # Value 0: vertex entry.
        with bc.block(11):
            bc.record(1, 1)
            bc.record(4, 0)  # Value 1: i32 argument ordinal.
        with bc.block(15):
            md = Metadata(bc)
            name = md.string("air.arg_name")
            type_name = md.string("air.arg_type_name")
            arg = md.node(md.value(1, 1), type_name, md.string("TestOut"), name, md.string("out"))
            position = md.node(md.string("air.position"), type_name, md.string("float4"))
            stage = "air.fragment" if mutation == "non-vertex" else "air.vertex"
            md.named(stage, md.node(md.value(0, 0), md.node(position), md.node(arg)))
        with bc.block(12):
            bc.record(1, 14)
            with bc.block(11):
                bc.record(1, 6)
                bc.record(3)  # Local value 3.
            for block in range(1, 14):
                bc.record(11, block)
            bc.record(10, 1 if mutation == "return-undef" else 2)
    bc.strtab("vertex")
    return bytes(bc.data)


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include "nvmtl_air_nir_abi.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 7);
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    uint8_t data[65536];
    const size_t size = fread(data, 1, sizeof data, f);
    CHECK(feof(f) && fclose(f) == 0);
    const uint32_t flags = (uint32_t)strtoul(argv[2], NULL, 10);
    const int expected = atoi(argv[3]);
    const uint32_t block = (uint32_t)atoi(argv[4]), record = (uint32_t)atoi(argv[5]);
    const uint32_t lanes = (uint32_t)atoi(argv[6]);
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int rc = nvmtl_air_decode_semantic_ex(data, size, flags, &info, mod, &err);
    if (rc != expected || (rc && (err.block_id != block || err.record_code != record)))
        fprintf(stderr, "%s decode %d block %u record %u bit %zu, expected %d/%u/%u\n",
                argv[1], rc, err.block_id, err.record_code, err.bit_offset, expected, block, record);
    CHECK(rc == expected && err.status == expected);
    CHECK(!rc || (err.block_id == block && err.record_code == record));
    if (rc == 0) {
        char text[8192];
        size_t length = 0;
        if (lanes) {
            const nvmtl_air_sem_inst_t *call = &mod->functions[0].insts[0];
            CHECK(mod->has_static_init && mod->air_entry_function == 1u);
            CHECK(call->kind == NVMTL_AIR_SEM_INST_CALL && call->operand_count == 2u);
            CHECK(call->operands[1].kind == NVMTL_AIR_SEM_VALUE_CONSTANT);
            const nvmtl_air_sem_const_t *gep = &mod->constants[call->operands[1].index];
            CHECK(gep->kind == NVMTL_AIR_SEM_CONST_GEP && !gep->executable && gep->gep_offset == 0u);
            const nvmtl_air_static_spec_t spec = {
                .index = 0, .data_type = lanes == 2 ? NULLARC_AIR_NIR_FC_TYPE_UINT8X2
                                                  : NULLARC_AIR_NIR_FC_TYPE_UINT8X4,
                .byte_size = lanes, .value = {0},
            };
            mod->static_specs = &spec;
            char returns[2][128] = {{0}};
            for (uint32_t present = 0; present < 2u; present++) {
                mod->static_spec_count = present;
                CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
                const char *ret = strstr(text, "ret <4 x float> <");
                CHECK(ret && strchr(ret, '\n'));
                const size_t n = (size_t)(strchr(ret, '\n') - ret);
                CHECK(n < sizeof returns[0]);
                memcpy(returns[present], ret, n);
            }
            CHECK(strcmp(returns[0], "ret <4 x float> <float 0x00000000, "
                         "float 0x3F800000, float 0x00000000, float 0x3F800000>") == 0);
            CHECK(strcmp(returns[1], "ret <4 x float> <float 0x3F800000, "
                         "float 0x00000000, float 0x00000000, float 0x3F800000>") == 0);
        } else {
            const nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
            CHECK(mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX && fn->block_count == 14u);
            CHECK(mod->const_count == 2u);
            const nvmtl_air_sem_const_t *c = &mod->constants[1];
            CHECK(c->kind == NVMTL_AIR_SEM_CONST_UNDEF && !c->executable && c->type_id == fn->ret_type);
            CHECK(mod->types[c->type_id].field_count == 13u);
            CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
            CHECK(strstr(text, "ret <{ <4 x float>, float, i32, <2 x i32>"));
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
    env.update(ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="halt_on_error=1")
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    cases = {
        "fc-uchar2": (fc_fragment(2, 12), STATIC, 0, 0, 0, 2),
        "fc-uchar4": (fc_fragment(4, 20), STATIC, 0, 0, 0, 4),
        "vertex": (vertex(), GRAPHICS | SCALABLE, 0, 0, 0, 0),
        "fc-callee": (fc_fragment(4, 20, "callee"), STATIC, -20, 12, 34, 0),
        "fc-callee-finalize": (fc_fragment(4, 20, "callee-finalize"), STATIC, -21, 12, 34, 0),
        "fc-outside-ctor": (fc_fragment(4, 20, "outside-ctor"), STATIC, -20, 12, 34, 0),
        "fc-offset": (fc_fragment(4, 20, "offset"), STATIC, -20, 12, 34, 0),
        "fc-section": (fc_fragment(4, 20, "section"), STATIC, -20, 12, 34, 0),
        "fc-addrspace": (fc_fragment(4, 20, "addrspace"), STATIC, -20, 11, 20, 0),
        "legacy-vertex": (vertex(), GRAPHICS, -20, 11, 3, 0),
        "oversized-vertex": (vertex(fields=17), GRAPHICS | SCALABLE, -20, 11, 3, 0),
        "non-vertex": (vertex("non-vertex"), GRAPHICS | SCALABLE, -20, 11, 3, 0),
        "pointer-field": (vertex("pointer"), GRAPHICS | SCALABLE, -20, 11, 3, 0),
        "nested-field": (vertex("nested"), GRAPHICS | SCALABLE, -20, 11, 3, 0),
        "return-undef": (vertex("return-undef"), GRAPHICS | SCALABLE, -20, 12, 10, 0),
    }
    with tempfile.TemporaryDirectory(prefix="track-g16-") as directory:
        work = Path(directory)
        source, binary = work / "harness.c", work / "harness"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-I", SRC, source,
                        SRC / "nvmtl_air_decode.c", "-o", binary], check=True, env=env)
        for name, (data, *checks) in cases.items():
            path = work / (name + ".bc")
            path.write_bytes(data)
            subprocess.run([binary, path, *(str(check) for check in checks)], check=True, env=env)
    print(f"Track G16: {len(cases)} hand-authored decoder cases passed")


if __name__ == "__main__":
    main()
