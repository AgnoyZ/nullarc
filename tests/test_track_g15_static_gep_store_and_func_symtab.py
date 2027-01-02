#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only Track G15 regression coverage for local VALUE_SYMTAB admission."""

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


def fragment_with_local_symtab(*, oversized: bool = False) -> bytes:
    """Add a bounded function-local VALUE_SYMTAB to the static constructor."""
    source = inspect.getsource(fragment)
    needle = "            bc.record(10)\n    bc.strtab(names)"
    value_name = "x" * 64 if oversized else "ctor"
    replacement = (
        "            with bc.block(14):\n"
        f"                bc.record(1, 0, *b'{value_name}')\n"
        "                bc.record(2, 0, *b'entry')\n"
        "            bc.record(10)\n"
        "    bc.strtab(names)"
    )
    if needle not in source:
        raise AssertionError("Track G12 fixture constructor changed")
    # The final occurrence is the static-init function body.
    prefix, suffix = source.rsplit(needle, 1)
    namespace = {"Bitcode": Bitcode, "Metadata": Metadata}
    exec(prefix + replacement + suffix, namespace)
    return namespace["fragment"]()


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 4);
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    uint8_t data[256 * 1024];
    size_t size = fread(data, 1, sizeof data, f);
    CHECK(feof(f) && fclose(f) == 0);
    const int expected = atoi(argv[2]);
    const uint32_t flags = (uint32_t)strtoul(argv[3], NULL, 10);
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    int rc = nvmtl_air_fragment_static_init_decode_ex(data, size, flags, &info, mod, &err);
    if (rc != expected)
        fprintf(stderr, "decode %d expected %d block %u record %u bit %zu\n",
                rc, expected, err.block_id, err.record_code, err.bit_offset);
    CHECK(rc == expected && err.status == expected);
    if (rc == 0) CHECK(mod->func_count == 2u && mod->functions[0].block_count == 71u);
    nvmtl_air_sem_release_cfg(mod);
    free(mod);
    return 0;
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    args = parser.parse_args()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NVMTL_", "DYLD_"))}
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    env["UBSAN_OPTIONS"] = "halt_on_error=1"
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    flags = 4096 | 2048 | 8192
    with tempfile.TemporaryDirectory(prefix="track-g15-") as directory:
        work = Path(directory)
        source, binary = work / "harness.c", work / "harness"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1",
                        "-g", "-Wall", "-Wextra", "-Werror", *sanitizer,
                        "-I", SRC, source, SRC / "nvmtl_air_decode.c", "-o", binary],
                       check=True, env=env)
        path = work / "local-symtab.bc"
        path.write_bytes(fragment_with_local_symtab())
        subprocess.run([binary, path, "0", str(flags)], check=True, env=env)
        malformed = work / "local-symtab-oversized.bc"
        malformed.write_bytes(fragment_with_local_symtab(oversized=True))
        subprocess.run([binary, malformed, "-13", str(flags)], check=True, env=env)
    print("Track G15: local VALUE_SYMTAB positive and malformed cases passed")


if __name__ == "__main__":
    main()
