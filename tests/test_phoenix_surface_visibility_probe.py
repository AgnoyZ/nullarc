#!/usr/bin/env python3
"""Offline build & CLI checks for tools/phoenix_surface_visibility.m.

Compiles the probe and runs --help, --dry-run and --self-test.  None of these
may call MTLCreateSystemDefaultDevice() or any Metal entry point; the probe
reports gpu_calls=0.  Also verifies --live without acknowledgement exits 3
with gpu_calls=0.  No device is opened by this test.
"""
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/tests"
SRC = ROOT / "tools/phoenix_surface_visibility.m"
BIN = BUILD / "phoenix_surface_visibility"


def build():
    BUILD.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            "xcrun", "clang", "-fobjc-arc", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-framework", "Metal", "-framework", "Foundation", "-framework", "IOSurface",
            str(SRC), "-o", str(BIN),
        ],
        check=True,
        timeout=120,
    )


def run(*args, expect=0):
    proc = subprocess.run([str(BIN), *args], capture_output=True, text=True, timeout=30)
    out = proc.stdout + proc.stderr
    if proc.returncode != expect:
        raise AssertionError(f"{args}: exit {proc.returncode} != {expect}\n{out}")
    return out


def main():
    src = SRC.read_text()
    # The only live device creation must sit inside probe_live(), reached solely
    # through the acknowledged --live branch.
    assert "MTLCreateSystemDefaultDevice" in src
    assert "if (!a.acknowledged)" in src and "return 3;" in src

    build()

    help_out = run("--help")
    assert "usage:" in help_out, help_out
    assert "--self-test" in help_out and "--dry-run" in help_out, help_out
    assert "gpu_calls=0" in help_out or "no Metal" in help_out, help_out

    dry = run("--dry-run")
    assert "gpu_calls=0" in dry, dry
    assert "waitUntilScheduled" in dry and "waitUntilCompleted" in dry, dry
    assert "NO NVMTL_SCHEDULE_AFTER_SURFACE_WRITES override" in dry, dry

    st = run("--self-test")
    assert "PASS" in st and "gpu_calls=0" in st, st

    refused = run("--live", expect=3)
    assert "gpu_calls=0" in refused, refused

    print("test_phoenix_surface_visibility_probe: PASS (build + --help/--dry-run/--self-test, 0 live GPU calls)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
