#!/usr/bin/env python3
"""Generate a private build-tree C header for the pinned VCN firmware."""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import sys
import zlib

RAW_SIZE = 403856
RAW_SHA256 = bytes.fromhex("5633a5212d41e1f3932c1e7e630b1f2c8c4d27bc53ce8149c3be75d1d832053c")


def render_header(payload: bytes | None) -> bytes:
    if payload is None:
        return (
            "#pragma once\n"
            "#define PHX_VCN_FW_EMBEDDED 0\n"
            "static constexpr unsigned char phx_vcn_fw_zblob[] = {0};\n"
            f"static constexpr unsigned int kPhxVcnFwRawSize = {RAW_SIZE};\n"
            "static constexpr unsigned int kPhxVcnFwCompressedSize = 0;\n"
            "static constexpr unsigned char kPhxVcnFwSha256[32] = {\n"
            "    0x56, 0x33, 0xa5, 0x21, 0x2d, 0x41, 0xe1, 0xf3, 0x93, 0x2c, 0x1e, 0x7e, 0x63, 0x0b, 0x1f, 0x2c,\n"
            "    0x8c, 0x4d, 0x27, 0xbc, 0x53, 0xce, 0x81, 0x49, 0xc3, 0xbe, 0x75, 0xd1, 0xd8, 0x32, 0x05, 0x3c,\n"
            "};\n"
        ).encode()
    digest = hashlib.sha256(payload).digest()
    compressed = zlib.compress(payload, level=9)
    lines = ["#pragma once", "#define PHX_VCN_FW_EMBEDDED 1",
             "static constexpr unsigned char phx_vcn_fw_zblob[] = {"]
    for offset in range(0, len(compressed), 12):
        lines.append("    " + ", ".join(f"0x{byte:02x}" for byte in compressed[offset:offset + 12]) + ",")
    lines.extend(["};", f"static constexpr unsigned int kPhxVcnFwRawSize = {len(payload)};",
                  f"static constexpr unsigned int kPhxVcnFwCompressedSize = {len(compressed)};",
                  "static constexpr unsigned char kPhxVcnFwSha256[32] = {",
                  "    " + ", ".join(f"0x{byte:02x}" for byte in digest) + ",", "};"])
    return ("\n".join(lines) + "\n").encode()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", type=Path)
    parser.add_argument("--output", type=Path, default=Path("build/generated/phx_vcn_fw_generated.h"))
    parser.add_argument("--emit-stub", action="store_true")
    args = parser.parse_args()
    if args.emit_stub == (args.input is not None):
        parser.error("provide exactly one of --input or --emit-stub")
    output = args.output.resolve()
    repo = Path(__file__).resolve().parents[2]
    try:
        relative = output.relative_to(repo)
    except ValueError:
        relative = None
    if relative is not None and (not relative.parts or relative.parts[0] != "build"):
        parser.error("--output in the repository must be inside gitignored build/")
    if args.input is None:
        data = None
    else:
        data = args.input.read_bytes()
        if len(data) != RAW_SIZE or hashlib.sha256(data).digest() != RAW_SHA256:
            print("firmware size or SHA-256 does not match the pinned VCN 4.0.2 image", file=sys.stderr)
            return 1
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(render_header(data))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
