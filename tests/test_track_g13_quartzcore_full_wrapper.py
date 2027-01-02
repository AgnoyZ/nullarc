#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only regression for strict AIR function-local constant GEPs."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from test_track_g12_quartzcore_ubershader import Bitcode, Metadata, SRC


def constant_gep(record, *, malformed=False, index=1, non_addrspace=False, mismatched=False):
    bc = Bitcode()
    with bc.block(8):
        bc.record(1, 2)
        bc.string(2, "air64-apple-macosx15.0.0")
        with bc.block(17):
            bc.record(1, 7)
            bc.record(2)           # 0: void.
            bc.record(25, 0)       # 1: ptr.
            bc.record(7, 32)       # 2: i32.
            bc.record(11, 2, 2)    # 3: [2 x i32].
            bc.record(8, 3, 2)     # 4: [2 x i32] addrspace(2)*.
            bc.record(8, 2, 2)     # 5: i32 addrspace(2)*.
            bc.record(21, 0, 2, 2) # 6: i32 (i32).
        # A valid base is an initialized constant-address-space global. The
        # negative address-space case keeps the same shape with addrspace(0).
        global_flags = 3 if non_addrspace else 11
        bc.record(7, 0, 5, 3, global_flags, 3, 3, 0, 0)  # Value 0: @table.
        bc.record(8, 5, 6, 6, *([0] * 16))      # Value 1: @kernel.
        with bc.block(11):
            bc.record(1, 3)
            bc.record(22, 42, 99)  # Value 2: table initializer.
            bc.record(1, 2)
            bc.record(2)          # Value 3: first index.
        with bc.block(15):
            md = Metadata(bc)
            argument = md.node(md.value(2, 3), md.string("air.arg_type_name"), md.string("uint"),
                               md.string("air.arg_name"), md.string("value"))
            md.named("air.kernel", md.node(md.value(1, 1), md.node(), md.node(argument)))
        with bc.block(12):
            bc.record(1, 70)
            with bc.block(11):
                bc.record(1, 2)
                bc.record(4, 2 * index)  # Value 5: element index (after argument 4).
                # Select the expected i32 pointer, or the array pointer to
                # exercise the mismatched final pointee validation.
                bc.record(1, 4 if mismatched else 5)
                operands = [3, 4, 0, 2, 3, 2, 5]
                if malformed:
                    operands.pop()
                bc.record(record, *operands)  # Value 6: address of a table element.
            for block in range(1, 70):
                bc.record(11, block)
            bc.record(10, 4)
    bc.strtab("tablekernel")
    return bytes(bc.data)


HARNESS = r'''
#include "nvmtl_air_decode.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 5);
    uint8_t data[4096];
    FILE *file = fopen(argv[1], "rb");
    CHECK(file);
    const size_t size = fread(data, 1, sizeof data, file);
    CHECK(feof(file) && fclose(file) == 0);
    const unsigned record = (unsigned)strtoul(argv[2], NULL, 10);
    const int expected = atoi(argv[3]);
    const unsigned flags = (unsigned)strtoul(argv[4], NULL, 10);
    nvmtl_air_sem_module_t *mod = calloc(1, sizeof *mod);
    CHECK(mod);
    nvmtl_air_decode_info_t info = {0};
    nvmtl_air_decode_error_t err = {0};
    const int rc = nvmtl_air_decode_semantic_ex(data, size, flags, &info, mod, &err);
    if (rc != expected)
        fprintf(stderr, "%s: decode %d expected %d, block %u record %u bit %zu\n",
                argv[1], rc, expected, err.block_id, err.record_code, err.bit_offset);
    CHECK(rc == expected && err.status == expected);
    if (rc == 0) {
        CHECK(mod->func_count == 1 && mod->functions[0].block_count == 70);
        const nvmtl_air_sem_const_t *gep = &mod->constants[mod->const_count - 1];
        CHECK(gep->kind == NVMTL_AIR_SEM_CONST_GEP && gep->record_code == record);
        CHECK(!gep->executable && gep->gep_base_value_id == 0);
        CHECK(gep->gep_pointee_type_id == 2 && gep->gep_offset == 4 && gep->gep_offset_align == 4);
    } else {
        CHECK(err.block_id == 11 && err.record_code == record && err.bit_offset > 0);
        CHECK(!mod->cfg_storage);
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
    sanitizer = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.asan else []
    scalable = 4096
    const_gep = 8192
    flags = 1 | scalable | const_gep
    cases = 0
    with tempfile.TemporaryDirectory(prefix="track-g13-") as directory:
        work = Path(directory)
        source, binary = work / "gep.c", work / "gep"
        source.write_text(HARNESS, encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", *sanitizer, "-I", SRC, source,
                        SRC / "nvmtl_air_decode.c", "-o", binary], check=True, env=env)
        for record in (12, 20):
            for name, fixture, expected, mode in (
                ("valid", constant_gep(record), 0, flags),
                ("legacy", constant_gep(record), -21, flags & ~const_gep),
                ("malformed", constant_gep(record, malformed=True), -9, flags),
                ("out-of-bounds", constant_gep(record, index=2), -21, flags),
                ("non-addrspace-2", constant_gep(record, non_addrspace=True), -20, flags),
                ("mismatched-pointee", constant_gep(record, mismatched=True), -21, flags),
            ):
                path = work / f"{record}-{name}.bc"
                path.write_bytes(fixture)
                subprocess.run([binary, path, str(record), str(expected), str(mode)], check=True, env=env)
                cases += 1
    print(f"Track G13: {cases} hand-authored constant GEP decoder cases passed")


if __name__ == "__main__":
    main()
