#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only Track G18 regression coverage for bounded scalar integer ZEXT in
static init, scalar/<N x half> addrspace(1) loads, and multi-arm PHIs."""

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


def zext_fragment(kind: str = "i8-i32") -> bytes:
    """G12 fragment whose constructor exercises one bounded/unbounded ZEXT."""
    source = inspect.getsource(fragment).replace("def fragment():", "def _fixture():", 1)
    old = (
        "        with bc.block(12):\n"
        "            bc.record(1, 1)\n"
        "            bc.record(20, 19, 3, 1, 0)\n"
        "            bc.record(44, 20 - 1, 1, 1, 0)\n"
        "            bc.record(10)"
    )
    head = (
        "        with bc.block(12):\n"
        "            bc.record(1, 1)\n"
        "            bc.record(20, 19, 3, 1, 0)\n"
    )
    tail = "            bc.record(10)"
    if kind == "i8-i32":
        new = head + (
            "            bc.record(3, 1, 2, 1)\n"
            "            bc.record(3, 1, 3, 0)\n"
            "            bc.record(44, 22 - 1, 1, 1, 0)\n"
            + tail
        )
    elif kind == "i1-i32":
        new = head + (
            "            bc.record(3, 20 - 12, 2, 1)\n"
            "            bc.record(3, 1, 3, 0)\n"
            "            bc.record(44, 22 - 1, 1, 1, 0)\n"
            + tail
        )
    elif kind == "narrow":  # zext i32 -> i8 (narrowing)
        new = head + (
            "            bc.record(3, 20 - 10, 3, 1)\n"
            "            bc.record(44, 20 - 1, 1, 1, 0)\n"
            + tail
        )
    elif kind == "same-width":  # zext i32 -> i32
        new = head + (
            "            bc.record(3, 20 - 10, 2, 1)\n"
            "            bc.record(44, 20 - 1, 1, 1, 0)\n"
            + tail
        )
    elif kind == "vector-source":  # zext <4 x float> -> i32
        new = head + (
            "            bc.record(3, 20 - 16, 2, 1)\n"
            "            bc.record(44, 20 - 1, 1, 1, 0)\n"
            + tail
        )
    elif kind == "vector-dest":  # zext i8 -> <4 x i8>
        new = head + (
            "            bc.record(3, 1, 5, 1)\n"
            "            bc.record(44, 20 - 1, 1, 1, 0)\n"
            + tail
        )
    else:
        raise ValueError(kind)
    if old not in source:
        raise AssertionError("Track G12 fixture constructor changed")
    namespace = {"Bitcode": Bitcode, "Metadata": Metadata}
    exec(source.replace(old, new), namespace)
    return namespace["_fixture"]()


def half_vertex_fixture(mutation: str | None = None) -> bytes:
    """Scalable vertex entry loading <4 x half> and half from addrspace(1)."""
    bc = Bitcode()
    lanes = 8 if mutation == "vec8" else 4
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 9)
            bc.record(7, 32)               # 0: i32
            if mutation == "double":
                bc.record(4)               # 1: double (unsupported TYPE_CODE_DOUBLE)
            else:
                bc.record(10)              # 1: half
            bc.record(12, lanes, 1)        # 2: <lanes x half/double>
            bc.record(8, 2, 1)             # 3: ptr addrspace(1) to <4 x half>
            bc.record(8, 1, 1)             # 4: ptr addrspace(1) to half
            bc.record(3)                   # 5: float
            bc.record(12, 4, 5)            # 6: float4
            bc.record(18, 1, 6)            # 7: packed output struct { float4 }
            bc.record(21, 0, 7, 7, 3, 4)   # 8: output (output, ptr1 vec, ptr1 half)
        bc.record(8, 0, 6, 8, *([0] * 16))  # Value 0: vertex entry.
        with bc.block(11):
            bc.record(1, 0)
            bc.record(4, 0)                # Value 1: i32 0.
            bc.record(4, 2)                # Value 2: i32 1.
            bc.record(4, 4)                # Value 3: i32 2.
        with bc.block(15):
            md = Metadata(bc)
            type_name = md.string("air.arg_type_name")
            name = md.string("air.arg_name")
            zero, one, two = md.value(0, 1), md.value(0, 2), md.value(0, 3)
            a0 = md.node(zero, type_name, md.string("TestOut"), name, md.string("out"))
            a1 = md.node(one, type_name, md.string("half4"), name, md.string("p1"))
            a2 = md.node(two, type_name, md.string("half"), name, md.string("p2"))
            position = md.node(md.string("air.position"), type_name, md.string("float4"))
            md.named("air.vertex", md.node(md.value(8, 0), md.node(position),
                                           md.node(a0, a1, a2)))
        with bc.block(12):
            bc.record(1, 14)
            base = 7  # Value 0 function, 1..3 constants, 4..6 parameters.
            bc.record(43, 0, 2, base - 5, base - 1)          # GEP <4 x half>.
            base += 1
            bc.record(20, base - 7, 2, 4, 0)                 # LOAD <4 x half>.
            base += 1
            bc.record(43, 0, 2, base - 5, base - 1, base - 2)  # GEP half lane.
            base += 1
            bc.record(20, base - 9, 1, 2, 0)                 # LOAD half.
            base += 1
            for block in range(1, 14):
                bc.record(11, block)
            bc.record(10, base - 4)
    bc.strtab("vertex")
    return bytes(bc.data)


def phi_fixture(arms: int = 3, mutation: str | None = None) -> bytes:
    """Multi-block kernel with a 3-arm or 5-arm PHI under SCALABLE_CFG."""
    if arms not in (3, 5):
        raise ValueError(arms)
    bc = Bitcode()
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 5)
            bc.record(2)                 # 0: void
            bc.record(25, 0)             # 1: ptr
            bc.record(7, 32)             # 2: i32
            bc.record(21, 0, 0, 2)       # 3: void (i32)
            bc.record(7, 1)              # 4: i1
        bc.record(8, 0, 6, 3, *([0] * 16))  # Value 0: @kernel.
        with bc.block(11):
            bc.record(1, 2)
            for i in range(5):
                bc.record(4, 2 * i)      # Values 1..5: i32 0..4.
            bc.record(1, 4)
            bc.record(4, 3)              # Value 6: i1 true.
        with bc.block(15):
            md = Metadata(bc)
            fn = md.value(1, 0)
            zero = md.value(2, 1)
            arg = md.node(zero, md.string("air.arg_type_name"), md.string("uint"),
                          md.string("air.arg_name"), md.string("x"))
            md.named("air.kernel", md.node(fn, md.node(), md.node(arg)))
        with bc.block(12):
            bc.record(1, 5 if arms == 3 else 7)
            base = 8  # Values 0..6 module, value 7 parameter 0.
            values: list[int] = []

            def phi_value_and() -> None:
                nonlocal base
                bc.record(2, base - 7, base - 1, 10)  # and i32 %param, 0.
                values.append(base)
                base += 1

            if arms == 3:
                bc.record(11, 1, 2, base - 6)   # block 0: CBR -> 1, 2
                phi_value_and()                  # block 1
                bc.record(11, 3, 4, base - 6)   # block 1: CBR -> 3, 4
                phi_value_and()                  # block 2
                bc.record(11, 4)                 # block 2: BR -> 4
                phi_value_and()                  # block 3
                bc.record(11, 4)                 # block 3: BR -> 4
            else:
                bc.record(11, 1, 2, base - 6)   # block 0: CBR -> 1, 2
                phi_value_and()                  # block 1
                bc.record(11, 3, 6, base - 6)   # block 1: CBR -> 3, 6
                phi_value_and()                  # block 2
                bc.record(11, 4, 6, base - 6)   # block 2: CBR -> 4, 6
                phi_value_and()                  # block 3
                bc.record(11, 5, 6, base - 6)   # block 3: CBR -> 5, 6
                phi_value_and()                  # block 4
                bc.record(11, 6)                 # block 4: BR -> 6
                phi_value_and()                  # block 5
                bc.record(11, 6)                 # block 5: BR -> 6
            phi_ops = [2]
            for i in range(arms):
                phi_ops.extend((2 * (base - values[i]), i + 1))
            if mutation == "even-count":
                phi_ops = phi_ops[:-1]
            elif mutation == "bad-block-arm3":
                phi_ops[-1] = 5
            elif mutation == "too-many-arms":
                phi_ops = [2]
                for i in range(17):
                    phi_ops.extend((2 * ((i % 3) + 1), (i % 3) + 1))
            bc.record(16, *phi_ops)
            bc.record(10)
    bc.strtab("kernel")
    return bytes(bc.data)


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include "nvmtl_air_nir_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int ret_line(const char *text, char *out, size_t cap)
{
    const char *ret = strstr(text, "ret <4 x float>");
    if (!ret) return 0;
    const char *end = strchr(ret, '\n');
    if (!end || (size_t)(end - ret) >= cap) return 0;
    memcpy(out, ret, (size_t)(end - ret));
    out[end - ret] = 0;
    return 1;
}

int main(int argc, char **argv)
{
    CHECK(argc == 8);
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
    const uint32_t arms = (uint32_t)strtoul(argv[7], NULL, 10);
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int rc = nvmtl_air_decode_semantic_ex(data, size, flags, &info, mod, &err);
    if (expected == -1) {
        if (rc >= 0 || err.status != rc)
            fprintf(stderr, "%s: expected generic refusal, got %d status %d\n",
                    argv[1], rc, err.status);
        CHECK(rc < 0 && err.status == rc);
    } else {
        if (rc != expected || (rc && (err.block_id != block || err.record_code != record)))
            fprintf(stderr, "%s: decode %d block %u record %u bit %zu, expected %d/%u/%u\n",
                    argv[1], rc, err.block_id, err.record_code, err.bit_offset,
                    expected, block, record);
        CHECK(rc == expected && err.status == expected);
        if (rc != 0) {
            CHECK(err.block_id == block && err.record_code == record);
        }
    }
    if (rc == 0 && mode == 0) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
        CHECK(mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX);
        CHECK(fn->inst_count == 17u);
        CHECK(fn->insts[0].kind == NVMTL_AIR_SEM_INST_GEP && fn->insts[0].type_id == 3u);
        CHECK(fn->insts[1].kind == NVMTL_AIR_SEM_INST_LOAD && fn->insts[1].type_id == 2u &&
              fn->insts[1].addrspace == 1u);
        CHECK(fn->insts[2].kind == NVMTL_AIR_SEM_INST_GEP && fn->insts[2].type_id == 4u);
        CHECK(fn->insts[3].kind == NVMTL_AIR_SEM_INST_LOAD && fn->insts[3].type_id == 1u &&
              fn->insts[3].addrspace == 1u);
        static char text[NVMTL_AIR_SEM_MAX_SCALABLE_TEXT];
        size_t length = 0;
        CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
        CHECK(strstr(text, "getelementptr <4 x half>, ptr addrspace(1) %"));
        CHECK(strstr(text, "load <4 x half>, ptr addrspace(1) %"));
        CHECK(strstr(text, "getelementptr <4 x half>, ptr addrspace(1) %") != NULL);
        CHECK(strstr(text, "load half, ptr addrspace(1) %"));
        CHECK(strstr(text, "align 8"));
        CHECK(strstr(text, "align 2"));
    } else if (mode == 1) {
        CHECK(mod->func_count == 1u);
        const nvmtl_air_sem_function_t *fn = &mod->functions[0];
        const nvmtl_air_sem_inst_t *phi = NULL;
        for (uint32_t i = 0; i < fn->inst_count; i++)
            if (fn->insts[i].kind == NVMTL_AIR_SEM_INST_PHI) phi = &fn->insts[i];
        CHECK(phi != NULL);
        CHECK(phi->operand_count == arms && phi->opcode == arms);
        CHECK(fn->block_count == (arms == 3u ? 5u : 7u));
        static char text[NVMTL_AIR_SEM_MAX_SCALABLE_TEXT];
        size_t length = 0;
        CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
        if (arms == 3u) {
            CHECK(strstr(text, "%4 = phi i32 [ %1, %bb1 ], [ %2, %bb2 ], [ %3, %bb3 ]"));
        } else {
            CHECK(strstr(text, "%6 = phi i32 [ %1, %bb1 ], [ %2, %bb2 ], [ %3, %bb3 ], "
                               "[ %4, %bb4 ], [ %5, %bb5 ]"));
        }
    } else if (mode == 2 || mode == 3) {
        CHECK(mod->has_static_init && mod->func_count == 2u);
        const nvmtl_air_sem_function_t *ctor = &mod->functions[1];
        CHECK(ctor->inst_count == 4u);
        CHECK(ctor->insts[0].kind == NVMTL_AIR_SEM_INST_LOAD);
        CHECK(ctor->insts[1].kind == NVMTL_AIR_SEM_INST_CAST &&
              ctor->insts[1].opcode == NVMTL_AIR_SEM_CAST_ZEXT);
        CHECK(ctor->insts[2].kind == NVMTL_AIR_SEM_INST_CAST &&
              ctor->insts[2].opcode == NVMTL_AIR_SEM_CAST_TRUNC);
        CHECK(ctor->insts[3].kind == NVMTL_AIR_SEM_INST_STORE);
        static char text[NVMTL_AIR_SEM_MAX_SCALABLE_TEXT];
        size_t length = 0;
        CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
        if (mode == 2) {
            CHECK(strstr(text, "zext i8 %") && strstr(text, " to i32"));
        } else {
            CHECK(strstr(text, "zext i1 true to i32"));
        }
        nvmtl_air_static_spec_t spec = {
            .index = 0, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8,
            .byte_size = 1, .value = {0},
        };
        char returns[3][256] = {{0}};
        for (unsigned selector = 1; selector <= 3; selector++) {
            spec.value[0] = (uint8_t)selector;
            mod->static_specs = &spec;
            mod->static_spec_count = 1u;
            CHECK(nvmtl_air_decode_to_text(mod, text, sizeof text, &length, &err) == 0);
            CHECK(!strstr(text, "zext "));
            CHECK(ret_line(text, returns[selector - 1], sizeof returns[0]));
        }
        if (mode == 2) {
            CHECK(strcmp(returns[0], returns[1]) && strcmp(returns[1], returns[2]) &&
                  strcmp(returns[2], returns[0]));
            CHECK(strcmp(returns[0], "ret <4 x float> <float 0x00000000, "
                         "float 0x3F800000, float 0x00000000, float 0x3F800000>") == 0);
            CHECK(strcmp(returns[1], "ret <4 x float> <float 0x00000000, "
                         "float 0x00000000, float 0x3F800000, float 0x3F800000>") == 0);
            CHECK(strcmp(returns[2], "ret <4 x float> <float 0x3F800000, "
                         "float 0x00000000, float 0x00000000, float 0x3F800000>") == 0);
        } else {
            CHECK(strcmp(returns[0], returns[1]) == 0 &&
                  strcmp(returns[1], returns[2]) == 0);
            CHECK(strcmp(returns[0], "ret <4 x float> <float 0x00000000, "
                         "float 0x3F800000, float 0x00000000, float 0x3F800000>") == 0);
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
    static_flags = 1 | 8 | 256 | 2048 | 4096  # FLOAT_VECTOR|VERTEX_VBO|CMP_SELECT_GEP_PHI|STATIC_INIT|SCALABLE_CFG
    vertex_flags = 1 | 8 | 256 | 4096  # Same without STATIC_INIT.
    no_scalable_vertex = 1 | 8 | 256
    phi_flags = 1 | 256 | 4096  # FLOAT_VECTOR|CMP_SELECT_GEP_PHI|SCALABLE_CFG
    cases = {
        # (data, flags, expected, block, record, mode, arms)
        "zext-i8-i32": (zext_fragment("i8-i32"), static_flags, 0, 0, 0, 2, 0),
        "zext-i1-i32": (zext_fragment("i1-i32"), static_flags, 0, 0, 0, 3, 0),
        "zext-narrow": (zext_fragment("narrow"), static_flags, -20, 12, 3, 4, 0),
        "zext-same-width": (zext_fragment("same-width"), static_flags, -20, 12, 3, 4, 0),
        "zext-vector-source": (zext_fragment("vector-source"), static_flags, -20, 12, 3, 4, 0),
        "zext-vector-dest": (zext_fragment("vector-dest"), static_flags, -20, 12, 3, 4, 0),
        "zext-no-scalable": (zext_fragment("i8-i32"), static_flags & ~4096, -22, 12, 1, 4, 0),
        "zext-no-static-init": (zext_fragment("i8-i32"), static_flags & ~2048, -20, 12, 3, 4, 0),
        "half-vertex": (half_vertex_fixture(), vertex_flags, 0, 0, 0, 0, 0),
        "half-vertex-no-scalable": (half_vertex_fixture(), no_scalable_vertex, -20, 12, 20, 4, 0),
        "half-vertex-vec8": (half_vertex_fixture("vec8"), vertex_flags, -21, 17, 12, 4, 0),
        "half-vertex-double": (half_vertex_fixture("double"), vertex_flags, -21, 17, 4, 4, 0),
        "phi-3-arm": (phi_fixture(3), phi_flags, 0, 0, 0, 1, 3),
        "phi-5-arm": (phi_fixture(5), phi_flags, 0, 0, 0, 1, 5),
        "phi-3-arm-non-scalable": (phi_fixture(3), phi_flags & ~4096, -9, 12, 16, 4, 3),
        "phi-even-count": (phi_fixture(3, "even-count"), phi_flags, -9, 12, 16, 4, 3),
        "phi-too-many-arms": (phi_fixture(3, "too-many-arms"), phi_flags, -22, 12, 16, 4, 3),
        "phi-bad-block-arm3": (phi_fixture(3, "bad-block-arm3"), phi_flags, -20, 12, 16, 4, 3),
    }
    with tempfile.TemporaryDirectory(prefix="track-g18-") as directory:
        work = Path(directory)
        source, binary = work / "harness.c", work / "harness"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-I", SRC, source,
                        SRC / "nvmtl_air_decode.c", "-o", binary], check=True, env=env)
        for name, (data, flags, expected, block, record, mode, arms) in cases.items():
            path = work / (name + ".bc")
            path.write_bytes(data)
            result = subprocess.run(
                [binary, path, str(flags), str(expected), str(block), str(record),
                 str(mode), str(arms)],
                env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if result.returncode:
                print(f"case {name} failed (rc={result.returncode}):\n{result.stdout}")
                raise SystemExit(1)
    print(f"Track G18: {len(cases)} hand-authored decoder cases passed")


if __name__ == "__main__":
    main()
