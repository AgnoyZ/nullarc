#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Exercise the strict standalone Metal Objective-C ABI without opening a GPU device."""

import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "tools/item328_native_standalone/build_strict.sh"
SOURCE = ROOT / "tests/test_p4_2_objc_errors_caps.m"
ASAN_FLAGS = ["-fsanitize=address", "-fno-omit-frame-pointer", "-g"]


def main():
    build_root = ROOT / "build"
    build_root.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="p4-2-objc-", dir=build_root) as tmp:
        root = Path(tmp)
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("NVMTL_", "NULLARC_AIR_", "DYLD_", "ASAN_", "NSZombie"))}
        normal = root / "normal"
        sanitized = root / "asan"
        for output, flags in ((normal, []), (sanitized, ASAN_FLAGS)):
            build_env = {**env, "CC": "xcrun clang " + " ".join(flags)}
            # This probe only indexes its fixture and looks up an absent entry.
            build_env.pop("MESA_DIR", None)
            subprocess.run(["sh", str(BUILD), str(output)], env=build_env, check=True)
            subprocess.run(["xcrun", "clang", "-arch", "x86_64", "-fobjc-arc", "-O1", *flags,
                            "-Wno-deprecated-declarations", "-Isrc/nmplugin", "-Itests",
                            "-framework", "Foundation", "-framework", "Metal", str(SOURCE),
                            "-o", str(output / "probe")], cwd=ROOT, check=True)

        for mode, output in (("normal", normal), ("asan", sanitized), ("zombies", normal)):
            run_dir = root / f"run-{mode}"
            run_dir.mkdir()
            cache = run_dir / "cache"
            cache.mkdir()
            run_env = {**env, "HOME": str(run_dir), "TMPDIR": str(run_dir),
                       "NVMTL_AIRCACHE": str(cache), "NVMTL_LOG_PATH": str(run_dir / "driver.log"),
                       "NVMTL_VCNVT": "0", "NVMTL_TELEMETRY_SUMMARY": "0",
                       "NVMTL_AIR_NIR_DYLIB": str(run_dir / "missing-frontend.dylib")}
            if mode == "asan":
                run_env["ASAN_OPTIONS"] = "abort_on_error=1"
            if mode == "zombies":
                run_env["NSZombieEnabled"] = "YES"
            result = subprocess.run([str(output / "probe"), str(output / "NVMTLDriver.strict"),
                                     str(run_dir)], env=run_env, text=True, capture_output=True, timeout=60)
            if (result.returncode or "test_p4_2_objc_errors_caps: PASS" not in result.stdout
                    or "message sent to deallocated instance" in result.stderr):
                raise SystemExit(f"{mode} failed (exit {result.returncode}): {result.stdout}{result.stderr}")
            print(f"test_p4_2_objc_errors_caps: {mode} PASS", flush=True)


if __name__ == "__main__":
    main()
