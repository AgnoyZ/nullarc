#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only regression coverage for Track G14 static-init CFG admission."""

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


def multiblock_fragment(*, cycle: bool = False) -> bytes:
    """Extend the hand-authored Track G12 fixture with a static-init CFG."""

    source = inspect.getsource(fragment).replace("def fragment():", "def _fixture():", 1)
    old = (
        "            bc.record(1, 1)\n"
        "            bc.record(20, 19, 3, 1, 0)\n"
        "            bc.record(44, 20 - 1, 1, 1, 0)\n"
        "            bc.record(10)"
    )
    second = 1 if cycle else 2
    replacement = (
        "            bc.record(1, 3)\n"
        "            bc.record(20, 19, 3, 1, 0)\n"
        "            bc.record(44, 20 - 1, 1, 1, 0)\n"
        "            bc.record(11, 1)\n"
        f"            bc.record(11, {second})\n"
        "            bc.record(10)"
    )
    if old not in source:
        raise AssertionError("Track G12 fixture constructor changed")
    namespace = {"Bitcode": Bitcode, "Metadata": Metadata}
    exec(source.replace(old, replacement), namespace)
    return namespace["_fixture"]()


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 5);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file);
    uint8_t data[256 * 1024];
    const size_t size = fread(data, 1, sizeof data, file);
    CHECK(feof(file) && fclose(file) == 0);
    const int expected = atoi(argv[2]);
    const unsigned flags = (unsigned)strtoul(argv[3], NULL, 10);
    const unsigned expected_blocks = (unsigned)strtoul(argv[4], NULL, 10);
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t error = {0};
    const int rc = nvmtl_air_fragment_static_init_decode_ex(data, size, flags, &info, mod, &error);
    if (rc != expected)
        fprintf(stderr, "decode %d expected %d, block %u record %u bit %zu\n",
                rc, expected, error.block_id, error.record_code, error.bit_offset);
    CHECK(rc == expected && error.status == expected);
    if (rc == 0) {
        CHECK(mod->func_count == 2);
        CHECK(mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT);
        CHECK(mod->functions[1].block_count == expected_blocks);
        CHECK(mod->cfg_storage != NULL);
        CHECK(mod->static_ctor_global < mod->global_count);
    } else {
        CHECK(mod->cfg_storage == NULL);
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
    env["UBSAN_OPTIONS"] = "halt_on_error=1"
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    flags = 4096 | 2048
    cases = {
        "fragment": (fragment(), 0, 1),
        "multiblock": (multiblock_fragment(), 0, 3),
        "cyclic": (multiblock_fragment(cycle=True), -21, 0),
        "truncated": (multiblock_fragment()[:-1], -16, 0),
        "missing-required": (fragment()[:-8], -16, 0),
    }
    with tempfile.TemporaryDirectory(prefix="track-g14-") as directory:
        work = Path(directory)
        source, binary = work / "harness.c", work / "harness"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-I", SRC, source,
                        SRC / "nvmtl_air_decode.c", "-o", binary], check=True, env=env)
        for name, (data, expected, blocks) in cases.items():
            path = work / (name + ".bc")
            path.write_bytes(data)
            subprocess.run([binary, path, str(expected), str(flags), str(blocks)], check=True, env=env)
    print(f"Track G14: {len(cases)} hand-authored static-init CFG cases passed")


if __name__ == "__main__":
    main()
