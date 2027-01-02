#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only Track G19 regression coverage for scalable constant tables,
constant-vector SHUFFLEVECTOR operands, and multi-block INSERTVAL."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from test_track_g12_quartzcore_ubershader import Bitcode, Metadata

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src/nmplugin"

FLOAT_VECTOR = 1
VERTEX_VBO = 8
CMP_SELECT_GEP_PHI = 256
STATIC_INIT = 2048
SCALABLE_CFG = 4096
KERNEL_FLAGS = FLOAT_VECTOR | SCALABLE_CFG
VERTEX_FLAGS = FLOAT_VECTOR | VERTEX_VBO | CMP_SELECT_GEP_PHI | SCALABLE_CFG
LEGACY_VERTEX_FLAGS = FLOAT_VECTOR | VERTEX_VBO | CMP_SELECT_GEP_PHI


def many_const_kernel(nconst: int) -> bytes:
    """Minimal @kernel whose module constant table holds nconst i32 zeros."""
    bc = Bitcode()
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 5)
            bc.record(2)            # 0: void.
            bc.record(25, 0)        # 1: ptr.
            bc.record(7, 32)        # 2: i32.
            bc.record(21, 0, 2, 2)  # 3: i32 (i32).
            bc.record(7, 8)         # 4: i8.
        bc.record(8, 0, 6, 3, *([0] * 16))  # Value 0: @kernel.
        with bc.block(11):
            bc.record(1, 2)
            for _ in range(nconst):
                bc.record(4, 0)     # i32 0.
        with bc.block(15):
            md = Metadata(bc)
            fn = md.value(1, 0)
            zero = md.value(2, 1)
            arg = md.node(zero, md.string("air.arg_type_name"), md.string("uint"),
                          md.string("air.arg_name"), md.string("x"))
            md.named("air.kernel", md.node(fn, md.node(), md.node(arg)))
        with bc.block(12):
            bc.record(1, 1)
            # Module values are 0 (function) plus nconst constants; the
            # single parameter is nconst+1; return the first i32 zero.
            bc.record(10, (1 + nconst + 1) - 1)
    bc.strtab("kernel")
    return bytes(bc.data)


def shuffle_vertex(mutation: str | None = None) -> bytes:
    """Scalable vertex SHUFFLEVECTOR using <4 x float> constant operands."""
    bc = Bitcode()
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 9)
            bc.record(25, 0)              # 0: ptr.
            bc.record(7, 32)              # 1: i32.
            bc.record(3)                  # 2: float.
            bc.record(12, 4, 2)           # 3: float4.
            bc.record(12, 2, 1)           # 4: int2.
            bc.record(18, 1, 2)           # 5: nested struct candidate.
            shape = ([3, 2, 1, 4] * 5)[:13]
            bc.record(18, 1, *shape)      # 6: packed 13-field vertex output.
            bc.record(21, 0, 6, 6)        # 7: output (output).
            bc.record(12, 4, 1)           # 8: <4 x i32>.
        bc.record(8, 0, 6, 7, *([0] * 16))  # Value 0: vertex entry.
        with bc.block(11):
            bc.record(1, 1)
            bc.record(4, 0)               # Value 1: i32 0.
            bc.record(1, 2)
            bc.record(6, 0x3F800000)      # Value 2: float 1.0.
            bc.record(6, 0)               # Value 3: float 0.0.
            bc.record(3)                  # Value 4: float undef.
            bc.record(1, 3)
            bc.record(7, 2, 3, 4, 3)      # Value 5: non-exec <4 x float>.
            bc.record(1, 8)
            mask = [0, 1, 7, 8] if mutation == "mask-range" else [0, 1, 6, 7]
            bc.record(22, *mask)          # Value 6: <4 x i32> mask.
            bc.record(1, 3)
            bc.record(22, 0x3F800000, 0x40000000, 0x40400000, 0x40800000)
                                          # Value 7: exec <4 x float>.
        with bc.block(15):
            md = Metadata(bc)
            name = md.string("air.arg_name")
            type_name = md.string("air.arg_type_name")
            arg = md.node(md.value(1, 1), type_name, md.string("TestOut"),
                          name, md.string("out"))
            position = md.node(md.string("air.position"), type_name,
                               md.string("float4"))
            md.named("air.vertex", md.node(md.value(0, 0), md.node(position),
                                           md.node(arg)))
        with bc.block(12):
            bc.record(1, 14)
            with bc.block(11):
                bc.record(1, 6)
                bc.record(3)  # Local value 9: packed output undef.
            if mutation == "op1-scalar":
                bc.record(8, 10 - 7, 10 - 2, 10 - 6)
            elif mutation == "op1-mask-type":
                bc.record(8, 10 - 7, 10 - 6, 10 - 6)
            elif mutation == "op0-non-exec":
                bc.record(8, 10 - 5, 10 - 7, 10 - 6)
            else:
                bc.record(8, 10 - 7, 10 - 5, 10 - 6)
            for block in range(1, 14):
                bc.record(11, block)
            bc.record(10, 11 - 8)
    bc.strtab("vertex")
    return bytes(bc.data)


