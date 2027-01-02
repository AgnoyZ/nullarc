#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only Track G17 regression coverage for static-init integer BINOPs,
bounded CAST_BITCAST and SELECT/BITCAST pointer provenance on addrspace-2 LOAD."""

from __future__ import annotations

import argparse
import inspect
import os
from pathlib import Path
import subprocess
import tempfile

from test_track_g12_quartzcore_ubershader import Bitcode, Metadata, fragment

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src/nmplugin"


def static_arith_fragment() -> bytes:
    """Track G12 fixture whose constructor computes ((selector + 2) * 2) - 1."""
    source = inspect.getsource(fragment).replace("def fragment():", "def _fixture():", 1)
    old = (
        "        with bc.block(12):\n"
        "            bc.record(1, 1)\n"
        "            bc.record(20, 19, 3, 1, 0)\n"
        "            bc.record(44, 20 - 1, 1, 1, 0)\n"
        "            bc.record(10)"
    )
    new = (
        "        with bc.block(12):\n"
        "            bc.record(1, 1)\n"
        "            bc.record(20, 19, 3, 1, 0)  # Value 19: load FC storage.\n"
        "            bc.record(2, 1, 12, 0, 3)   # Value 20: add nuw/nsw i8 2 (flags stripped).\n"
        "            bc.record(2, 1, 13, 2)      # Value 21: mul i8 2 (value 8).\n"
        "            bc.record(2, 1, 15, 1)      # Value 22: sub i8 1 (value 7).\n"
        "            bc.record(44, 23 - 1, 1, 1, 0)\n"
        "            bc.record(10)"
    )
    if old not in source:
        raise AssertionError("Track G12 fixture constructor changed")
    namespace = {"Bitcode": Bitcode, "Metadata": Metadata}
    exec(source.replace(old, new), namespace)
    return namespace["_fixture"]()


def vertex_fixture(mutation: str | None = None) -> bytes:
    """Hand-authored scalable vertex entry exercising Track G17 instruction forms."""
    bc = Bitcode()

    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 13)
            bc.record(7, 32)                # 0: i32
            bc.record(7, 8)                 # 1: i8
            bc.record(7, 1)                 # 2: i1
            bc.record(3)                    # 3: float
            bc.record(12, 4, 3)             # 4: float4
            bc.record(12, 4, 1)             # 5: <4 x i8>
            bc.record(12, 2, 0)             # 6: int2
            bc.record(8, 4, 2)              # 7: ptr addrspace(2) to float4
            bc.record(8, 1, 2)              # 8: ptr addrspace(2) to i8
            bc.record(8, 1, 1)              # 9: ptr addrspace(1) to i8
            bc.record(18, 1, 4, 0, 6, 4, 0)  # 10: packed vertex output
            bc.record(21, 0, 10, 10, 8, 8, 9)  # 11: output(output, ptr2, ptr2, ptr1)
            bc.record(7, 64)                # 12: i64
        bc.record(8, 0, 6, 11, *([0] * 16))  # Value 0: vertex entry.
        with bc.block(11):
            bc.record(1, 0)
            bc.record(4, 0)  # Value 1: i32 0 (arg index for parameter 0).
            bc.record(4, 2)  # Value 2: i32 1.
            bc.record(4, 4)  # Value 3: i32 2.
            bc.record(4, 6)  # Value 4: i32 3.
        with bc.block(15):
            md = Metadata(bc)
            type_name = md.string("air.arg_type_name")
            name = md.string("air.arg_name")
            zero, one = md.value(0, 1), md.value(0, 2)
            two, three = md.value(0, 3), md.value(0, 4)
            a0 = md.node(zero, type_name, md.string("TestOut"), name, md.string("out"))
            a1 = md.node(one, type_name, md.string("float4"), name, md.string("p1"))
            a2 = md.node(two, type_name, md.string("float4"), name, md.string("p2"))
            a3 = md.node(three, type_name, md.string("float4"), name, md.string("p3"))
            position = md.node(md.string("air.position"), type_name, md.string("float4"))
            md.named("air.vertex", md.node(md.value(11, 0), md.node(position),
                                           md.node(a0, a1, a2, a3)))
        with bc.block(12):
            bc.record(1, 14)
            value_base = 5  # Value 0 function + values 1..4 constants.
            base = value_base + 4  # Parameters 0..3 occupy values 5..8.
            with bc.block(11):
                bc.record(1, 10)
                bc.record(3)             # Undef packed output struct.
                undef_out = base
                base += 1
                bc.record(1, 0)
                bc.record(4, 0)          # i32 0.
                c_i32 = base
                base += 1
                bc.record(1, 3)
                bc.record(6, 0x3F800000)  # float 1.0.
                c_f32 = base
                base += 1
                bc.record(1, 5)
                bc.record(2)             # <4 x i8> zeroinitializer.
                c_v4i8 = base
                base += 1
                bc.record(1, 2)
                bc.record(4, 3)          # i1 true.
                c_true = base
                base += 1
                undef_ptr = None
                if mutation in ("select-undef-arm", "select-null-arm"):
                    bc.record(1, 8)
                    bc.record(3 if mutation == "select-undef-arm" else 2)
                    undef_ptr = base
                    base += 1

            def cast(src_vid: int, dst_type: int) -> int:
                nonlocal base
                bc.record(3, base - src_vid, dst_type, 11)
                result = base
                base += 1
                return result

            if mutation == "add-outside-static-init":
                bc.record(2, base - c_i32, base - c_i32, 0)
                base += 1
            elif mutation == "bitcast-bad-width":
                cast(c_i32, 12)
            elif mutation == "bitcast-cross-as":
                cast(8, 7)  # ptr as1 argument -> ptr as2 float4.
            elif mutation == "bitcast-aggregate":
                cast(undef_out, 0)
            else:
                v_f2i = cast(c_f32, 0)
                cast(v_f2i, 3)
                v_v2i = cast(c_v4i8, 0)
                cast(v_v2i, 5)
                v_pbc = cast(6, 7)  # ptr as2 i8 argument -> ptr as2 float4.
                bc.record(20, base - v_pbc, 4, 5, 0)
                base += 1
                if mutation == "select-mixed-as":
                    arm_a, arm_b = 6, 8
                elif mutation == "select-non-pointer":
                    arm_a, arm_b = 6, c_i32
                elif mutation in ("select-undef-arm", "select-null-arm"):
                    arm_a, arm_b = 6, undef_ptr
                else:
                    arm_a, arm_b = 6, 7
                bc.record(5, base - arm_a, base - arm_b, base - c_true)
                selected = base
                base += 1
                bc.record(20, base - selected, 1, 1, 0)
                base += 1
            for block in range(1, 14):
                bc.record(11, block)
            bc.record(10, base - value_base)
    bc.strtab("vertex")
    return bytes(bc.data)


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include "nvmtl_air_nir_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 7);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file);
    static uint8_t data[1 << 20];
    const size_t size = fread(data, 1, sizeof data, file);
    CHECK(feof(file) && fclose(file) == 0);
    const uint32_t flags = (uint32_t)strtoul(argv[2], NULL, 10);
    const int expected = atoi(argv[3]);
    const uint32_t block = (uint32_t)strtoul(argv[4], NULL, 10);
    const uint32_t record = (uint32_t)strtoul(argv[5], NULL, 10);
    const int mode = atoi(argv[6]);
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int rc = nvmtl_air_decode_semantic_ex(data, size, flags, &info, mod, &err);
    if (rc != expected || (rc && (err.block_id != block || err.record_code != record)))
        fprintf(stderr, "%s: decode %d block %u record %u bit %zu, expected %d/%u/%u\n",
                argv[1], rc, err.block_id, err.record_code, err.bit_offset,
                expected, block, record);
    CHECK(rc == expected && err.status == expected);
    if (rc != 0) {
        CHECK(err.block_id == block && err.record_code == record);
    } else if (mode == 0) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[0];
        CHECK(fn->inst_count == 21u);
        CHECK(fn->insts[0].kind == NVMTL_AIR_SEM_INST_CAST &&
              fn->insts[0].opcode == NVMTL_AIR_SEM_CAST_BITCAST);
        CHECK(fn->insts[4].kind == NVMTL_AIR_SEM_INST_CAST &&
              fn->insts[4].opcode == NVMTL_AIR_SEM_CAST_BITCAST);
        CHECK(fn->insts[5].kind == NVMTL_AIR_SEM_INST_LOAD &&
              fn->insts[5].type_id == 4u);
        CHECK(fn->insts[6].kind == NVMTL_AIR_SEM_INST_SELECT);
        CHECK(fn->insts[7].kind == NVMTL_AIR_SEM_INST_LOAD &&
              fn->insts[7].type_id == 1u);
        static char text[NVMTL_AIR_SEM_MAX_SCALABLE_TEXT];
        size_t length = 0;
        CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
        CHECK(strstr(text, "bitcast float 0x3F800000 to i32"));
        CHECK(strstr(text, "bitcast i32 %4 to float"));
        CHECK(strstr(text, "bitcast <4 x i8> zeroinitializer to i32"));
        CHECK(strstr(text, "bitcast i32 %6 to <4 x i8>"));
        CHECK(strstr(text, "bitcast ptr addrspace(2) %1 to ptr addrspace(2)"));
        CHECK(strstr(text, "load <4 x float>, ptr addrspace(2) %8, align 16"));
        CHECK(strstr(text, "select i1 true, ptr addrspace(2) %1, ptr addrspace(2) %2"));
        CHECK(strstr(text, "load i8, ptr addrspace(2) %10, align 1"));
    } else {
        CHECK(mod->has_static_init && mod->func_count == 2u);
        const nvmtl_air_sem_function_t *ctor = &mod->functions[1];
        CHECK(ctor->inst_count == 5u);
        CHECK(ctor->insts[0].kind == NVMTL_AIR_SEM_INST_LOAD);
        CHECK(ctor->insts[1].kind == NVMTL_AIR_SEM_INST_ADD && ctor->insts[1].flags == 0u);
        CHECK(ctor->insts[2].kind == NVMTL_AIR_SEM_INST_MUL && ctor->insts[2].flags == 0u);
        CHECK(ctor->insts[3].kind == NVMTL_AIR_SEM_INST_SUB && ctor->insts[3].flags == 0u);
        CHECK(ctor->insts[4].kind == NVMTL_AIR_SEM_INST_STORE);
        static const uint8_t selectors[] = {0u, 127u, 1u, 128u};
        static const char *const returns[] = {
            "ret <4 x float> <float 0x3F800000, float 0x00000000, float 0x00000000, float 0x3F800000>",
            "ret <4 x float> <float 0x00000000, float 0x3F800000, float 0x00000000, float 0x3F800000>",
            "ret <4 x float> <float 0x3F800000, float 0x00000000, float 0x00000000, float 0x3F800000>",
            "ret <4 x float> <float 0x3F800000, float 0x00000000, float 0x00000000, float 0x3F800000>",
        };
        nvmtl_air_static_spec_t spec = {
            .index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8,
            .byte_size = 1, .value = {0},
        };
        static char text[NVMTL_AIR_SEM_MAX_SCALABLE_TEXT];
        size_t length = 0;
        for (size_t i = 0; i < sizeof selectors; i++) {
            spec.value[0] = selectors[i];
            mod->static_specs = &spec;
            mod->static_spec_count = 1u;
            CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
            CHECK(strstr(text, returns[i]));
        }
    }
    nvmtl_air_sem_release_cfg(mod);
    free(mod);
    return 0;
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("NVMTL_", "DYLD_"))}
    env.update(ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="halt_on_error=1")
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    flags = 1 | 8 | 256 | 2048 | 4096  # FLOAT_VECTOR|VERTEX_VBO|CMP_SELECT_GEP_PHI|STATIC_INIT|SCALABLE_CFG
    vertex_flags = 1 | 8 | 256 | 4096  # Same without STATIC_INIT.
    cases = {
        # (data, flags, expected, block, record, mode)
        "static-arith": (static_arith_fragment(), flags, 0, 0, 0, 1),
        "vertex-bitcast-select-load": (vertex_fixture(), vertex_flags, 0, 0, 0, 0),
        "add-outside-static-init": (vertex_fixture("add-outside-static-init"),
                                    vertex_flags, -21, 12, 2, 2),
        "bitcast-bad-width": (vertex_fixture("bitcast-bad-width"),
                              vertex_flags, -20, 12, 3, 2),
        "bitcast-cross-as": (vertex_fixture("bitcast-cross-as"),
                             vertex_flags, -20, 12, 3, 2),
        "bitcast-aggregate": (vertex_fixture("bitcast-aggregate"),
                              vertex_flags, -20, 12, 3, 2),
        "select-mixed-as": (vertex_fixture("select-mixed-as"),
                            vertex_flags, -20, 12, 5, 2),
        "select-non-pointer": (vertex_fixture("select-non-pointer"),
                               vertex_flags, -20, 12, 5, 2),
        "select-undef-arm": (vertex_fixture("select-undef-arm"),
                             vertex_flags, -20, 12, 20, 2),
        "select-null-arm": (vertex_fixture("select-null-arm"),
                            vertex_flags, -20, 12, 20, 2),
    }
    with tempfile.TemporaryDirectory(prefix="track-g17-") as directory:
        work = Path(directory)
        source, binary = work / "harness.c", work / "harness"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-I", SRC, source,
                        SRC / "nvmtl_air_decode.c", "-o", binary], check=True, env=env)
        for name, (data, case_flags, expected, block, record, mode) in cases.items():
            path = work / (name + ".bc")
            path.write_bytes(data)
            subprocess.run([binary, path, str(case_flags), str(expected),
                            str(block), str(record), str(mode)], check=True, env=env)
    print(f"Track G17: {len(cases)} hand-authored decoder cases passed")


if __name__ == "__main__":
    main()
