#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only synthetic tests for the production universal metallib selector."""
from __future__ import annotations

import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOURCE = ROOT / "src/nmplugin/NVMTLLibraryLoad.m"
QUARTZ = pathlib.Path("/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib")

HARNESS = r'''
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    NSData *input = [NSData dataWithContentsOfFile:@(argv[1])];
    uint64_t offset = UINT64_MAX; NSError *error = nil;
    NSData *slice = nvmtl_extract_mtlb_slice(input, &offset, &error);
    if (!strcmp(argv[2], "ok")) {
        if (!slice || slice.length < 4 || memcmp(slice.bytes, "MTLB", 4)) return 10;
        printf("%llu %lu\n", (unsigned long long)offset, (unsigned long)slice.length); return 0;
    }
    return slice == nil && error != nil ? 0 : 11;
}
'''

def be32(value: int) -> bytes:
    return value.to_bytes(4, "big")

def be64(value: int) -> bytes:
    return value.to_bytes(8, "big")

def fat32(slices: list[tuple[int, bytes]]) -> bytes:
    payload = bytearray(b"\xca\xfe\xba\xbe" + be32(len(slices)) + bytes(20 * len(slices)))
    for i, (cpu, data) in enumerate(slices):
        offset = len(payload)
        payload.extend(data)
        payload[8 + i * 20:28 + i * 20] = be32(cpu) + be32(0) + be32(offset) + be32(len(data)) + be32(0)
    return bytes(payload)

def fat64(data: bytes) -> bytes:
    offset = 40
    return (b"\xca\xfe\xba\xbf" + be32(1) + be32(0x01000017) + be32(0) +
            be64(offset) + be64(len(data)) + be32(0) + be32(0) + data)

def fat32_le(data: bytes) -> bytes:
    offset = 28
    return (b"\xbe\xba\xfe\xca" + (1).to_bytes(4, "little") +
            (0x01000017).to_bytes(4, "little") + bytes(4) + offset.to_bytes(4, "little") +
            len(data).to_bytes(4, "little") + bytes(4) + data)

def fat64_le(data: bytes) -> bytes:
    offset = 40
    return (b"\xbf\xba\xfe\xca" + (1).to_bytes(4, "little") +
            (0x01000017).to_bytes(4, "little") + bytes(4) + offset.to_bytes(8, "little") +
            len(data).to_bytes(8, "little") + bytes(8) + data)

def main() -> int:
    text = SOURCE.read_text()
    start = text.index("static uint32_t nvmtl_fat_u32")
    end = text.index("static NSData *nvmtl_mtlb_slice_cache_key", start)
    implementation = text[start:end]
    mtlb = b"MTLB" + bytes(range(12))
    cases = [
        ("direct", mtlb, "ok", "0 16"),
        ("fat32", fat32([(0x01000007, b"\xcf\xfa\xed\xfe" + bytes(20)), (0x01000017, mtlb), (0x0100000c, b"\xcf\xfa\xed\xfe" + bytes(8))]), "ok", "92 16"),
        ("fat64", fat64(mtlb), "ok", "40 16"),
        ("fat32_le", fat32_le(mtlb), "ok", "28 16"),
        ("fat64_le", fat64_le(mtlb), "ok", "40 16"),
        ("short", b"\xca\xfe", "bad", None),
        ("table_past_eof", b"\xca\xfe\xba\xbe" + be32(1), "bad", None),
        ("huge_count", b"\xca\xfe\xba\xbe" + be32(0xffffffff), "bad", None),
        ("offset_past_eof", b"\xca\xfe\xba\xbe" + be32(1) + be32(1) + be32(0) + be32(0xfffffff0) + be32(32) + be32(0) + bytes(4), "bad", None),
        ("gpu_only", fat32([(0x01000007, b"\xcf\xfa\xed\xfe" + bytes(8))]), "bad", None),
        ("wrong_magic", b"NOPE" + bytes(40), "bad", None),
    ]
    with tempfile.TemporaryDirectory(prefix="p4-2-fat-loader-") as td:
        tmp = pathlib.Path(td)
        harness = tmp / "probe.m"
        harness.write_text("#import <Foundation/Foundation.h>\n#include <stdint.h>\n#include <string.h>\n#include <stdio.h>\n" + implementation + HARNESS)
        for sanitizer in (False, True):
            binary = tmp / ("probe-asan" if sanitizer else "probe")
            command = ["xcrun", "clang", "-fobjc-arc", "-fblocks", "-O1", "-Wall", "-Wextra", "-Werror"]
            if sanitizer:
                command += ["-fsanitize=address", "-fno-omit-frame-pointer"]
            command += [str(harness), "-framework", "Foundation", "-o", str(binary)]
            subprocess.run(command, check=True)
            for name, data, expected, output in cases:
                path = tmp / (name + ".bin")
                path.write_bytes(data)
                proc = subprocess.run([str(binary), str(path), expected], check=True, text=True, capture_output=True,
                                      env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
                if output is not None and proc.stdout.strip() != output:
                    raise AssertionError(f"{name}: expected {output!r}, got {proc.stdout.strip()!r}")
            print(f"{'ASan' if sanitizer else 'plain'} synthetic cases: {len(cases)} passed")
        if QUARTZ.is_file():
            proc = subprocess.run([str(tmp / "probe"), str(QUARTZ), "ok"], check=True, text=True, capture_output=True)
            if proc.stdout.strip() != "392 1618272":
                raise AssertionError(f"QuartzCore slice mismatch: {proc.stdout.strip()}")
            print("QuartzCore slice: offset=392 size=1618272 MTLB")
        else:
            print("QuartzCore smoke skipped: fixture absent")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