def insert_vertex(mutation: str | None = None) -> bytes:
    """Scalable multi-block vertex inserting fields into a 13-field output."""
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
            shape = ([3, 2, 1, 4] * 5)[:13]
            bc.record(18, 1, *shape)      # 6: packed 13-field vertex output.
            bc.record(21, 0, 6, 6)        # 7: output (output).
        bc.record(8, 0, 6, 7, *([0] * 16))  # Value 0: vertex entry.
        with bc.block(11):
            bc.record(1, 1)
            bc.record(4, 0)               # Value 1: i32 0.
            bc.record(1, 3)
            bc.record(22, 0x3F800000, 0x40000000, 0x40400000, 0x40800000)
                                          # Value 2: float4.
            bc.record(1, 2)
            bc.record(6, 0x3F800000)      # Value 3: float 1.0.
            bc.record(1, 4)
            bc.record(22, 1, 2)           # Value 4: int2.
            bc.record(1, 1)
            bc.record(4, 2)               # Value 5: i32 1 (sign-rotated).
        with bc.block(15):
            md = Metadata(bc)
            name = md.string("air.arg_name")
            type_name = md.string("air.arg_type_name")
            arg = md.node(md.value(1, 1), type_name, md.string("TestOut"),
                          name, md.string("out"))
            position = md.node(md.string("air.position"), type_name,
                               md.string("float4"))
            md.named("air.vertex", md.node(md.value(0, 0), md.node(position),
                                           md.node(arg)))
        with bc.block(12):
            bc.record(1, 14)
            with bc.block(11):
                bc.record(1, 6)
                bc.record(3)  # Local value 7: packed output undef.
            if mutation == "oob":
                bc.record(27, 8 - 7, 8 - 2, 13)
            elif mutation == "type-mismatch":
                bc.record(27, 8 - 7, 8 - 3, 0)
            else:
                bc.record(27, 8 - 7, 8 - 2, 0)
            bc.record(27, 9 - 8, 9 - 3, 1)
            bc.record(11, 1)
            bc.record(27, 10 - 9, 10 - 5, 2)
            bc.record(11, 2)
            for block in range(3, 14):
                bc.record(11, block)
            bc.record(10, 11 - 6)
    bc.strtab("vertex")
    return bytes(bc.data)


