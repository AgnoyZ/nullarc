#!/usr/bin/env python3
"""Generate a deterministic private compressed header for fixed PSP boot firmware slices."""
from __future__ import annotations
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import zlib

FILES = (("psp_13_0_4_toc.bin",2560),("gc_11_0_1_pfp.bin",263424),("gc_11_0_1_me.bin",263424),("gc_11_0_1_mec.bin",268160),("sdma_6_0_1.bin",34560),("gc_11_0_1_mes_2.bin",266976),("gc_11_0_1_mes1.bin",235600),("gc_11_0_1_imu.bin",132352),("gc_11_0_1_rlc.bin",157040))
# slot, source file index, file offset, firmware type, target buffer offset, length
SLICES = ((0,0,256,0,0,2304),(1,1,256,2,0,263168),(2,2,256,1,0x100000,263168),(3,3,256,4,0x200000,267008),(4,4,256,71,0x380000,17408),(5,4,17664,72,0x3c0000,16896),(6,5,256,33,0x400000,135648),(7,5,135904,34,0x440000,131072),(8,6,256,81,0x480000,104272),(9,6,104528,82,0x4c0000,131072),(10,7,256,68,0x500000,66048),(11,7,66304,69,0x600000,66048),(12,8,25344,20,0x700000,2560),(13,8,27904,21,0x720000,21104),(14,8,49008,26,0x800000,66048),(15,8,115056,48,0x840000,33280),(16,8,148336,25,0x880000,8704),(17,8,256,8,0x300000,25088))

def read_files(root: Path, manifest_path: Path | None) -> list[bytes]:
    base = root.resolve(strict=True)
    manifest = json.loads(manifest_path.read_text()) if manifest_path else None
    if manifest is not None and not isinstance(manifest, dict):
        raise ValueError("manifest must be a JSON object")
    if manifest is not None and set(manifest) != {name for name, _ in FILES}:
        raise ValueError("manifest must contain exactly the nine firmware filenames")
    result = []
    for name, expected_size in FILES:
        path = root / name
        resolved = path.resolve(strict=True)
        if path.is_symlink() or resolved.parent != base or not path.is_file():
            raise ValueError(f"unsafe firmware path: {name}")
        raw = path.read_bytes()
        if len(raw) != expected_size:
            raise ValueError(f"wrong size for {name}: {len(raw)} != {expected_size}")
        if manifest is not None and hashlib.sha256(raw).hexdigest() != manifest[name]:
            raise ValueError(f"SHA-256 mismatch for {name}")
        result.append(raw)
    return result

def render(files: list[bytes]) -> bytes:
    blob = bytearray()
    desc = []
    for slot, file_index, offset, ucode, _target, size in SLICES:
        raw = files[file_index][offset:offset + size]
        if len(raw) != size:
            raise ValueError(f"slice {slot} exceeds source file")
        compressed = zlib.compress(raw, 9)
        desc.append((slot, ucode, size, len(compressed), len(blob), hashlib.sha256(raw).digest()))
        blob.extend(compressed)
    lines = ["#pragma once", "#define PHX_BOOT_FW_EMBEDDED_PRESENT 1", "#define PHX_BOOT_FW_SLICE_COUNT 18u", "struct PhxBootFwSliceDesc { unsigned int slot, ucodeId, rawSize, zSize, zOffset; unsigned char sha256[32]; };", "static const PhxBootFwSliceDesc kPhxBootFwSlices[PHX_BOOT_FW_SLICE_COUNT] = {"]
    for slot, ucode, size, zsize, offset, digest in desc:
        sha = ", ".join(f"0x{x:02x}" for x in digest)
        lines.append(f"    {{{slot}u, {ucode}u, {size}u, {zsize}u, {offset}u, {{{sha}}}}},")
    lines += ["};", f"static const unsigned int kPhxBootFwBlobSize = {len(blob)}u;", "static const unsigned char kPhxBootFwBlob[] = {"]
    for offset in range(0, len(blob), 12):
        lines.append("    " + ", ".join(f"0x{x:02x}" for x in blob[offset:offset + 12]) + ",")
    lines += ["};", ""]
    return ("\n".join(lines)).encode()

def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--fw-dir", type=Path, default=Path("/Users/Shared/gpu/fw"))
    parser.add_argument("--output", type=Path, default=Path("build/generated/phx_boot_fw_generated.h"))
    parser.add_argument("--manifest", type=Path)
    parser.add_argument("--emit-manifest", type=Path)
    args = parser.parse_args()
    try:
        if args.emit_manifest:
            root = args.fw_dir.resolve(strict=True)
            manifest = {}
            for name, _ in FILES:
                path = args.fw_dir / name
                resolved = path.resolve(strict=True)
                if path.is_symlink() or resolved.parent != root or not path.is_file():
                    raise ValueError(f"unsafe firmware path: {name}")
                manifest[name] = hashlib.sha256(path.read_bytes()).hexdigest()
            args.emit_manifest.parent.mkdir(parents=True, exist_ok=True)
            args.emit_manifest.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        output = args.output.resolve()
        repo = Path(__file__).resolve().parents[2]
        if output.is_relative_to(repo) and not output.is_relative_to(repo / "build"):
            raise ValueError("repository output must be inside gitignored build/")
        data = render(read_files(args.fw_dir, args.manifest))
        output.parent.mkdir(parents=True, exist_ok=True)
        temp = output.with_name(output.name + ".tmp")
        temp.write_bytes(data)
        os.replace(temp, output)
        return 0
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(str(exc), file=sys.stderr)
        return 1

if __name__ == "__main__":
    raise SystemExit(main())
