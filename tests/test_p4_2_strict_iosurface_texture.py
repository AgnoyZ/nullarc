#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Exercise strict IOSurface texture creation with synthetic local surfaces."""

import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "tools/item328_native_standalone/build_strict.sh"
SOURCE = ROOT / "tests/test_p4_2_strict_iosurface_texture.m"


def main():
    build_root = ROOT / "build"
    build_root.mkdir(exist_ok=True)
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("NVMTL_", "NULLARC_AIR_", "DYLD_", "ASAN_"))}
    with tempfile.TemporaryDirectory(prefix="p4-2-iosurface-", dir=build_root) as tmp:
        root = Path(tmp)
        for mode, flags in (("normal", []),
                            ("asan", ["-fsanitize=address,undefined",
                                       "-fno-omit-frame-pointer", "-g"])):
            output = root / mode
            build_env = {**env, "CC": "xcrun clang " + " ".join(flags)}
            subprocess.run(["sh", str(BUILD), str(output)], env=build_env, check=True)
            binary = output / "test_p4_2_strict_iosurface_texture"
            subprocess.run([
                "xcrun", "clang", "-arch", "x86_64", "-fobjc-arc", "-O1",
                *flags, "-Wno-deprecated-declarations", str(SOURCE),
                "-framework", "Foundation", "-framework", "IOSurface",
                "-framework", "Metal", "-o", str(binary)
            ], cwd=ROOT, env=build_env, check=True)
            run_env = {**env, "NVMTL_AIR_STRICT": "1",
                       "NVMTL_AIR_NIR_DYLIB": str(root / "missing-frontend.dylib")}
            if mode == "asan":
                run_env["ASAN_OPTIONS"] = "detect_leaks=0:abort_on_error=1"
                run_env["UBSAN_OPTIONS"] = "halt_on_error=1"
            result = subprocess.run([str(binary), str(output / "NVMTLDriver.strict")],
                                    cwd=ROOT, env=run_env, text=True,
                                    capture_output=True, timeout=60)
            if result.returncode or "test_p4_2_strict_iosurface_texture: PASS" not in result.stdout:
                raise SystemExit(f"{mode} failed ({result.returncode}):\n"
                                 f"{result.stdout}{result.stderr}")
            print(f"test_p4_2_strict_iosurface_texture: {mode} PASS", flush=True)


if __name__ == "__main__":
    main()
