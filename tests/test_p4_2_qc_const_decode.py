#!/usr/bin/env python3
"""P4-2 Track B: Synthetic packed-struct CONST_NULL fragment decode/gateway/compile tests."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def run(cmd, env=None):
    return subprocess.run(
        cmd, cwd=ROOT, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env
    )


def main():
    cc = os.environ.get("CC", "cc")
    srcs = [
        "tests/test_p4_2_qc_const_decode.c",
        "src/nmplugin/nvmtl_air_decode.c",
        "src/nmplugin/nvmtl_air_constants.c",
        "src/nmplugin/nvmtl_air_gateway.c",
        "src/nmplugin/nvmtl_air_loader_strict.c",
        "src/nmplugin/nvmtl_air_strict_compile.c",
        "src/nmplugin/nvmtl_air_nir_loader.c",
        "src/nmplugin/nvmtl_pm4_compute.c",
    ]
    with tempfile.TemporaryDirectory() as td:
        bin_norm = Path(td) / "qc_const_decode"
        cmd = [
            cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-Isrc/nmplugin", "-Isrc/air_nir",
            *srcs, "-lpthread", "-o", str(bin_norm),
        ]
        p = run(cmd)
        if p.returncode != 0:
            sys.stderr.write(p.stderr)
            return 1

        env = os.environ.copy()
        p = run([str(bin_norm)], env=env)
        sys.stdout.write(p.stdout)
        if p.returncode != 0:
            sys.stderr.write(p.stderr)
            return 1

        bin_asan = Path(td) / "qc_const_decode_asan"
        cmd_asan = cmd[:-2] + [
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-o", str(bin_asan),
        ]
        p = run(cmd_asan)
        if p.returncode != 0:
            sys.stderr.write(p.stderr)
            return 1

        env_asan = dict(env, ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="halt_on_error=1")
        p = run([str(bin_asan)], env=env_asan)
        sys.stdout.write(p.stdout)
        if p.returncode != 0:
            sys.stderr.write(p.stderr)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
