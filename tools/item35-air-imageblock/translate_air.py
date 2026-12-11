#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Translate one Apple AIR module through a libnvmtl_translate.dylib.

Usage: translate_air.py <libnvmtl_translate.dylib> <module.ll> <stage> <out.spv>

The module is untrusted input data: this only calls the translator's C ABI and
writes the returned SPIR-V. Stage names are the ones the wrapper accepts
("kernel", "vertex", "fragment").
"""
import ctypes as c
import hashlib
import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 5:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    libpath, shader, stage, outpath = sys.argv[1:5]
    lib = c.CDLL(libpath)
    u8p = c.POINTER(c.c_uint8)
    lib.nvmtl_translate_set_caps.argtypes = [c.c_uint32]
    lib.nvmtl_translate_set_caps(3)
    lib.nvmtl_translate_free.argtypes = [u8p, c.c_size_t]
    lib.nvmtl_translate.argtypes = [
        c.c_char_p,
        c.c_char_p,
        c.POINTER(u8p),
        c.POINTER(c.c_size_t),
        c.c_char_p,
        c.c_size_t,
    ]
    out = u8p()
    size = c.c_size_t()
    err = c.create_string_buffer(4096)
    rc = lib.nvmtl_translate(
        Path(shader).read_bytes(), stage.encode(), c.byref(out), c.byref(size), err, len(err)
    )
    if rc != 0:
        print(f"translate failed rc={rc}: {err.value.decode(errors='replace')}", file=sys.stderr)
        return 1
    data = c.string_at(out, size.value)
    lib.nvmtl_translate_free(out, size.value)
    Path(outpath).write_bytes(data)
    print(f"wrote {len(data)} bytes sha256={hashlib.sha256(data).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
