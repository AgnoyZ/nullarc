#!/usr/bin/env python3
"""Run the synthetic dead-type gateway fixture in normal and ASan builds."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = [
    "tests/test_p4_2_gateway_dead_type_reachability.c",
    "src/nmplugin/nvmtl_air_gateway.c",
    "src/nmplugin/nvmtl_air_decode.c",
]

def run(args, env=None):
    return subprocess.run(args, cwd=ROOT, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, env=env)

def main():
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory() as td:
        builds = (("normal", []), ("asan", ["-fsanitize=address,undefined",
                   "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]))
        for label, flags in builds:
            binary = str(Path(td) / label)
            cmd = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                   "-Isrc/nmplugin", *flags, *SOURCES, "-o", binary]
            built = run(cmd)
            if built.returncode:
                sys.stderr.write(built.stderr)
                return built.returncode
            env = os.environ.copy()
            if label == "asan":
                env["ASAN_OPTIONS"] = "detect_leaks=0"
                env["UBSAN_OPTIONS"] = "halt_on_error=1"
            result = run([binary], env)
            sys.stdout.write(result.stdout)
            if result.returncode:
                sys.stderr.write(result.stderr)
                return result.returncode
            print(f"{label}: PASS")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