def nonscalable_multiblock_insert_vertex() -> bytes:
    """Legacy multi-block vertex whose module-level UNDEF two-field struct
    reaches INST_INSERTVAL so the non-scalable block-count refusal is tested."""
    bc = Bitcode()
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 7)
            bc.record(25, 0)              # 0: ptr.
            bc.record(7, 32)              # 1: i32.
            bc.record(3)                  # 2: float.
            bc.record(12, 4, 2)           # 3: float4.
            bc.record(12, 2, 1)           # 4: int2.
            bc.record(18, 0, 3, 3)        # 5: unpacked {float4, float4}.
            bc.record(21, 0, 5, 5)        # 6: output (output).
        bc.record(8, 0, 6, 6, *([0] * 16))  # Value 0: vertex entry.
        with bc.block(11):
            bc.record(1, 1)
            bc.record(4, 0)               # Value 1: i32 0.
            bc.record(1, 5)
            bc.record(3)                  # Value 2: struct2vec4f32 undef.
            bc.record(1, 3)
            bc.record(22, 0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000)
                                          # Value 3: float4.
        with bc.block(15):
            md = Metadata(bc)
            name = md.string("air.arg_name")
            type_name = md.string("air.arg_type_name")
            arg = md.node(md.value(1, 1), type_name, md.string("TestOut"),
                          name, md.string("out"))
            position = md.node(md.string("air.position"), type_name,
                               md.string("float4"))
            md.named("air.vertex", md.node(md.value(0, 0), md.node(position),
                                           md.node(arg)))
        with bc.block(12):
            bc.record(1, 14)
            # Module value_count is 4; parameter 0 is value 4.
            bc.record(27, 5 - 2, 5 - 3, 0)
            for block in range(1, 14):
                bc.record(11, block)
            bc.record(10, 1)
    bc.strtab("vertex")
    return bytes(bc.data)


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 7);
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    const long length = ftell(f);
    CHECK(length > 0 && length < (1 << 20));
    CHECK(fseek(f, 0, SEEK_SET) == 0);
    uint8_t *data = malloc((size_t)length);
    CHECK(data);
    CHECK(fread(data, 1, (size_t)length, f) == (size_t)length);
    CHECK(fclose(f) == 0);
    const uint32_t flags = (uint32_t)strtoul(argv[2], NULL, 10);
    const int expected = atoi(argv[3]);
    const uint32_t block = (uint32_t)atoi(argv[4]);
    const uint32_t record = (uint32_t)atoi(argv[5]);
    const char *mode = argv[6];
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int rc = nvmtl_air_decode_semantic_ex(data, (size_t)length, flags,
                                                &info, mod, &err);
    CHECK(rc == expected && err.status == expected);
    if (rc != 0) {
        CHECK(err.block_id == block && err.record_code == record);
        nvmtl_air_sem_release_cfg(mod);
        free(mod);
        free(data);
        return 0;
    }
    CHECK(strcmp(mode, "error") != 0);
    if (strncmp(mode, "count:", 6) == 0) {
        CHECK(mod->const_count == (uint32_t)atoi(mode + 6));
    }
    char *text = malloc(256u * 1024u);
    CHECK(text);
    size_t text_len = 0;
    err = (nvmtl_air_decode_error_t){0};
    CHECK(nvmtl_air_decode_to_text(mod, text, 256u * 1024u, &text_len, &err) == 0);
    CHECK(err.status == 0 && text_len > 0u && text_len < 256u * 1024u);
    text[text_len] = 0;
    if (strncmp(mode, "count:", 6) == 0) {
        CHECK(mod->const_count == (uint32_t)atoi(mode + 6));
        CHECK(strstr(text, "define i32 @kernel(i32 %0)") != NULL);
        CHECK(strstr(text, "ret i32 0") != NULL);
    } else if (strcmp(mode, "shuffle") == 0) {
        CHECK(mod->const_count == 8u);
        CHECK(mod->constants[4].kind == NVMTL_AIR_SEM_CONST_VECTOR);
        CHECK(mod->constants[4].executable == 0u);
        CHECK(mod->functions[0].inst_count == 14u);
        CHECK(mod->functions[0].insts[0].kind == NVMTL_AIR_SEM_INST_SHUFFLEVECTOR);
        CHECK(mod->functions[0].insts[0].type_id == 3u);
        CHECK(strstr(text, "shufflevector <4 x float> <float 0x3F800000, "
                     "float 0x40000000, float 0x40400000, float 0x40800000>, "
                     "<4 x float> <float 0x3F800000, float 0x00000000, "
                     "float 0x00000000, float 0x00000000>, <4 x i32> "
                     "<i32 0, i32 1, i32 6, i32 7>") != NULL);
    } else if (strcmp(mode, "shuffle-op0") == 0) {
        CHECK(mod->const_count == 8u);
        CHECK(mod->constants[4].kind == NVMTL_AIR_SEM_CONST_VECTOR);
        CHECK(mod->constants[4].executable == 0u);
        CHECK(strstr(text, "shufflevector <4 x float> <float 0x3F800000, "
                     "float 0x00000000, float 0x00000000, float 0x00000000>, "
                     "<4 x float> <float 0x3F800000, float 0x40000000, "
                     "float 0x40400000, float 0x40800000>, <4 x i32> "
                     "<i32 0, i32 1, i32 6, i32 7>") != NULL);
    } else if (strcmp(mode, "insert") == 0) {
        CHECK(mod->func_count == 1u);
        const nvmtl_air_sem_function_t *fn = &mod->functions[0];
        CHECK(fn->block_count == 14u);
        CHECK(fn->inst_count == 16u);
        CHECK(fn->ret_type < mod->type_count);
        CHECK(mod->types[fn->ret_type].kind == NVMTL_AIR_SEM_TYPE_STRUCT);
        CHECK(mod->types[fn->ret_type].is_packed == 1u);
        CHECK(mod->types[fn->ret_type].is_named == 0u);
        CHECK(mod->types[fn->ret_type].field_count == 13u);
        uint32_t inserts = 0u;
        for (uint32_t i = 0u; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = (i < NVMTL_AIR_SEM_MAX_INSTRS)
                ? &fn->insts[i] : NULL;
            CHECK(in != NULL);
            if (in->kind == NVMTL_AIR_SEM_INST_INSERTVALUE) inserts++;
        }
        CHECK(inserts == 3u);
        CHECK(strstr(text, "%1 = insertvalue <{ <4 x float>, float, i32, "
                     "<2 x i32>, <4 x float>, float, i32, <2 x i32>, "
                     "<4 x float>, float, i32, <2 x i32>, <4 x float> }> undef, "
                     "<4 x float> <float 0x3F800000, float 0x40000000, "
                     "float 0x40400000, float 0x40800000>, i32 0") != NULL);
        CHECK(strstr(text, "%2 = insertvalue <{ <4 x float>, float, i32, "
                     "<2 x i32>, <4 x float>, float, i32, <2 x i32>, "
                     "<4 x float>, float, i32, <2 x i32>, <4 x float> }> %1, "
                     "float 0x3F800000, i32 1") != NULL);
        CHECK(strstr(text, "%3 = insertvalue <{ <4 x float>, float, i32, "
                     "<2 x i32>, <4 x float>, float, i32, <2 x i32>, "
                     "<4 x float>, float, i32, <2 x i32>, <4 x float> }> %2, "
                     "i32 ") != NULL);
        CHECK(strstr(text, "br label %bb1") != NULL);
        CHECK(strstr(text, "br label %bb2") != NULL);
    } else {
        CHECK(0);
    }
    free(text);
    nvmtl_air_sem_release_cfg(mod);
    free(mod);
    free(data);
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
    cases = {
        # Positive scalable constant-table coverage (inline 256 crossing,
        # value-table overflow at 700, and the exact 2048 ceiling).
        "const-300": (many_const_kernel(300), KERNEL_FLAGS, 0, 0, 0, "count:300"),
        "const-700": (many_const_kernel(700), KERNEL_FLAGS, 0, 0, 0, "count:700"),
        "const-2048": (many_const_kernel(2048), KERNEL_FLAGS, 0, 0, 0, "count:2048"),
        "const-300-non-scalable": (many_const_kernel(300), FLOAT_VECTOR, -22, 11, 4, "error"),
        "const-2049-scalable": (many_const_kernel(2049), KERNEL_FLAGS, -22, 11, 4, "error"),
        # Constant-vector SHUFFLEVECTOR operands.
        "shuffle": (shuffle_vertex(), VERTEX_FLAGS, 0, 0, 0, "shuffle"),
        "shuffle-op0-non-exec": (shuffle_vertex("op0-non-exec"), VERTEX_FLAGS, 0, 0, 0, "shuffle-op0"),
        "shuffle-mask-range": (shuffle_vertex("mask-range"), VERTEX_FLAGS, -20, 12, 8, "error"),
        "shuffle-op1-scalar": (shuffle_vertex("op1-scalar"), VERTEX_FLAGS, -20, 12, 8, "error"),
        "shuffle-op1-mask-type": (shuffle_vertex("op1-mask-type"), VERTEX_FLAGS, -20, 12, 8, "error"),
        # Multi-block INST_INSERTVAL.
        "insert-multiblock": (insert_vertex(), VERTEX_FLAGS, 0, 0, 0, "insert"),
        "insert-non-scalable-multiblock": (nonscalable_multiblock_insert_vertex(),
                                           LEGACY_VERTEX_FLAGS, -21, 12, 27, "error"),
        "insert-oob": (insert_vertex("oob"), VERTEX_FLAGS, -20, 12, 27, "error"),
        "insert-type-mismatch": (insert_vertex("type-mismatch"), VERTEX_FLAGS, -20, 12, 27, "error"),
    }
    with tempfile.TemporaryDirectory(prefix="track-g19-") as directory:
        work = Path(directory)
        source, binary = work / "harness.c", work / "harness"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-I", SRC, source,
                        SRC / "nvmtl_air_decode.c", "-o", binary], check=True, env=env)
        for name, (data, flags, expected, block, record, mode) in cases.items():
            path = work / (name + ".bc")
            path.write_bytes(data)
            result = subprocess.run([binary, path, str(flags), str(expected),
                                     str(block), str(record), mode],
                                    env=env, text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT)
            if result.returncode:
                print(f"case {name} failed (rc={result.returncode}):\n{result.stdout}")
                raise SystemExit(1)
    print(f"Track G19: {len(cases)} hand-authored decoder cases passed")


if __name__ == "__main__":
    main()
