#!/usr/bin/env python3
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
TEST = ROOT / "tests" / "test_p3a_multipass_mixed_cb.c"

def run(flags):
    subprocess.run(["clang", *flags, "-Isrc/nmplugin", "-fsyntax-only",
                    str(SRC / "nvmtl_native_render_multipass.c"), str(TEST)],
                   cwd=ROOT, check=True)

def main():
    run(["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror"])
    run(["-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all"])
    print("p3a multipass mixed command-buffer syntax checks passed")

if __name__ == "__main__":
    main()
