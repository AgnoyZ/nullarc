#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 330 / AIR 2P: bounded read-only Apple metallib corpus inventory and strict stage measurement.

This dedicated tool samples an explicit manifest of system metallib resources
from the five permitted frameworks, deduplicates content, and measures the
mainline strict pipeline stages:

  MTLB container/slice/bitcode-entry extraction
    -> strict AIR decode (mainline gateway v3 / semantic decoder)
    -> NIR lowering + validation (mainline libnullarc_air_nir.dylib, Compute ABI v1 / Graphics ABI v2)
    -> real ACO GFX11 Wave32 ISA (same mainline dylib, real ACO, s_endpgm gate)

It reuses the mainline strict standalone entries without editing any shared
compiler, Makefile or CI registration:

  * production strict compile entry nvmtl_air_strict_compile_expected()
    (compiled into tools/item330_air_corpus/build_probe.sh from read-only
    mainline sources; it calls the strict gateway then the strict NIR/ACO loader);
  * mainline build_gateway.sh and build_dylib.sh outputs under build/item330/.

Safety / privacy:
  * inputs come only from an explicit checked-in manifest and are resolved
    strictly inside the five allowed framework Resources directories; symlink
    escapes, traversal, hardlink/path/content duplicates are rejected/excluded;
  * no find /, no root / /Volumes / system-library / user-data scans;
  * system files are opened read-only and only bounded ranges are read;
  * no system binary, bitcode, IR text, entry name or local path is written to
    reports or stdout; entry names are passed transiently to the probe only;
  * no LLVM, Vulkan/Turnip/RADV/metal2vulkan or legacy translator fallback;
    the probe denies any dlopen other than the exact mainline strict dylib;
  * caches are isolated in a fresh temporary directory under build/item330/;
  * CPU-only; zero GPU submissions; no installation, system change or merge.

Usage:
  nice -n 15 python3 -B tools/item330_air_corpus/air_corpus.py \
      [--max-entries-per-framework N] [--max-entries-total N] \
      [--timeout-per-entry SEC] [--timeout-total SEC] [--mem-mb N] \
      [--report-out PATH] [--summary-out PATH] [--no-build]

Exit codes: 0 measured (all dependencies/inputs available), 2 UNAVAILABLE
(missing input or dependency; report still written with explicit UNAVAILABLE
markers, never a fake 0%), 3 security/consistency failure, 1 unexpected error.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from collections import Counter, OrderedDict

ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOL_DIR = ROOT / "tools" / "item330_air_corpus"
DEFAULT_MANIFEST = TOOL_DIR / "manifest.json"
BUILD_DIR = ROOT / "build" / "item330"
PROBE_BIN = BUILD_DIR / "air_corpus_probe"
GATEWAY_DYLIB = BUILD_DIR / "libnullarc_air_gateway.dylib"
NIR_DYLIB = BUILD_DIR / "libnullarc_air_nir.dylib"
BUILD_SCRIPT = TOOL_DIR / "build_probe.sh"
DEFAULT_REPORT = BUILD_DIR / "report.json"

BASELINE = "b8d39de"
REPORT_SCHEMA = "nullarc-item330-air-corpus/1"
PROBE_SCHEMA = "nullarc-item330-probe/1"
MANIFEST_SCHEMA = "nullarc-air-corpus-manifest/1"
SUMMARY_SCHEMA = "nullarc-item330-air-corpus-summary/1"

# Hard-coded system roots: the manifest may not introduce any other location.
SYSTEM_FRAMEWORK_ROOTS = OrderedDict([
    ("QuartzCore", "/System/Library/Frameworks/QuartzCore.framework"),
    ("CoreImage", "/System/Library/Frameworks/CoreImage.framework"),
    ("SkyLight", "/System/Library/PrivateFrameworks/SkyLight.framework"),
    ("RenderBox", "/System/Library/PrivateFrameworks/RenderBox.framework"),
    ("MediaCoreUI", "/System/Library/PrivateFrameworks/MediaCoreUI.framework"),
])
ALLOWED_RESOURCE_ROOTS = ("Resources", "Versions/Current/Resources")

# MTLB function TYPE -> strict gateway stage. Types 0/1/2 are observed with
# unambiguous vertex/fragment/kernel names in the baseline corpus. Other types
# (4, 5, ...) remain explicitly unmapped/unattempted rather than mislabeled.
TYPE_TO_STAGE = {0: "vertex", 1: "fragment", 2: "compute"}
STAGE_TO_CODE = {"compute": 1, "vertex": 2, "fragment": 3}
MAP_STAGES = ("mtlb", "air_decode", "nir", "aco_isa")

DECODE_STATUS_NAMES = {
    0: "ok", -1: "arg", -2: "nomem", -3: "truncated", -4: "bad_magic",
    -5: "bad_wrapper_version", -6: "bad_wrapper_bounds", -7: "trailing_data",
    -8: "oversize", -9: "malformed", -10: "bad_abbrev",
    -11: "unsupported_abbrev", -12: "abbrev_limit", -13: "record_limit",
    -14: "array_limit", -15: "block_depth", -16: "block_length",
    -17: "unsupported_record", -18: "unsupported_block",
    -19: "unsupported_version", -20: "invalid_reference",
    -21: "unsupported_semantic", -22: "semantic_limit",
}

GATEWAY_STATUS_NAMES = {
    0: "ok", -1: "arg", -2: "oversize", -3: "container", -4: "decode",
    -5: "guard", -6: "unsupported_stage", -7: "unsupported_options",
    -8: "nomem", -9: "internal",
}

GUARD_REASON_NAMES = {
    0: "ok", 1: "name", 2: "stage", 3: "entry_mismatch", 4: "return",
    5: "type", 6: "function", 7: "metadata", 8: "string", 9: "instruction",
}

# Dependency evidence tokens. Matching is performed on otool -L dependency
# paths and nm undefined symbols; no forbidden library may appear.
FORBIDDEN_DEP_SUBSTRINGS = (
    "metal2vulkan", "libllvm", "libvulkan", "vulkan", "radeon", "turnip",
    "libnvk", "libnvmtl_translate", "air-opt", "air-runtime",
)
FORBIDDEN_SYMBOL_RE = re.compile(
    r"(?:LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|metal2vulkan|"
    r"Metal2Vulkan|nvmtl_translate|xlate_|air[_-]opt)",
)

EXPECTED_GATEWAY_EXPORTS = {
    "_nullarc_air_gateway_abi_version",
    "_nullarc_air_gateway_status_str",
    "_nullarc_air_gateway_guard_reason_str",
    "_nullarc_air_gateway_cache_lookup_str",
    "_nullarc_air_gateway_cache_store_str",
    "_nullarc_air_gateway_cache_reason_str",
    "_nullarc_air_gateway_bytes_to_text",
    "_nullarc_air_gateway_bytes_to_text_auto",
    "_nullarc_air_gateway_free",
    "_nullarc_air_gateway_cache_key",
    "_nullarc_air_gateway_cache_key_auto",
}
EXPECTED_NIR_EXPORTS = {
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
}


class ManifestError(Exception):
    pass


class ParseError(Exception):
    def __init__(self, reason: str):
        super().__init__(reason)
        self.reason = reason


class BudgetExceeded(Exception):
    pass


class Budget:
    """Global bounded-read accounting (bytes read from system inputs)."""

    def __init__(self, limit: int):
        self.limit = int(limit)
        self.used = 0

    def take(self, n: int) -> None:
        n = int(n)
        if n < 0 or self.used + n > self.limit:
            raise BudgetExceeded()
        self.used += n

    def remaining(self) -> int:
        return max(0, self.limit - self.used)


def _u16(b: bytes, off: int) -> int:
    return struct.unpack_from("<H", b, off)[0]


def _u32(b: bytes, off: int) -> int:
    return struct.unpack_from("<I", b, off)[0]


def _u64(b: bytes, off: int) -> int:
    return struct.unpack_from("<Q", b, off)[0]


def pread_exact(fd: int, offset: int, length: int, budget: Budget) -> bytes:
    if offset < 0 or length < 0:
        raise ParseError("negative_range")
    budget.take(length)
    out = bytearray(length)
    got = 0
    while got < length:
        chunk = os.pread(fd, length - got, offset + got)
        if not chunk:
            raise ParseError("short_read")
        out[got:got + len(chunk)] = chunk
        got += len(chunk)
    return bytes(out)


def hash_range(fd: int, offset: int, length: int, budget: Budget,
               chunk_size: int = 1024 * 1024) -> tuple[str, int]:
    h = hashlib.sha256()
    got = 0
    while got < length:
        want = min(chunk_size, length - got)
        budget.take(want)
        chunk = os.pread(fd, want, offset + got)
        if not chunk:
            raise ParseError("short_read")
        h.update(chunk)
        got += len(chunk)
    return h.hexdigest(), length


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


# ---------------------------------------------------------------------------
# Manifest and path confinement
# ---------------------------------------------------------------------------

def _validate_limits(limits: dict) -> dict:
    required = {
        "max_files": 64,
        "max_slices": 256,
        "max_metadata_entries_per_slice": 8192,
        "max_entries_per_framework": 48,
        "max_entries_total": 192,
        "max_entry_bytes": 2 * 1024 * 1024,
        "max_section_bytes": 4 * 1024 * 1024,
        "max_read_bytes_total": 2 * 1024 * 1024 * 1024,
        "timeout_per_entry_sec": 10,
        "timeout_total_sec": 300,
        "memory_limit_mb": 1024,
        "chunk_bytes": 1024 * 1024,
    }
    out = {}
    for key, default in required.items():
        val = limits.get(key, default)
        if isinstance(val, bool) or not isinstance(val, (int, float)) or val <= 0:
            raise ManifestError(f"limits.{key} must be a positive number")
        out[key] = val if isinstance(val, float) else int(val)
    return out


def _validate_rel_path(file_value: object) -> list[str]:
    if not isinstance(file_value, str) or not file_value:
        raise ManifestError("input file must be a non-empty relative string")
    if "\\" in file_value or "\x00" in file_value:
        raise ManifestError(f"invalid input file name: {file_value!r}")
    p = pathlib.PurePosixPath(file_value)
    if p.is_absolute() or any(part in ("", ".", "..") for part in p.parts) or not p.parts:
        raise ManifestError(f"input file must be a plain relative path: {file_value!r}")
    return list(p.parts)


def load_manifest(path: pathlib.Path | str = DEFAULT_MANIFEST) -> dict:
    p = pathlib.Path(path)
    try:
        raw = json.loads(p.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ManifestError(f"cannot read manifest: {exc}") from exc
    if not isinstance(raw, dict):
        raise ManifestError("manifest root must be an object")
    if raw.get("schema") != MANIFEST_SCHEMA:
        raise ManifestError(f"manifest schema must be {MANIFEST_SCHEMA!r}")
    if raw.get("baseline") != BASELINE:
        raise ManifestError(f"manifest baseline must be {BASELINE!r}")
    fws = raw.get("frameworks")
    if not isinstance(fws, dict) or not fws:
        raise ManifestError("manifest.frameworks must be a non-empty object")
    for fw, block in fws.items():
        if fw not in SYSTEM_FRAMEWORK_ROOTS:
            raise ManifestError(f"framework not allowed by system input policy: {fw!r}")
        if not isinstance(block, dict) or not isinstance(block.get("inputs"), list) or not block["inputs"]:
            raise ManifestError(f"framework {fw} needs a non-empty inputs list")
        for item in block["inputs"]:
            if not isinstance(item, dict):
                raise ManifestError("manifest input must be an object")
            if item.get("root") not in ALLOWED_RESOURCE_ROOTS:
                raise ManifestError(f"disallowed resource root for {fw}: {item.get('root')!r}")
            _validate_rel_path(item.get("file"))
            extra = set(item.keys()) - {"root", "file"}
            if extra:
                raise ManifestError(f"unexpected input keys for {fw}: {sorted(extra)}")
    limits = _validate_limits(raw.get("limits") if isinstance(raw.get("limits"), dict) else {})
    return {"schema": MANIFEST_SCHEMA, "baseline": BASELINE,
            "frameworks": fws, "limits": limits}


def _resolved_inside_framework(candidate: str, framework_root: str) -> str:
    """Resolve symlinks and prove the result stays inside the framework Resources."""
    fw_real = os.path.realpath(framework_root)
    resolved = os.path.realpath(candidate)
    if not resolved.startswith(fw_real + os.sep):
        raise ParseError("symlink_escape_framework")
    rel = os.path.relpath(resolved, fw_real).split(os.sep)
    ok = (len(rel) >= 2 and rel[0] == "Resources") or \
         (len(rel) >= 4 and rel[0] == "Versions" and rel[2] == "Resources")
    if not ok:
        raise ParseError("resolved_outside_resources")
    return resolved


def resolve_inputs(manifest: dict, roots: dict | None = None, budget: Budget | None = None,
                   limits: dict | None = None) -> tuple[list[dict], dict]:
    """Validate manifest paths, resolve symlinks inside each framework and dedupe.

    Returns (containers, framework_info). Duplicates are excluded by resolved
    path, inode and full content SHA-256. Missing inputs are reported as
    UNAVAILABLE, never as empty/zero samples.
    """
    roots = roots or SYSTEM_FRAMEWORK_ROOTS
    budget = budget or Budget(limits["max_read_bytes_total"] if limits else 2 * 1024 * 1024 * 1024)
    limits = limits or _validate_limits({})
    containers: list[dict] = []
    fw_info: dict[str, dict] = OrderedDict()
    seen_paths: dict[str, int] = {}
    seen_inodes: dict[tuple[int, int], int] = {}
    seen_hashes: dict[str, int] = {}

    for fw in SYSTEM_FRAMEWORK_ROOTS:
        block = manifest["frameworks"].get(fw)
        info = {
            "status": "unavailable", "inputs_listed": len(block["inputs"]) if block else 0,
            "inputs_present": 0, "inputs_duplicate_excluded": 0, "inputs_missing": 0,
            "duplicate_reasons": Counter(), "missing_inputs": [],
            "unavailable_reason": None,
        }
        fw_info[fw] = info
        if block is None:
            info["unavailable_reason"] = "framework_not_in_manifest"
            continue
        fw_root = roots[fw]
        for item in block["inputs"]:
            root = item["root"]
            parts = _validate_rel_path(item["file"])
            cand = os.path.join(fw_root, root, *parts)
            rel_label = f"{root}/{'/'.join(parts)}"
            if not os.path.exists(cand) or not os.path.lexists(cand):
                info["inputs_missing"] += 1
                info["missing_inputs"].append(rel_label)
                continue
            try:
                resolved = _resolved_inside_framework(cand, fw_root)
                st = os.stat(resolved)
                if not os.path.isfile(resolved):
                    raise ParseError("not_regular_file")
            except (OSError, ParseError) as exc:
                info["inputs_missing"] += 1
                info["missing_inputs"].append(rel_label)
                info.setdefault("rejected", []).append(
                    {"input": rel_label, "reason": exc.reason if isinstance(exc, ParseError) else "stat_failed"})
                continue
            # duplicates by resolved path or inode
            if resolved in seen_paths:
                info["inputs_duplicate_excluded"] += 1
                info["duplicate_reasons"]["duplicate_path"] += 1
                continue
            ino_key = (st.st_dev, st.st_ino)
            if ino_key in seen_inodes:
                info["inputs_duplicate_excluded"] += 1
                info["duplicate_reasons"]["duplicate_inode"] += 1
                continue
            size = int(st.st_size)
            if len(containers) >= limits["max_files"]:
                info["inputs_missing"] += 1
                info["missing_inputs"].append(rel_label)
                info.setdefault("rejected", []).append({"input": rel_label, "reason": "max_files_limit"})
                continue
            try:
                fd = os.open(resolved, os.O_RDONLY)
            except OSError:
                info["inputs_missing"] += 1
                info["missing_inputs"].append(rel_label)
                continue
            try:
                try:
                    file_sha, _ = hash_range(fd, 0, size, budget, limits["chunk_bytes"])
                except BudgetExceeded:
                    info["inputs_missing"] += 1
                    info["missing_inputs"].append(rel_label)
                    info.setdefault("rejected", []).append(
                        {"input": rel_label, "reason": "read_budget_exhausted"})
                    continue
            finally:
                os.close(fd)
            if file_sha in seen_hashes:
                info["inputs_duplicate_excluded"] += 1
                info["duplicate_reasons"]["duplicate_content"] += 1
                continue
            idx = len(containers)
            seen_paths[resolved] = idx
            seen_inodes[ino_key] = idx
            seen_hashes[file_sha] = idx
            containers.append({
                "index": idx, "framework": fw, "root": root,
                "file_rel": "/".join(parts), "label": rel_label,
                "path": resolved, "size": size, "sha256": file_sha,
            })
            info["inputs_present"] += 1
        info["status"] = "ok" if info["inputs_present"] > 0 else "unavailable"
        if info["status"] == "unavailable":
            if info["inputs_missing"] > 0:
                info["unavailable_reason"] = "input_missing"
            else:
                info["unavailable_reason"] = "no_inputs"
        elif info["inputs_missing"] > 0:
            info["unavailable_reason"] = "partially_missing_inputs"
        for k in ("duplicate_reasons",):
            info[k] = dict(info[k])
    return containers, fw_info


# ---------------------------------------------------------------------------
# MTLB / FAT / Mach-O parsing (bounded)
# ---------------------------------------------------------------------------

def parse_mtlb_records(read_at, total_len: int, limits: dict) -> dict:
    """Parse an MTLB container/slice header + function metadata blocks.

    Format verified against the sampled system metallibs:
      0x00 'MTLB'; 0x10 u64 file_size; 0x18..0x50 section offsets/fields;
      0x48 u64 bitcode base (used when any function OFFT has a bitcode offset);
      0x58 u32 function_count; 0x5c u32 first_block_len;
      blocks at 0x60: TLV entries (key[4] + u16 len + data) terminated by
      'ENDT' (4 bytes), followed by u32 next_block_len (all blocks except the
      final one; the final block's declared length carries a phantom 4 bytes
      matching the next section's first key bytes, so ENDT ends at len-4).
    OFFT payload: 3 x u64 = {aux_offset, index*8, bitcode_rel_or_all_ones}.
    """
    if total_len < 0x60:
        raise ParseError("mtlb_header_truncated")
    hdr = read_at(0, 0x60)
    if hdr[:4] != b"MTLB":
        raise ParseError("mtlb_bad_magic")
    declared_size = _u64(hdr, 0x10)
    if declared_size != total_len:
        raise ParseError("mtlb_size_mismatch")
    count = _u32(hdr, 0x58)
    first_blen = _u32(hdr, 0x5c)
    if count == 0:
        raise ParseError("metadata_zero_functions")
    if count > limits["max_metadata_entries_per_slice"]:
        raise ParseError("metadata_count_limit")
    if first_blen < 4 or first_blen > 65536:
        raise ParseError("metadata_block_bounds")
    bitcode_base = _u64(hdr, 0x48)
    entries = []
    pos = 0x60
    blen = first_blen
    for k in range(count):
        if blen < 4 or blen > 65536 or pos + blen > total_len:
            raise ParseError("metadata_block_truncated")
        blk = read_at(pos, blen)
        i = 0
        tags: dict[str, bytes] = {}
        while True:
            if i + 4 > len(blk):
                raise ParseError("metadata_tlv_truncated")
            key = blk[i:i + 4]
            if key == b"ENDT":
                endt_end = i + 4
                break
            if not all(32 <= c < 127 for c in key):
                raise ParseError("metadata_bad_tag")
            if i + 6 > len(blk):
                raise ParseError("metadata_tlv_truncated")
            ln = _u16(blk, i + 4)
            if i + 6 + ln > len(blk):
                raise ParseError("metadata_tlv_truncated")
            kname = key.decode("ascii")
            if kname in tags:
                raise ParseError("metadata_duplicate_tag")
            tags[kname] = blk[i + 6:i + 6 + ln]
            i += 6 + ln
        if k < count - 1:
            if endt_end != len(blk) - 4:
                raise ParseError("metadata_trailer_mismatch")
            next_blen = _u32(blk, len(blk) - 4)
        else:
            if endt_end not in (len(blk), len(blk) - 4):
                raise ParseError("metadata_end_mismatch")
            next_blen = None
        name_raw = tags.get("NAME")
        type_raw = tags.get("TYPE")
        offt_raw = tags.get("OFFT")
        if name_raw is None or type_raw is None or offt_raw is None:
            raise ParseError("metadata_missing_required_tag")
        if len(type_raw) != 1:
            raise ParseError("metadata_bad_type_tag")
        if len(offt_raw) != 24:
            raise ParseError("metadata_bad_offt_tag")
        if not name_raw or name_raw[-1] != 0:
            raise ParseError("metadata_bad_name_tag")
        name_bytes = name_raw[:-1]
        if not name_bytes or len(name_bytes) > 512:
            raise ParseError("metadata_bad_name_tag")
        q0, q1, q2 = struct.unpack("<QQQ", offt_raw)
        entries.append({
            "index": k, "name_bytes": name_bytes, "type": type_raw[0],
            "offt0": q0, "offt1": q1, "offt2": q2,
        })
        pos += blen
        if k < count - 1:
            blen = next_blen
    return {"count": count, "bitcode_base": bitcode_base, "entries": entries,
            "metadata_end": pos}


def parse_macho_sections(read_at, total_len: int, limits: dict) -> dict:
    if total_len < 32:
        raise ParseError("macho_header_truncated")
    hdr = read_at(0, 32)
    magic = _u32(hdr, 0)
    if magic != 0xFEEDFACF:
        raise ParseError("macho_unsupported_magic")
    ncmds = _u32(hdr, 16)
    sizeofcmds = _u32(hdr, 20)
    if ncmds == 0 or ncmds > 512 or sizeofcmds < 8 or 32 + sizeofcmds > total_len or sizeofcmds > 65536:
        raise ParseError("macho_load_commands_invalid")
    lc = read_at(32, sizeofcmds)
    pos = 0
    sections = {}
    for _ in range(ncmds):
        if pos + 8 > len(lc):
            raise ParseError("macho_load_command_truncated")
        cmd = _u32(lc, pos)
        cmdsize = _u32(lc, pos + 4)
        if cmdsize < 8 or pos + cmdsize > len(lc):
            raise ParseError("macho_load_command_bad_size")
        if cmd == 0x19:  # LC_SEGMENT_64
            if cmdsize < 72:
                raise ParseError("macho_segment64_truncated")
            nsects = _u32(lc, pos + 64)
            if 72 + nsects * 80 > cmdsize or nsects > 64:
                raise ParseError("macho_segment64_bad_sections")
            for sidx in range(nsects):
                sp = pos + 72 + sidx * 80
                sectname = lc[sp:sp + 16].split(b"\0", 1)[0].decode("ascii", "replace")
                segname = lc[sp + 16:sp + 32].split(b"\0", 1)[0].decode("ascii", "replace")
                addr, size, offset = struct.unpack_from("<QQI", lc, sp + 32)
                if offset + size > total_len and size != 0:
                    raise ParseError("macho_section_out_of_bounds")
                sections.setdefault(sectname, []).append(
                    {"segname": segname, "addr": addr, "size": size, "offset": offset})
        pos += cmdsize
    return {"sections": sections}


def _scan_bounded(read_at, offset: int, length: int, limits: dict) -> bytes:
    cap = int(limits["max_section_bytes"])
    if length > cap:
        raise ParseError("section_size_limit")
    return read_at(offset, length)


def extract_helper_symbols_from_visible(vis: bytes) -> tuple[set[str], set[str], int]:
    """Extract auxiliary `_agc.*` helper symbols and visible entry symbols from __visible symtabs."""
    helpers: set[str] = set()
    visible: set[str] = set()
    symtab_objects = 0
    magic = b"\xcf\xfa\xed\xfe"
    pos = 0
    seen_symtabs = set()
    while True:
        o = vis.find(magic, pos)
        if o < 0:
            break
        pos = o + 4
        if o + 32 > len(vis):
            continue
        ncmds = _u32(vis, o + 16)
        sizeofcmds = _u32(vis, o + 20)
        if ncmds == 0 or ncmds > 64 or sizeofcmds < 8 or sizeofcmds > 65536 or \
           o + 32 + sizeofcmds > len(vis):
            continue
        p = o + 32
        ok_obj = False
        for _ in range(ncmds):
            if p + 8 > o + 32 + sizeofcmds:
                break
            cmd = _u32(vis, p)
            csz = _u32(vis, p + 4)
            if csz < 8 or p + csz > o + 32 + sizeofcmds:
                break
            if cmd == 0x2 and csz >= 24:  # LC_SYMTAB
                symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", vis, p + 8)
                if stroff + strsize <= len(vis) and nsyms <= 100000:
                    key = (o, stroff, strsize)
                    if key not in seen_symtabs:
                        seen_symtabs.add(key)
                        symtab_objects += 1
                        tbl = vis[o + stroff:o + stroff + strsize]
                        for raw in tbl.split(b"\0"):
                            if not raw:
                                continue
                            try:
                                s = raw.decode("ascii")
                            except UnicodeDecodeError:
                                continue
                            if s.endswith("@md"):
                                s = s[:-3]
                            if not re.fullmatch(r"_[A-Za-z0-9_][A-Za-z0-9_.]*", s):
                                continue
                            if s in ("__text", "__TEXT", "__helpers", "__DATA", "__const",
                                     "__cstring", "__unwind_info", "_agc", "__GPU_METADATA"):
                                continue
                            if s.startswith("__GPU_") or s.startswith("_GPU_"):
                                continue
                            if s.startswith("_agc."):
                                helpers.add(s)
                            else:
                                visible.add(s)
                        ok_obj = True
            p += csz
        if ok_obj:
            pass
    return helpers, visible, symtab_objects


def parse_visible_section(vis: bytes) -> tuple[set[str], set[str], int]:
    """Prefer LC_SYMTAB parsing; fall back to bounded identifier scan only if no symtab."""
    helpers, visible, objs = extract_helper_symbols_from_visible(vis)
    if objs > 0:
        return helpers, visible, objs
    # Fallback: NUL-terminated identifier strings in __visible (still bounded).
    for raw in vis.split(b"\0"):
        try:
            s = raw.decode("ascii")
        except UnicodeDecodeError:
            continue
        if s.endswith("@md"):
            s = s[:-3]
        if not re.fullmatch(r"_[A-Za-z0-9_][A-Za-z0-9_.]{3,}", s):
            continue
        if s in ("__text", "__TEXT", "__helpers", "__DATA", "__const",
                 "__cstring", "__unwind_info", "_agc", "__GPU_METADATA"):
            continue
        if s.startswith("__GPU_") or s.startswith("_GPU_"):
            continue
        if s.startswith("_agc."):
            helpers.add(s)
        else:
            visible.add(s)
    return helpers, visible, 0


class Inventory:
    def __init__(self, manifest: dict, limits: dict, budget: Budget):
        self.manifest = manifest
        self.limits = limits
        self.budget = budget
        self.frameworks = OrderedDict()
        for fw in SYSTEM_FRAMEWORK_ROOTS:
            self.frameworks[fw] = self._new_fw()
        self.global_seen = {
            "slice_sha": set(), "module_sha": set(), "entry_key": set(),
            "helper_sha": set(), "visible_sha": set(), "embedded_sha": set(),
        }
        self.global_counts = {
            "containers_unique": 0, "container_parse_failures": Counter(),
            "slices_total": 0, "slices_unique": 0, "slices_duplicate_excluded": 0,
            "slices_mtlb": 0, "slices_compiled_macho": 0, "slices_unknown": 0,
            "modules_occurrences": 0, "modules_unique": 0, "modules_duplicate_occurrences": 0,
            "modules_unique_bytes": 0,
            "entries_occurrences": 0, "entries_unique": 0, "entries_duplicate_excluded": 0,
            "entries_valid_wrapper": 0, "entries_invalid_wrapper": 0,
            "entries_unmapped_type": 0, "entries_mapped_type": 0, "entries_oversize": 0,
            "entry_types": Counter(),
            "metadata_entries_without_bitcode": 0,
            "compiled_macho_slices": 0,
            "modules_occurrences_top": 0, "modules_occurrences_embedded": 0,
            "modules_unique_top": 0, "modules_unique_embedded": 0,
            "modules_duplicate_occurrences_top": 0,
            "modules_duplicate_occurrences_embedded": 0,
            "entries_occurrences_top": 0, "entries_occurrences_embedded": 0,
            "entries_unique_top": 0, "entries_unique_embedded": 0,
            "entries_duplicate_excluded_top": 0, "entries_duplicate_excluded_embedded": 0,
            "embedded_mtlb_occurrences": 0, "embedded_mtlb_unique": 0,
            "embedded_mtlb_duplicate_excluded": 0,
            "embedded_metadata_only_mtlb_unique": 0,
            "embedded_metadata_only_entries_occurrences": 0,
            "embedded_bitcode_mtlb_unique": 0,
            "embedded_parse_failures": Counter(),
            "helper_symbols_occurrences": 0, "helper_symbols_unique": 0,
            "visible_symbols_occurrences": 0, "visible_symbols_unique": 0,
            "visible_sections_unparsed": 0,
            "section_size_limit_skipped": 0,
            "read_budget_exhausted": 0,
        }
        self.entries: list[dict] = []
        self.slices_seen = 0

    @staticmethod
    def _new_fw() -> dict:
        return {
            "status": "ok", "containers_unique": 0, "container_parse_failures": Counter(),
            "slices_total": 0, "slices_unique": 0, "slices_duplicate_excluded": 0,
            "slices_mtlb": 0, "slices_compiled_macho": 0, "slices_unknown": 0,
            "modules_occurrences": 0, "modules_unique": 0, "modules_duplicate_occurrences": 0,
            "modules_unique_bytes": 0,
            "entries_occurrences": 0, "entries_unique": 0, "entries_duplicate_excluded": 0,
            "entries_valid_wrapper": 0, "entries_invalid_wrapper": 0,
            "entries_unmapped_type": 0, "entries_mapped_type": 0, "entries_oversize": 0,
            "entry_types": Counter(), "metadata_entries_without_bitcode": 0,
            "compiled_macho_slices": 0,
            "modules_occurrences_top": 0, "modules_occurrences_embedded": 0,
            "modules_unique_top": 0, "modules_unique_embedded": 0,
            "modules_duplicate_occurrences_top": 0,
            "modules_duplicate_occurrences_embedded": 0,
            "entries_occurrences_top": 0, "entries_occurrences_embedded": 0,
            "entries_unique_top": 0, "entries_unique_embedded": 0,
            "entries_duplicate_excluded_top": 0, "entries_duplicate_excluded_embedded": 0,
            "embedded_mtlb_occurrences": 0, "embedded_mtlb_unique": 0,
            "embedded_mtlb_duplicate_excluded": 0,
            "embedded_metadata_only_mtlb_unique": 0,
            "embedded_metadata_only_entries_occurrences": 0,
            "embedded_bitcode_mtlb_unique": 0,
            "embedded_parse_failures": Counter(),
            "helper_symbols_unique": 0, "helper_symbols_occurrences": 0,
            "visible_symbols_unique": 0, "visible_symbols_occurrences": 0,
            "visible_sections_unparsed": 0, "section_size_limit_skipped": 0,
            "read_budget_exhausted": 0,
            "entry_indices": [],
        }

    def _inc(self, fw: str, key: str, n: int = 1):
        self.frameworks[fw][key] += n
        if key in self.global_counts and not isinstance(self.global_counts[key], Counter):
            self.global_counts[key] += n

    def _inc_counter(self, fw: str, key: str, reason: str, n: int = 1):
        self.frameworks[fw][key][reason] += n
        self.global_counts[key][reason] += n

    def _fw_helpers(self, fw: str) -> set:
        if "_helper_set" not in self.frameworks[fw]:
            self.frameworks[fw]["_helper_set"] = set()
            self.frameworks[fw]["_visible_set"] = set()
        return self.frameworks[fw]["_helper_set"]

    def _fw_visible(self, fw: str) -> set:
        self._fw_helpers(fw)
        return self.frameworks[fw]["_visible_set"]


# ---------------------------------------------------------------------------
# Container inventory
# ---------------------------------------------------------------------------

def _entry_name_bytes(raw: bytes) -> tuple[str | None, str | None]:
    try:
        name = raw.decode("utf-8")
    except UnicodeDecodeError:
        return None, "entry_name_invalid_utf8"
    if len(name) == 0 or len(name) > 512:
        return None, "entry_name_invalid_length"
    if any(ord(c) < 32 or ord(c) >= 127 for c in name):
        return None, "entry_name_nonprintable"
    return name, None


def _process_mtlb_entries(inv: Inventory, fw: str, container: dict, meta: dict,
                          origin: str, slice_idx: int, total_len: int,
                          read_at, hash_raw, abs_base: int) -> None:
    """Shared metadata-entry -> validated AIR wrapper/bitstream processor.

    `origin` is "mtlb_slice" (top-level MTLB container/slice) or
    "embedded_metallib" (bitcode-bearing MTLB inside a compiled Mach-O
    __metallib section). Both use the same content-dedupe keys.
    """
    limits = inv.limits
    base = meta["bitcode_base"]
    wrapper_cache: dict[tuple[int, int], str] = {}
    tag = "top" if origin == "mtlb_slice" else "embedded"
    for ent in meta["entries"]:
        q2 = ent["offt2"]
        if q2 == 0xFFFFFFFFFFFFFFFF:
            inv._inc(fw, "metadata_entries_without_bitcode")
            continue
        inv._inc(fw, "entries_occurrences")
        inv._inc(fw, f"entries_occurrences_{tag}")
        etype = ent["type"]
        name, name_err = _entry_name_bytes(ent["name_bytes"])
        w_start = base + q2
        wrapper_info = {"ok": False, "reason": None, "wrapper_bytes": 0,
                        "air_bytes": 0, "air_sha": None}
        if base == 0 or w_start < 0x60 or w_start + 20 > total_len:
            wrapper_info["reason"] = "wrapper_bounds"
        else:
            try:
                wh = read_at(w_start, 20)
                magic, ver, woff, wsize, _cpu = struct.unpack("<IIIII", wh)
                if magic != 0x0B17C0DE:
                    wrapper_info["reason"] = "wrapper_bad_magic"
                elif ver != 0:
                    wrapper_info["reason"] = "wrapper_bad_version"
                elif woff < 20 or wsize < 4:
                    wrapper_info["reason"] = "wrapper_bad_bounds"
                elif w_start + woff + wsize > total_len:
                    wrapper_info["reason"] = "wrapper_truncated"
                else:
                    raw_off_rel = w_start + woff
                    blob_len = woff + wsize
                    if read_at(raw_off_rel, 4) != b"BC\xc0\xde":
                        wrapper_info["reason"] = "wrapper_not_raw_air"
                    else:
                        cache_key = (raw_off_rel, wsize)
                        if cache_key in wrapper_cache:
                            air_sha = wrapper_cache[cache_key]
                        else:
                            air_sha, _abs_raw = hash_raw(raw_off_rel, wsize)
                            wrapper_cache[cache_key] = air_sha
                        wrapper_info.update({
                            "ok": True, "reason": None, "wrapper_bytes": blob_len,
                            "air_bytes": wsize, "air_sha": air_sha,
                        })
            except ParseError as exc:
                wrapper_info["reason"] = f"wrapper_{exc.reason}"
            except BudgetExceeded:
                wrapper_info["reason"] = "read_budget_exhausted"

        if wrapper_info["ok"] and (name is None or name_err):
            wrapper_info["ok"] = False
            wrapper_info["reason"] = name_err or "entry_name_invalid"

        key = None
        if wrapper_info["ok"]:
            key = (wrapper_info["air_sha"], ent["name_bytes"], etype)
        else:
            key = ("invalid", origin, container["index"], abs_base, ent["index"])

        if wrapper_info["ok"]:
            mod_seen = wrapper_info["air_sha"] in inv.global_seen["module_sha"]
            inv._inc(fw, "modules_occurrences")
            inv._inc(fw, f"modules_occurrences_{tag}")
            if not mod_seen:
                inv.global_seen["module_sha"].add(wrapper_info["air_sha"])
                inv._inc(fw, "modules_unique")
                inv._inc(fw, f"modules_unique_{tag}")
                inv._inc(fw, "modules_unique_bytes", wrapper_info["air_bytes"])
            else:
                inv._inc(fw, "modules_duplicate_occurrences")
                inv._inc(fw, f"modules_duplicate_occurrences_{tag}")
        else:
            inv._inc(fw, "entries_invalid_wrapper")
            inv._inc_counter(fw, "container_parse_failures", f"entry_{wrapper_info['reason']}")

        duplicate = key in inv.global_seen["entry_key"]
        if duplicate:
            inv._inc(fw, "entries_duplicate_excluded")
            inv._inc(fw, f"entries_duplicate_excluded_{tag}")
            continue
        inv.global_seen["entry_key"].add(key)

        inv._inc(fw, "entries_unique")
        inv._inc(fw, f"entries_unique_{tag}")
        inv.frameworks[fw]["entry_types"][etype] += 1
        inv.global_counts["entry_types"][etype] += 1
        mapped = etype in TYPE_TO_STAGE
        oversize = wrapper_info["ok"] and wrapper_info["wrapper_bytes"] > limits["max_entry_bytes"]
        if wrapper_info["ok"]:
            inv._inc(fw, "entries_valid_wrapper")
            if mapped:
                inv._inc(fw, "entries_mapped_type")
            else:
                inv._inc(fw, "entries_unmapped_type")
            if oversize:
                inv._inc(fw, "entries_oversize")

        entry = {
            "framework": fw,
            "container_index": container["index"],
            "slice_index": slice_idx,
            "entry_index": ent["index"],
            "origin": origin,
            "entry_type": etype,
            "mapped": mapped,
            "stage": TYPE_TO_STAGE.get(etype),
            "name": name,
            "name_bytes": ent["name_bytes"],
            "wrapper_ok": wrapper_info["ok"],
            "wrapper_reason": wrapper_info["reason"],
            "wrapper_bytes": wrapper_info["wrapper_bytes"],
            "air_bytes": wrapper_info["air_bytes"],
            "air_sha": wrapper_info["air_sha"],
            "abs_offset": abs_base + w_start if wrapper_info["ok"] else None,
            "oversize": oversize,
            "container_path": container["path"],
        }
        inv.entries.append(entry)
        inv.frameworks[fw]["entry_indices"].append(len(inv.entries) - 1)


def _process_mtlb_slice(inv: Inventory, fw: str, container: dict, fd: int,
                        slice_abs: int, slice_len: int, slice_sha: str | None,
                        slice_idx: int) -> None:
    limits = inv.limits
    budget = inv.budget

    def read_at(off: int, ln: int) -> bytes:
        return pread_exact(fd, slice_abs + off, ln, budget)

    try:
        meta = parse_mtlb_records(read_at, slice_len, limits)
    except ParseError as exc:
        inv._inc_counter(fw, "container_parse_failures", exc.reason)
        return
    except BudgetExceeded:
        inv._inc(fw, "read_budget_exhausted")
        return

    def hash_raw(off: int, ln: int) -> tuple[str, int]:
        digest, _ = hash_range(fd, slice_abs + off, ln, budget, limits["chunk_bytes"])
        return digest, slice_abs + off

    _process_mtlb_entries(inv, fw, container, meta, "mtlb_slice", slice_idx,
                          slice_len, read_at, hash_raw, slice_abs)


def _process_embedded_metallib(inv: Inventory, fw: str, container: dict,
                               slice_abs: int, sec_off: int, data: bytes) -> None:
    limits = inv.limits
    pos = 0
    while True:
        j = data.find(b"MTLB", pos)
        if j < 0:
            break
        if j + 0x60 > len(data):
            break
        try:
            fsz = _u64(data, j + 0x10)
        except struct.error:
            break
        if fsz < 0x60 or j + fsz > len(data):
            inv._inc_counter(fw, "embedded_parse_failures", "embedded_mtlb_bounds")
            pos = j + 4
            continue
        emb = data[j:j + fsz]
        emb_hash = sha256_bytes(emb)
        inv._inc(fw, "embedded_mtlb_occurrences")
        if emb_hash in inv.global_seen["embedded_sha"]:
            inv._inc(fw, "embedded_mtlb_duplicate_excluded")
            pos = j + fsz
            continue
        inv.global_seen["embedded_sha"].add(emb_hash)
        inv._inc(fw, "embedded_mtlb_unique")
        try:
            meta = parse_mtlb_records(lambda off, ln: emb[off:off + ln], len(emb), limits)
        except ParseError as exc:
            inv._inc_counter(fw, "embedded_parse_failures", exc.reason)
            pos = j + fsz
            continue
        has_bitcode = any(ent["offt2"] != 0xFFFFFFFFFFFFFFFF for ent in meta["entries"])
        if not has_bitcode:
            inv._inc(fw, "embedded_metadata_only_mtlb_unique")
            inv._inc(fw, "embedded_metadata_only_entries_occurrences", len(meta["entries"]))
        else:
            inv._inc(fw, "embedded_bitcode_mtlb_unique")
            abs_base = slice_abs + sec_off + j

            def read_at(off: int, ln: int) -> bytes:
                if off < 0 or off + ln > len(emb):
                    raise ParseError("embedded_short_read")
                return emb[off:off + ln]

            def hash_raw(off: int, ln: int) -> tuple[str, int]:
                if off < 0 or off + ln > len(emb):
                    raise ParseError("embedded_short_read")
                return sha256_bytes(emb[off:off + ln]), abs_base + off

            _process_mtlb_entries(inv, fw, container, meta, "embedded_metallib",
                                  -1, len(emb), read_at, hash_raw, abs_base)
        pos = j + fsz


def _process_compiled_macho_slice(inv: Inventory, fw: str, container: dict, fd: int,
                                  slice_abs: int, slice_len: int) -> None:
    limits = inv.limits
    budget = inv.budget

    def read_at(off: int, ln: int) -> bytes:
        return pread_exact(fd, slice_abs + off, ln, budget)

    inv._inc(fw, "compiled_macho_slices")
    try:
        parsed = parse_macho_sections(read_at, slice_len, limits)
    except ParseError as exc:
        inv._inc_counter(fw, "container_parse_failures", f"macho_{exc.reason}")
        return
    except BudgetExceeded:
        inv._inc(fw, "read_budget_exhausted")
        return
    sections = parsed["sections"]

    if "__metallib" in sections:
        for sec in sections["__metallib"]:
            try:
                data = _scan_bounded(read_at, sec["offset"], sec["size"], limits)
            except ParseError as exc:
                if exc.reason == "section_size_limit":
                    inv._inc(fw, "section_size_limit_skipped")
                else:
                    inv._inc_counter(fw, "container_parse_failures", f"metallib_{exc.reason}")
                continue
            except BudgetExceeded:
                inv._inc(fw, "read_budget_exhausted")
                continue
            _process_embedded_metallib(inv, fw, container, slice_abs, sec["offset"], data)

    if "__visible" in sections:
        for sec in sections["__visible"]:
            try:
                vis = _scan_bounded(read_at, sec["offset"], sec["size"], limits)
            except ParseError as exc:
                if exc.reason == "section_size_limit":
                    inv._inc(fw, "section_size_limit_skipped")
                else:
                    inv._inc_counter(fw, "container_parse_failures", f"visible_{exc.reason}")
                continue
            except BudgetExceeded:
                inv._inc(fw, "read_budget_exhausted")
                continue
            helpers, visible, objs = parse_visible_section(vis)
            if objs == 0:
                inv._inc(fw, "visible_sections_unparsed")
            for tok in helpers:
                inv._inc(fw, "helper_symbols_occurrences")
                th = sha256_bytes(tok.encode("utf-8"))
                if th not in inv.global_seen["helper_sha"]:
                    inv.global_seen["helper_sha"].add(th)
                    inv._inc(fw, "helper_symbols_unique")
            for tok in visible:
                inv._inc(fw, "visible_symbols_occurrences")
                th = sha256_bytes(tok.encode("utf-8"))
                if th not in inv.global_seen["visible_sha"]:
                    inv.global_seen["visible_sha"].add(th)
                    inv._inc(fw, "visible_symbols_unique")


def inventory_container(inv: Inventory, container: dict) -> None:
    fw = container["framework"]
    limits = inv.limits
    budget = inv.budget
    inv._inc(fw, "containers_unique")
    path = container["path"]
    size = container["size"]
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError:
        inv._inc_counter(fw, "container_parse_failures", "input_open_failed")
        return
    try:
        head = pread_exact(fd, 0, min(8, size), budget) if size else b""
        if head[:4] == b"MTLB":
            raw_slices = [{"offset": 0, "size": size, "kind_hint": "mtlb", "sha256": container["sha256"]}]
        elif head[:4] == b"\xca\xfe\xba\xbe":
            if len(head) < 8:
                inv._inc_counter(fw, "container_parse_failures", "fat_header_truncated")
                return
            nfat = struct.unpack_from(">I", head, 4)[0]
            if nfat == 0 or nfat > limits["max_slices"]:
                inv._inc_counter(fw, "container_parse_failures", "fat_slice_count_limit")
                return
            if 8 + nfat * 20 > size:
                inv._inc_counter(fw, "container_parse_failures", "fat_header_truncated")
                return
            table = pread_exact(fd, 8, nfat * 20, budget)
            raw_slices = []
            prev_end = 8 + nfat * 20
            for i in range(nfat):
                cputype, cpusub, off, ssz, align = struct.unpack_from(">IIIII", table, i * 20)
                if ssz == 0 or off < 8 + nfat * 20 or off + ssz > size:
                    inv._inc_counter(fw, "container_parse_failures", "fat_slice_out_of_bounds")
                    return
                raw_slices.append({"offset": off, "size": ssz, "cpu_type": cputype,
                                   "cpu_subtype": cpusub, "align": align, "sha256": None})
                prev_end = max(prev_end, off + ssz)
            # overlap check (small nfat)
            ordered = sorted((s["offset"], s["size"]) for s in raw_slices)
            for a, b in zip(ordered, ordered[1:]):
                if a[0] + a[1] > b[0]:
                    inv._inc_counter(fw, "container_parse_failures", "fat_slice_overlap")
                    return
        else:
            inv._inc_counter(fw, "container_parse_failures", "unsupported_container_magic")
            return

        for sidx, sl in enumerate(raw_slices):
            if inv.slices_seen >= limits["max_slices"]:
                inv._inc_counter(fw, "container_parse_failures", "max_slices_limit")
                break
            inv.slices_seen += 1
            inv._inc(fw, "slices_total")
            inv.global_counts["slices_total"] += 1
            s_abs = sl["offset"]
            s_len = sl["size"]
            s_sha = sl.get("sha256")
            if s_sha is None:
                try:
                    s_sha, _ = hash_range(fd, s_abs, s_len, budget, limits["chunk_bytes"])
                except BudgetExceeded:
                    inv._inc(fw, "read_budget_exhausted")
                    continue
            if s_sha in inv.global_seen["slice_sha"]:
                inv._inc(fw, "slices_duplicate_excluded")
                continue
            inv.global_seen["slice_sha"].add(s_sha)
            inv._inc(fw, "slices_unique")
            magic = b""
            if s_len >= 4:
                try:
                    magic = pread_exact(fd, s_abs, 4, budget)
                except (BudgetExceeded, ParseError):
                    magic = b""
            if magic == b"MTLB":
                inv._inc(fw, "slices_mtlb")
                _process_mtlb_slice(inv, fw, container, fd, s_abs, s_len, s_sha, sidx)
            elif magic == b"\xcf\xfa\xed\xfe":
                inv._inc(fw, "slices_compiled_macho")
                _process_compiled_macho_slice(inv, fw, container, fd, s_abs, s_len)
            else:
                inv._inc(fw, "slices_unknown")
                inv._inc_counter(fw, "container_parse_failures", "unknown_slice_magic")
    except BudgetExceeded:
        inv._inc(fw, "read_budget_exhausted")
    except ParseError as exc:
        inv._inc_counter(fw, "container_parse_failures", exc.reason)
    finally:
        os.close(fd)


# ---------------------------------------------------------------------------
# Sampling and probe orchestration
# ---------------------------------------------------------------------------

def even_sample(items: list, cap: int) -> list:
    n = len(items)
    if cap <= 0 or n == 0:
        return []
    if n <= cap:
        return list(items)
    if cap == 1:
        return [items[0]]
    idxs = sorted(set(round(i * (n - 1) / (cap - 1)) for i in range(cap)))
    return [items[i] for i in idxs]


def select_samples(inv: Inventory, limits: dict) -> dict[str, list[int]]:
    """Deterministic bounded sampling of mapped, valid, non-oversize entries per framework."""
    selected: dict[str, list[int]] = OrderedDict()
    for fw in SYSTEM_FRAMEWORK_ROOTS:
        pairs = []
        for i in inv.frameworks[fw]["entry_indices"]:
            e = inv.entries[i]
            if e["wrapper_ok"] and e["mapped"] and not e["oversize"] and \
               e["name"] is not None and len(e["name"]) <= 63:
                pairs.append(i)
        selected[fw] = even_sample(pairs, int(limits["max_entries_per_framework"]))
    total_cap = int(limits["max_entries_total"])
    total = sum(len(v) for v in selected.values())
    if total > total_cap:
        cursors = {fw: 0 for fw in selected}
        trimmed: dict[str, list[int]] = {fw: [] for fw in selected}
        remaining = total_cap
        while remaining > 0:
            progressed = False
            for fw in selected:
                if remaining <= 0:
                    break
                if cursors[fw] < len(selected[fw]):
                    trimmed[fw].append(selected[fw][cursors[fw]])
                    cursors[fw] += 1
                    remaining -= 1
                    progressed = True
            if not progressed:
                break
        selected = trimmed
    return selected


def _clean_probe_env() -> dict:
    return {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}


def run_probe(probe_cmd: list[str], entry: dict, stage: str, cache_dir: str,
              dylib: str | None, limits: dict, timeout: float) -> dict:
    """Run one bounded probe subprocess. Never logs entry names or paths."""
    duration = max(0.05, min(float(timeout), float(limits["timeout_per_entry_sec"])))
    cmd = list(probe_cmd) + [
        "--input", entry["container_path"],
        "--offset", str(entry["abs_offset"]),
        "--length", str(entry["wrapper_bytes"]),
        "--stage", stage,
        "--entry", entry["name"],
        "--cache-dir", cache_dir,
        "--dylib", dylib or "",
        "--max-bytes", str(int(limits["max_entry_bytes"])),
        "--mem-mb", str(int(limits["memory_limit_mb"])),
    ]
    try:
        proc = subprocess.run(
            cmd, cwd=str(ROOT), env=_clean_probe_env(),
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            timeout=duration,
        )
    except subprocess.TimeoutExpired:
        return {"_probe_error": "probe_timeout"}
    except OSError:
        return {"_probe_error": "probe_spawn_failed"}
    rc = proc.returncode
    line = ""
    for ln in reversed(proc.stdout.splitlines()):
        if ln.strip():
            line = ln.strip()
            break
    payload = None
    if line:
        try:
            payload = json.loads(line)
        except json.JSONDecodeError:
            payload = None
    if rc != 0:
        if isinstance(payload, dict) and payload.get("schema") == PROBE_SCHEMA and \
           payload.get("mode") == "request":
            payload["_probe_nonzero_rc"] = rc
            return payload
        if rc < 0:
            return {"_probe_error": f"probe_abnormal_signal:{-rc}"}
        return {"_probe_error": f"probe_abnormal_exit:{rc}"}
    if not line:
        return {"_probe_error": "probe_empty_output"}
    if payload is None:
        return {"_probe_error": "probe_bad_output"}
    if not isinstance(payload, dict) or payload.get("schema") != PROBE_SCHEMA or \
       payload.get("mode") != "request":
        return {"_probe_error": "probe_bad_schema"}
    return payload


def decode_failure_reason(py: dict) -> str:
    gw = py.get("gw_status")
    gw_name = GATEWAY_STATUS_NAMES.get(gw, py.get("gw_status_name") or "unknown_gateway_error")
    if gw == -4:
        code = py.get("decode_status")
        name = DECODE_STATUS_NAMES.get(code, py.get("decode_status_name") or "unknown_decode_error")
        reason = f"decode_{name}"
        blk = py.get("decode_block_id")
        rec = py.get("decode_record_code")
        if isinstance(blk, int) and blk != 0xFFFFFFFF:
            reason += f":block={blk}"
        if isinstance(rec, int) and rec != 0xFFFFFFFF:
            reason += f":record={rec}"
        return reason
    if gw == -5:
        gr = py.get("guard_reason")
        return "guard_" + GUARD_REASON_NAMES.get(gr, py.get("guard_reason_name") or "other")
    return f"gateway_{gw_name}"


def summarize_probe(entry: dict, stage: str, py: dict) -> dict:
    """Normalize one probe result into stage outcomes + security violations."""
    out = {
        "entry_index": None, "stage": stage,
        "decode_attempted": 1, "decode_ok": False, "decode_reason": None,
        "nir_attempted": 0, "nir_ok": False, "nir_reason": None,
        "aco_attempted": 0, "aco_ok": False, "aco_reason": None,
        "isa_bytes": 0, "instructions": 0, "wave_size": 0, "endpgm_ok": False,
        "probe_error": None, "security_violations": [],
        "forbidden_calls": 0, "dlopen_bad": 0, "consistency_ok": True,
    }
    if "_probe_error" in py:
        out["probe_error"] = py["_probe_error"]
        out["decode_reason"] = py["_probe_error"]
        return out
    forbidden = int(py.get("forbidden_calls", 0) or 0)
    dlopen_bad = int(py.get("dlopen_bad", 0) or 0) + int(py.get("direct_dlopen_bad", 0) or 0)
    out["forbidden_calls"] = forbidden
    out["dlopen_bad"] = dlopen_bad
    if forbidden != 0:
        out["security_violations"].append("forbidden_call_count")
    if dlopen_bad != 0:
        out["security_violations"].append("dlopen_bad_count")
    if not py.get("env_clean", 0):
        out["security_violations"].append("legacy_env_present")
    if not py.get("cache_dir_ok", 0):
        out["security_violations"].append("cache_dir_invalid")
    if not py.get("consistency_ok", 1):
        out["security_violations"].append("strict_vs_direct_inconsistency")
    if int(py.get("_probe_nonzero_rc", 0) or 0) != 0 and not out["security_violations"]:
        out["security_violations"].append("probe_nonzero_exit")
    out["consistency_ok"] = bool(py.get("consistency_ok", 1))
    if py.get("decode_ok"):
        out["decode_ok"] = True
        out["nir_attempted"] = 1
        out["nir_ok"] = bool(py.get("nir_ok"))
        out["nir_reason"] = "ok" if out["nir_ok"] else (py.get("nir_reason") or "nir_failed")
        if out["nir_ok"]:
            out["aco_attempted"] = 1
            out["aco_ok"] = bool(py.get("aco_ok"))
            out["aco_reason"] = "ok" if out["aco_ok"] else (py.get("aco_reason") or "aco_failed")
            out["isa_bytes"] = int(py.get("isa_bytes", 0) or 0)
            out["instructions"] = int(py.get("instructions", 0) or 0)
            out["wave_size"] = int(py.get("wave_size", 0) or 0)
            out["endpgm_ok"] = bool(py.get("endpgm_ok"))
            if out["aco_ok"] and not (out["isa_bytes"] > 0 and out["endpgm_ok"] and out["wave_size"] == 32):
                out["aco_ok"] = False
                out["aco_reason"] = "isa_sanity_gate"
        else:
            out["aco_reason"] = "not_attempted"
    else:
        out["decode_reason"] = decode_failure_reason(py)
    return out


# ---------------------------------------------------------------------------
# Dependency assessment and artifact audit
# ---------------------------------------------------------------------------

def audit_artifact(path: pathlib.Path, kind: str) -> dict:
    res = {
        "present": path.is_file(), "kind": kind,
        "dependencies_system_only": None, "dependency_basenames": [],
        "forbidden_dependency_matches": 0,
        "undefined_symbol_count": 0, "forbidden_undefined_matches": 0,
        "exported_symbol_count": 0, "exports_exact": None,
        "audit_ok": False,
    }
    if not res["present"]:
        return res
    otool = shutil.which("otool") or "/usr/bin/otool"
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = subprocess.run([otool, "-L", str(path)], text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    deps = []
    for line in proc.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    forbidden = 0
    forbidden_categories = {"metal2vulkan": 0, "vulkan_turnip_radv": 0, "libllvm": 0}
    system_only = True
    basenames = []
    for dep in deps:
        base = os.path.basename(dep)
        if dep.startswith("@rpath/") and base == path.name:
            continue  # own install name for dylibs
        basenames.append(base)
        if not (dep.startswith("/usr/lib/") or dep.startswith("/System/Library/")):
            system_only = False
        dl = dep.lower()
        hit = any(tok in dl for tok in FORBIDDEN_DEP_SUBSTRINGS)
        if hit:
            forbidden += 1
            if "metal2vulkan" in dl:
                forbidden_categories["metal2vulkan"] += 1
            if any(tok in dl for tok in ("vulkan", "radeon", "turnip", "libnvk")):
                forbidden_categories["vulkan_turnip_radv"] += 1
            if "llvm" in dl:
                forbidden_categories["libllvm"] += 1
    res["dependency_basenames"] = sorted(set(basenames))
    res["dependencies_system_only"] = system_only
    res["forbidden_dependency_matches"] = forbidden
    res["forbidden_dependency_categories"] = forbidden_categories

    proc = subprocess.run([nm, "-u", str(path)], text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    undef = []
    for line in proc.stdout.splitlines():
        toks = line.split()
        if toks:
            sym = toks[-1]
            if sym.startswith("_"):
                undef.append(sym)
    bad_syms = [s for s in undef if FORBIDDEN_SYMBOL_RE.search(s)]
    res["undefined_symbol_count"] = len(undef)
    res["forbidden_undefined_matches"] = len(bad_syms)
    sym_categories = {"metal2vulkan": 0, "vulkan_turnip_radv": 0, "libllvm": 0}
    for sym in bad_syms:
        sl = sym.lower()
        if "metal2vulkan" in sl:
            sym_categories["metal2vulkan"] += 1
        if any(tok in sl for tok in ("vulkan", "radeon", "turnip")) or re.search(r"_?vk[a-z]?[A-Z]|_vk", sym):
            sym_categories["vulkan_turnip_radv"] += 1
        if "llvm" in sl:
            sym_categories["libllvm"] += 1
    res["forbidden_undefined_categories"] = sym_categories

    proc = subprocess.run([nm, "-gU", str(path)], text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    exports = set()
    for line in proc.stdout.splitlines():
        toks = line.split()
        if len(toks) >= 3 and toks[-2] in ("T", "t", "D", "d", "S", "s", "B", "b"):
            exports.add(toks[-1])
    res["exported_symbol_count"] = len(exports)
    if kind == "gateway":
        res["exports_exact"] = exports == EXPECTED_GATEWAY_EXPORTS
    elif kind == "nir_aco":
        res["exports_exact"] = exports == EXPECTED_NIR_EXPORTS
    res["audit_ok"] = bool(
        system_only and forbidden == 0 and not bad_syms and
        (res["exports_exact"] is not False)
    )
    return res


def _mesa_libs_present(mesa_dir: str | None, mesa_build: str | None) -> tuple[bool, str]:
    if not mesa_dir or not mesa_build:
        return False, "mesa_env_unset"
    b = pathlib.Path(mesa_build)
    needed = [
        "src/compiler/nir/libnir.a", "src/compiler/libcompiler.a",
        "src/amd/compiler/libaco.a", "src/amd/common/libamd_common.a",
        "src/amd/addrlib/libaddrlib.a", "src/util/libmesa_util.a",
        "src/util/blake3/libblake3.a", "src/c11/impl/libmesa_util_c11.a",
    ]
    for rel in needed:
        if not (b / rel).is_file():
            return False, "mesa_static_libraries_missing"
    return True, "ok"


def assess_dependencies(build: bool, limits: dict, mesa_env: dict | None,
                        cache_dir: str) -> dict:
    mesa_env = mesa_env if mesa_env is not None else dict(os.environ)
    mesa_dir = mesa_env.get("MESA_DIR") or ""
    mesa_build = mesa_env.get("MESA_BUILD") or ""
    deps = {
        "gateway": {"status": "unavailable", "reason": "not_built"},
        "nir_aco": {"status": "unavailable", "reason": "not_built"},
        "strict_compile_entry": "nvmtl_air_strict_compile_expected",
        "artifacts": {},
        "selfcheck": {},
        "probe_binary": str(PROBE_BIN),
        "dylib_path": str(NIR_DYLIB),
        "build": {"attempted": False, "ok": None},
        "security_violations": [],
    }
    env = dict(mesa_env)
    env["MESA_DIR"] = mesa_dir
    env["MESA_BUILD"] = mesa_build
    if build:
        deps["build"]["attempted"] = True
        try:
            proc = subprocess.run(
                ["sh", str(BUILD_SCRIPT), str(BUILD_DIR)],
                cwd=str(ROOT), env=env, text=True,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120,
            )
            deps["build"]["ok"] = proc.returncode == 0
            if proc.returncode != 0:
                deps["build"]["error"] = f"build_rc_{proc.returncode}"
        except (OSError, subprocess.TimeoutExpired) as exc:
            deps["build"]["ok"] = False
            deps["build"]["error"] = "build_timeout_or_oserror"

    gateway_ok = PROBE_BIN.is_file() and GATEWAY_DYLIB.is_file()
    if gateway_ok:
        gw_audit = audit_artifact(GATEWAY_DYLIB, "gateway")
        pr_audit = audit_artifact(PROBE_BIN, "probe")
        deps["artifacts"]["gateway"] = gw_audit
        deps["artifacts"]["probe"] = pr_audit
        if not gw_audit["audit_ok"] or not pr_audit["audit_ok"]:
            deps["gateway"] = {"status": "unavailable", "reason": "artifact_audit_failed"}
            deps["security_violations"].append("gateway_or_probe_artifact_audit_failed")
        else:
            deps["gateway"] = {"status": "available", "reason": "ok"}
    else:
        deps["gateway"] = {"status": "unavailable",
                           "reason": "missing_probe_or_gateway_artifact"}

    libs_ok, libs_reason = _mesa_libs_present(mesa_dir, mesa_build)
    if NIR_DYLIB.is_file() and libs_ok:
        nir_audit = audit_artifact(NIR_DYLIB, "nir_aco")
        deps["artifacts"]["nir_aco"] = nir_audit
        if not nir_audit["audit_ok"]:
            deps["nir_aco"] = {"status": "unavailable", "reason": "nir_artifact_audit_failed"}
            deps["security_violations"].append("nir_artifact_audit_failed")
        elif not PROBE_BIN.is_file():
            deps["nir_aco"] = {"status": "unavailable", "reason": "missing_probe_binary"}
        else:
            try:
                proc = subprocess.run(
                    [str(PROBE_BIN), "--selfcheck", "--dylib", str(NIR_DYLIB),
                     "--cache-dir", cache_dir],
                    cwd=str(ROOT), env=_clean_probe_env(), text=True,
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
                )
                payload = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.stdout.strip() else None
            except (OSError, subprocess.TimeoutExpired, json.JSONDecodeError, IndexError):
                payload = None
            if not isinstance(payload, dict) or payload.get("schema") != PROBE_SCHEMA or \
               payload.get("mode") != "selfcheck":
                deps["nir_aco"] = {"status": "unavailable", "reason": "selfcheck_failed"}
            else:
                deps["selfcheck"] = payload
                if int(payload.get("forbidden_calls", 1)) != 0 or \
                   int(payload.get("dlopen_bad", 1)) != 0 or \
                   not payload.get("dylib_loaded") or payload.get("dylib_exports_found") != 6 or \
                   payload.get("dylib_abi_version") != 1 or \
                   payload.get("dylib_graphics_abi_version") != 2:
                    deps["nir_aco"] = {"status": "unavailable", "reason": "selfcheck_rejected"}
                    deps["security_violations"].append("nir_selfcheck_failed")
                else:
                    deps["nir_aco"] = {"status": "available", "reason": "ok"}
    else:
        deps["nir_aco"] = {"status": "unavailable", "reason": libs_reason if not libs_ok
                           else "missing_nir_dylib"}
        # Still collect strict gateway/decoder evidence without loading a dylib.
        if PROBE_BIN.is_file():
            try:
                proc = subprocess.run(
                    [str(PROBE_BIN), "--selfcheck",
                     "--dylib", str(BUILD_DIR / "unavailable" / "libnullarc_air_nir.dylib"),
                     "--cache-dir", cache_dir],
                    cwd=str(ROOT), env=_clean_probe_env(), text=True,
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
                )
                payload = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.stdout.strip() else None
                if isinstance(payload, dict) and payload.get("schema") == PROBE_SCHEMA:
                    deps["selfcheck"] = payload
            except (OSError, subprocess.TimeoutExpired, json.JSONDecodeError, IndexError):
                pass

    # Consolidated dependency evidence (no host paths).
    forbidden_dep = sum(a.get("forbidden_dependency_matches", 0)
                        for a in deps["artifacts"].values())
    forbidden_undef = sum(a.get("forbidden_undefined_matches", 0)
                          for a in deps["artifacts"].values())
    cat_dep = {"metal2vulkan": 0, "vulkan_turnip_radv": 0, "libllvm": 0}
    cat_sym = {"metal2vulkan": 0, "vulkan_turnip_radv": 0, "libllvm": 0}
    for a in deps["artifacts"].values():
        for k in cat_dep:
            cat_dep[k] += a.get("forbidden_dependency_categories", {}).get(k, 0)
            cat_sym[k] += a.get("forbidden_undefined_categories", {}).get(k, 0)
    all_system = all(a.get("dependencies_system_only") for a in deps["artifacts"].values()) \
        if deps["artifacts"] else None
    deps["evidence"] = {
        "metal2vulkan_dependency_matches": cat_dep["metal2vulkan"] + cat_sym["metal2vulkan"],
        "vulkan_turnip_radv_dependency_matches": cat_dep["vulkan_turnip_radv"] + cat_sym["vulkan_turnip_radv"],
        "libllvm_dependency_matches": cat_dep["libllvm"] + cat_sym["libllvm"],
        "forbidden_dependency_matches_total": forbidden_dep,
        "forbidden_undefined_matches_total": forbidden_undef,
        "all_audited_artifacts_system_only": all_system,
        "strict_compile_entry": "nvmtl_air_strict_compile_expected",
        "legacy_backend_fallback_paths_executed": 0,
        "probe_dlopen_allowlist": ["libnullarc_air_nir.dylib (exact resolved path) and mainline gateway linked into probe"],
        "forbidden_dlopen_bad_total": 0,
        "strict_gateway_abi_version": deps["selfcheck"].get("gateway_abi_version")
        if deps["selfcheck"] else None,
        "strict_decoder_contract_version": deps["selfcheck"].get("decoder_contract_version")
        if deps["selfcheck"] else None,
        "artifacts": {
            name: {
                "present": a["present"],
                "dependencies_system_only": a["dependencies_system_only"],
                "dependency_basenames": a["dependency_basenames"],
                "forbidden_dependency_matches": a["forbidden_dependency_matches"],
                "forbidden_undefined_matches": a["forbidden_undefined_matches"],
                "exported_symbol_count": a["exported_symbol_count"],
                "exports_exact": a["exports_exact"],
                "audit_ok": a["audit_ok"],
            } for name, a in deps["artifacts"].items()
        },
    }
    return deps


# ---------------------------------------------------------------------------
# Stage aggregation
# ---------------------------------------------------------------------------

def _empty_stage(status: str = "not_attempted") -> dict:
    return {
        "status": status,
        "denominator": 0, "attempted": 0, "success": 0, "failure": 0,
        "unattempted": 0, "success_rate": None,
        "failure_reasons": Counter(), "unattempted_reasons": Counter(),
    }


def _finalize_stage(st: dict) -> dict:
    st = dict(st)
    st["failure_reasons"] = dict(sorted(st["failure_reasons"].items(), key=lambda kv: (-kv[1], kv[0])))
    st["unattempted_reasons"] = dict(sorted(st["unattempted_reasons"].items(), key=lambda kv: (-kv[1], kv[0])))
    if st["status"] == "unavailable":
        st["success_rate"] = None
    else:
        st["success_rate"] = (st["success"] / st["attempted"]) if st["attempted"] > 0 else None
    return st


def aggregate_stages(inv: Inventory, selected: dict[str, list[int]],
                     probe_results: dict[int, dict], deps: dict,
                     skipped_selected: dict[int, str] | None = None) -> tuple[dict, dict]:
    """Aggregate per-framework/global stage statistics with explicit denominator accounting."""
    skipped_selected = skipped_selected or {}
    gateway_available = deps["gateway"]["status"] == "available"
    nir_available = deps["nir_aco"]["status"] == "available"
    global_stages = {name: _empty_stage() for name in MAP_STAGES}
    per_fw = OrderedDict()

    for fw in SYSTEM_FRAMEWORK_ROOTS:
        fw_entries = [inv.entries[i] for i in inv.frameworks[fw]["entry_indices"]]
        if inv.frameworks[fw].get("unavailable_inputs"):
            per_fw[fw] = {
                "status": "unavailable",
                "stages": {name: _finalize_stage(_empty_stage("unavailable")) for name in MAP_STAGES},
            }
            continue
        valid_entries = [e for e in fw_entries if e["wrapper_ok"]]
        invalid_entries = [e for e in fw_entries if not e["wrapper_ok"]]
        unmapped = [e for e in valid_entries if not e["mapped"]]
        mapped = [e for e in valid_entries if e["mapped"]]
        oversize = [e for e in mapped if e["oversize"]]
        name_over = [e for e in mapped if e["name"] is None or len(e["name"]) > 63]
        eligible = [e for e in mapped if not e["oversize"] and e["name"] is not None and len(e["name"]) <= 63]
        sel_indices = selected.get(fw, [])
        attempted_ids = [i for i in sel_indices if i in probe_results]

        stages = {name: _empty_stage() for name in MAP_STAGES}

        # MTLB stage: metadata entry -> valid bounded wrapper/raw AIR extraction
        mt = stages["mtlb"]
        mt["denominator"] = len(fw_entries)
        mt["attempted"] = len(fw_entries)
        mt["success"] = len(valid_entries)
        mt["failure"] = len(invalid_entries)
        mt["unattempted"] = 0
        for e in invalid_entries:
            mt["failure_reasons"][e.get("wrapper_reason") or "wrapper_invalid"] += 1
        mt["status"] = "measured" if mt["attempted"] > 0 else "not_attempted"
        if mt["attempted"] == 0 and not gateway_available:
            mt["status"] = "unavailable"

        # AIR decode stage
        ad = stages["air_decode"]
        ad["denominator"] = len(valid_entries)
        if not gateway_available:
            ad["status"] = "unavailable"
            ad["unattempted"] = len(valid_entries)
            if len(valid_entries):
                ad["unattempted_reasons"]["dependency_unavailable"] += len(valid_entries)
        else:
            decode_attempted = 0
            decode_success = 0
            decode_failure = 0
            for i in attempted_ids:
                res = probe_results[i]
                decode_attempted += 1
                if res["decode_ok"]:
                    decode_success += 1
                else:
                    decode_failure += 1
                    ad["failure_reasons"][res["decode_reason"] or "decode_failed"] += 1
            ad["attempted"] = decode_attempted
            ad["success"] = decode_success
            ad["failure"] = decode_failure
            ad["unattempted"] = ad["denominator"] - decode_attempted
            ad["unattempted_reasons"]["unsupported_function_type"] = len(unmapped)
            ad["unattempted_reasons"]["entry_oversize"] = len(oversize)
            ad["unattempted_reasons"]["entry_name_over_limit"] = len(name_over)
            ad["unattempted_reasons"]["not_sampled"] = len(eligible) - len(sel_indices)
            skipped = len(sel_indices) - decode_attempted
            if skipped > 0:
                ad["unattempted_reasons"]["time_budget_exhausted"] = skipped
            # verify unattempted breakdown sums to denominator - attempted
            for k in ("unsupported_function_type", "entry_oversize", "entry_name_over_limit"):
                if ad["unattempted_reasons"].get(k) == 0:
                    ad["unattempted_reasons"].pop(k, None)
            if ad["unattempted_reasons"].get("not_sampled") == 0:
                ad["unattempted_reasons"].pop("not_sampled", None)
            _check_unattempted(ad)
            ad["status"] = "measured" if decode_attempted > 0 else "not_attempted"

        # NIR stage
        nir = stages["nir"]
        nir["denominator"] = len(valid_entries)
        if not gateway_available or not nir_available:
            nir["status"] = "unavailable"
            nir["unattempted"] = len(valid_entries)
            if len(valid_entries):
                nir["unattempted_reasons"]["dependency_unavailable"] += len(valid_entries)
        else:
            nir_attempted = 0
            nir_success = 0
            decode_failure = 0
            for i in attempted_ids:
                res = probe_results[i]
                if res["decode_ok"]:
                    nir_attempted += 1
                    if res["nir_ok"]:
                        nir_success += 1
                    else:
                        nir["failure_reasons"][res["nir_reason"] or "nir_failed"] += 1
                else:
                    decode_failure += 1
            nir["attempted"] = nir_attempted
            nir["success"] = nir_success
            nir["failure"] = nir_attempted - nir_success
            nir["unattempted"] = nir["denominator"] - nir_attempted
            nir["unattempted_reasons"]["unsupported_function_type"] = len(unmapped)
            nir["unattempted_reasons"]["entry_oversize"] = len(oversize)
            nir["unattempted_reasons"]["entry_name_over_limit"] = len(name_over)
            nir["unattempted_reasons"]["not_sampled"] = len(eligible) - len(sel_indices)
            skipped = len(sel_indices) - len(attempted_ids)
            if skipped > 0:
                nir["unattempted_reasons"]["time_budget_exhausted"] = skipped
            if decode_failure > 0:
                nir["unattempted_reasons"]["air_decode_failure"] = decode_failure
            for k in list(nir["unattempted_reasons"]):
                if nir["unattempted_reasons"][k] == 0:
                    del nir["unattempted_reasons"][k]
            _check_unattempted(nir)
            nir["status"] = "measured" if nir_attempted > 0 else "not_attempted"

        # ACO ISA stage
        aco = stages["aco_isa"]
        aco["denominator"] = len(valid_entries)
        if not gateway_available or not nir_available:
            aco["status"] = "unavailable"
            aco["unattempted"] = len(valid_entries)
            if len(valid_entries):
                aco["unattempted_reasons"]["dependency_unavailable"] += len(valid_entries)
        else:
            aco_attempted = 0
            aco_success = 0
            decode_failure = 0
            nir_failure = 0
            for i in attempted_ids:
                res = probe_results[i]
                if not res["decode_ok"]:
                    decode_failure += 1
                    continue
                if not res["nir_ok"]:
                    nir_failure += 1
                    continue
                aco_attempted += 1
                if res["aco_ok"]:
                    aco_success += 1
                else:
                    aco["failure_reasons"][res["aco_reason"] or "aco_failed"] += 1
            aco["attempted"] = aco_attempted
            aco["success"] = aco_success
            aco["failure"] = aco_attempted - aco_success
            aco["unattempted"] = aco["denominator"] - aco_attempted
            aco["unattempted_reasons"]["unsupported_function_type"] = len(unmapped)
            aco["unattempted_reasons"]["entry_oversize"] = len(oversize)
            aco["unattempted_reasons"]["entry_name_over_limit"] = len(name_over)
            aco["unattempted_reasons"]["not_sampled"] = len(eligible) - len(sel_indices)
            skipped = len(sel_indices) - len(attempted_ids)
            if skipped > 0:
                aco["unattempted_reasons"]["time_budget_exhausted"] = skipped
            if decode_failure > 0:
                aco["unattempted_reasons"]["air_decode_failure"] = decode_failure
            if nir_failure > 0:
                aco["unattempted_reasons"]["nir_failure"] = nir_failure
            for k in list(aco["unattempted_reasons"]):
                if aco["unattempted_reasons"][k] == 0:
                    del aco["unattempted_reasons"][k]
            _check_unattempted(aco)
            aco["status"] = "measured" if aco_attempted > 0 else "not_attempted"

        finalized = {name: _finalize_stage(stages[name]) for name in MAP_STAGES}
        per_fw[fw] = {"status": "ok", "stages": finalized}
        for name in MAP_STAGES:
            g = global_stages[name]
            src = stages[name]
            g["denominator"] += src["denominator"]
            g["attempted"] += src["attempted"]
            g["success"] += src["success"]
            g["failure"] += src["failure"]
            g["unattempted"] += src["unattempted"]
            g["failure_reasons"].update(src["failure_reasons"])
            g["unattempted_reasons"].update(src["unattempted_reasons"])
            if src["status"] == "unavailable":
                g["status"] = "unavailable"
            elif src["status"] == "measured" and g["status"] != "unavailable":
                g["status"] = "measured"
    for name in MAP_STAGES:
        if global_stages[name]["status"] == "not_attempted":
            if name in ("nir", "aco_isa") and (not gateway_available or not nir_available):
                global_stages[name]["status"] = "unavailable"
            elif name == "air_decode" and not gateway_available:
                global_stages[name]["status"] = "unavailable"
        _check_unattempted(global_stages[name]) if global_stages[name]["status"] != "unavailable" else None
    global_final = {name: _finalize_stage(global_stages[name]) for name in MAP_STAGES}
    return per_fw, global_final


def _check_unattempted(st: dict) -> None:
    if st["status"] == "unavailable":
        return
    if st["unattempted"] != st["denominator"] - st["attempted"]:
        raise AssertionError("stage unattempted accounting mismatch")
    if sum(st["unattempted_reasons"].values()) != st["unattempted"]:
        raise AssertionError("stage unattempted reason sum mismatch")


# ---------------------------------------------------------------------------
# Report assembly
# ---------------------------------------------------------------------------

def _clean_inventory_view(inv: Inventory, fw_info: dict, containers: list[dict]) -> tuple[dict, dict]:
    scalar_keys = [
        "containers_unique", "slices_total", "slices_unique", "slices_duplicate_excluded",
        "slices_mtlb", "slices_compiled_macho", "slices_unknown",
        "modules_occurrences", "modules_unique", "modules_duplicate_occurrences",
        "modules_unique_bytes",
        "modules_occurrences_top", "modules_occurrences_embedded",
        "modules_unique_top", "modules_unique_embedded",
        "modules_duplicate_occurrences_top", "modules_duplicate_occurrences_embedded",
        "entries_occurrences", "entries_unique", "entries_duplicate_excluded",
        "entries_occurrences_top", "entries_occurrences_embedded",
        "entries_unique_top", "entries_unique_embedded",
        "entries_duplicate_excluded_top", "entries_duplicate_excluded_embedded",
        "entries_valid_wrapper", "entries_invalid_wrapper",
        "entries_mapped_type", "entries_unmapped_type", "entries_oversize",
        "metadata_entries_without_bitcode", "compiled_macho_slices",
        "embedded_mtlb_occurrences", "embedded_mtlb_unique", "embedded_mtlb_duplicate_excluded",
        "embedded_metadata_only_mtlb_unique", "embedded_metadata_only_entries_occurrences",
        "embedded_bitcode_mtlb_unique",
        "helper_symbols_unique", "helper_symbols_occurrences",
        "visible_symbols_unique", "visible_symbols_occurrences",
        "visible_sections_unparsed", "section_size_limit_skipped", "read_budget_exhausted",
    ]
    totals = {k: 0 for k in scalar_keys}
    totals.update({"containers_listed": 0, "containers_present": 0,
                   "containers_duplicate_excluded": 0, "containers_missing": 0})
    totals["container_parse_failures"] = Counter()
    totals["embedded_parse_failures"] = Counter()
    totals["entry_types"] = Counter()
    per_fw = OrderedDict()
    for fw in SYSTEM_FRAMEWORK_ROOTS:
        fi = fw_info[fw]
        f = inv.frameworks[fw]
        inv_view = {k: f[k] for k in scalar_keys}
        inv_view["container_parse_failures"] = dict(sorted(f["container_parse_failures"].items()))
        inv_view["embedded_parse_failures"] = dict(sorted(f["embedded_parse_failures"].items()))
        inv_view["entry_types"] = {str(k): v for k, v in sorted(f["entry_types"].items())}
        entry = {
            "status": fi["status"],
            "unavailable_reason": fi["unavailable_reason"],
            "inputs": {
                "listed": fi["inputs_listed"], "present": fi["inputs_present"],
                "duplicate_excluded": fi["inputs_duplicate_excluded"],
                "missing": fi["inputs_missing"],
                "duplicate_reasons": fi["duplicate_reasons"],
            },
            "inventory": inv_view,
            "non_enumerable": {
                "compiled_macho_slices": f["compiled_macho_slices"],
                "embedded_metadata_only_mtlb_containers_unique": f["embedded_metadata_only_mtlb_unique"],
                "embedded_metadata_only_entries_occurrences": f["embedded_metadata_only_entries_occurrences"],
                "metadata_entries_without_bitcode": f["metadata_entries_without_bitcode"],
                "unknown_slices": f["slices_unknown"],
                "visible_sections_unparsed": f["visible_sections_unparsed"],
                "section_size_limit_skipped": f["section_size_limit_skipped"],
                "read_budget_exhausted": f["read_budget_exhausted"],
            },
        }
        if fi.get("rejected"):
            entry["inputs"]["rejected"] = fi["rejected"]
        if fi.get("missing_inputs"):
            entry["inputs"]["missing_labels"] = fi["missing_inputs"]
        per_fw[fw] = entry
        if fi["status"] == "ok":
            totals["containers_listed"] += fi["inputs_listed"]
            totals["containers_present"] += fi["inputs_present"]
            totals["containers_unique"] += f["containers_unique"]
            totals["containers_duplicate_excluded"] += fi["inputs_duplicate_excluded"]
            totals["containers_missing"] += fi["inputs_missing"]
            totals["container_parse_failures"].update(f["container_parse_failures"])
            for key in scalar_keys:
                if key != "containers_unique":
                    totals[key] += f[key]
            totals["entry_types"].update(f["entry_types"])
            totals["embedded_parse_failures"].update(f["embedded_parse_failures"])
        else:
            totals["containers_listed"] += fi["inputs_listed"]
            totals["containers_missing"] += fi["inputs_missing"]
            totals["containers_duplicate_excluded"] += fi["inputs_duplicate_excluded"]

    inventory_global = {
        "containers": {
            "listed": totals["containers_listed"], "present": totals["containers_present"],
            "unique": totals["containers_unique"],
            "duplicate_excluded": totals["containers_duplicate_excluded"],
            "missing": totals["containers_missing"],
            "parse_failures": dict(sorted(totals["container_parse_failures"].items())),
        },
        "slices": {
            "total": totals["slices_total"], "unique": totals["slices_unique"],
            "duplicate_excluded": totals["slices_duplicate_excluded"],
            "mtlb_bitcode": totals["slices_mtlb"],
            "compiled_macho": totals["slices_compiled_macho"],
            "unknown": totals["slices_unknown"],
        },
        "bitcode_modules": {
            "occurrences": totals["modules_occurrences"],
            "unique": totals["modules_unique"],
            "duplicate_references": totals["modules_duplicate_occurrences"],
            "unique_bytes": totals["modules_unique_bytes"],
            "by_origin": {
                "mtlb_slice": {
                    "occurrences": totals["modules_occurrences_top"],
                    "unique": totals["modules_unique_top"],
                    "duplicate_references": totals["modules_duplicate_occurrences_top"],
                },
                "embedded_metallib": {
                    "occurrences": totals["modules_occurrences_embedded"],
                    "unique": totals["modules_unique_embedded"],
                    "duplicate_references": totals["modules_duplicate_occurrences_embedded"],
                },
            },
        },
        "bitcode_entries": {
            "occurrences": totals["entries_occurrences"],
            "unique": totals["entries_unique"],
            "duplicate_excluded": totals["entries_duplicate_excluded"],
            "valid_wrapper": totals["entries_valid_wrapper"],
            "invalid_wrapper": totals["entries_invalid_wrapper"],
            "mapped_type": totals["entries_mapped_type"],
            "unmapped_type": totals["entries_unmapped_type"],
            "oversize": totals["entries_oversize"],
            "by_type": {str(k): v for k, v in sorted(totals["entry_types"].items())},
            "by_origin": {
                "mtlb_slice": {
                    "occurrences": totals["entries_occurrences_top"],
                    "unique": totals["entries_unique_top"],
                    "duplicate_excluded": totals["entries_duplicate_excluded_top"],
                },
                "embedded_metallib": {
                    "occurrences": totals["entries_occurrences_embedded"],
                    "unique": totals["entries_unique_embedded"],
                    "duplicate_excluded": totals["entries_duplicate_excluded_embedded"],
                },
            },
        },
        "embedded_mtlb_containers": {
            "occurrences": totals["embedded_mtlb_occurrences"],
            "unique": totals["embedded_mtlb_unique"],
            "duplicate_excluded": totals["embedded_mtlb_duplicate_excluded"],
            "metadata_only_unique": totals["embedded_metadata_only_mtlb_unique"],
            "metadata_only_entries_occurrences": totals["embedded_metadata_only_entries_occurrences"],
            "bitcode_bearing_unique": totals["embedded_bitcode_mtlb_unique"],
            "parse_failures": dict(sorted(totals["embedded_parse_failures"].items())),
        },
        "helper_symbols": {
            "unique": totals["helper_symbols_unique"],
            "occurrences": totals["helper_symbols_occurrences"],
            "definition": "distinct _agc.* helper symbols from compiled Mach-O __visible LC_SYMTAB string tables (content-deduped tokens)",
        },
        "visible_symbols": {
            "unique": totals["visible_symbols_unique"],
            "occurrences": totals["visible_symbols_occurrences"],
        },
        "non_enumerable": {
            "compiled_macho_slices": totals["compiled_macho_slices"],
            "embedded_metadata_only_mtlb_containers_unique": totals["embedded_metadata_only_mtlb_unique"],
            "embedded_metadata_only_entries_occurrences": totals["embedded_metadata_only_entries_occurrences"],
            "metadata_entries_without_bitcode": totals["metadata_entries_without_bitcode"],
            "unknown_slices": totals["slices_unknown"],
            "visible_sections_unparsed": totals["visible_sections_unparsed"],
            "section_size_limit_skipped": totals["section_size_limit_skipped"],
            "read_budget_exhausted": totals["read_budget_exhausted"],
        },
    }
    return per_fw, inventory_global


def _derive_blockers_and_recommendations(stages: dict, inventory: dict,
                                         per_fw_stages: dict) -> tuple[list, list, list]:
    blockers = []
    for stname in ("air_decode", "nir", "aco_isa"):
        st = stages[stname]
        if st["status"] == "unavailable":
            continue
        if st["attempted"] > 0:
            for reason, count in st["failure_reasons"].items():
                blockers.append({
                    "stage": stname, "kind": "failure", "reason": reason, "count": count,
                    "share_of_stage_attempted": round(count / st["attempted"], 6),
                })
    blockers.sort(key=lambda x: (-x["count"], x["stage"], x["reason"]))

    unattempted_blockers = []
    for stname in ("air_decode", "nir", "aco_isa"):
        st = stages[stname]
        if st["status"] == "unavailable":
            unattempted_blockers.append({
                "stage": stname, "kind": "unavailable",
                "reason": "dependency_unavailable", "count": st["denominator"],
                "share_of_stage_denominator": 1.0 if st["denominator"] else None,
            })
            continue
        for reason, count in st["unattempted_reasons"].items():
            unattempted_blockers.append({
                "stage": stname, "kind": "unattempted", "reason": reason, "count": count,
                "share_of_stage_denominator": round(count / st["denominator"], 6)
                if st["denominator"] else None,
            })
    unattempted_blockers.sort(key=lambda x: (-x["count"], x["stage"], x["reason"]))

    recommendations = []
    decode_fail = stages["air_decode"]["failure_reasons"]
    for reason, count in sorted(decode_fail.items(), key=lambda kv: (-kv[1], kv[0]))[:4]:
        if reason.startswith("decode_unsupported_block"):
            blk = reason.split("block=")[-1].split(":")[0] if "block=" in reason else "?"
            recommendations.append({
                "blocker": reason, "count": count,
                "recommendation": (
                    f"Extend the strict AIR semantic decoder allowlist/record coverage for bitcode "
                    f"block id {blk} before modules reach NIR; currently the strict entry refuses at "
                    f"AIR decode, so NIR/ACO coverage is gated by this first blocker."
                ),
            })
        elif reason.startswith("decode_unsupported_record"):
            recommendations.append({
                "blocker": reason, "count": count,
                "recommendation": "Add checked semantic decoding for the first unsupported bitcode record/block pair.",
            })
        elif reason.startswith("decode_"):
            recommendations.append({
                "blocker": reason, "count": count,
                "recommendation": "Audit the strict decoder boundary for this first refusal class before widening.",
            })
        elif reason.startswith("probe_"):
            recommendations.append({
                "blocker": reason, "count": count,
                "recommendation": "Investigate probe isolation (timeout/crash) before increasing sample bounds.",
            })
    unmapped = stages["air_decode"]["unattempted_reasons"].get("unsupported_function_type", 0)
    if unmapped > 0:
        recommendations.append({
            "blocker": "unsupported_function_type", "count": unmapped,
            "recommendation": (
                "Verify the Metal semantics/ABI of MTLB function TYPE values outside {0,1,2} "
                "(observed unmapped types stay unattempted, not failed or mislabeled)."
            ),
        })
    if stages["nir"]["status"] != "unavailable" and stages["nir"]["attempted"] == 0:
        recommendations.append({
            "blocker": "nir_not_attempted", "count": stages["nir"]["denominator"],
            "recommendation": (
                "NIR/ACO were available but not attempted because AIR decode produced zero decoded "
                "entries; keep these stages reported as not_attempted (no fabricated 0% rate)."
            ),
        })
    if stages["aco_isa"]["status"] != "unavailable" and stages["aco_isa"]["attempted"] == 0:
        recommendations.append({
            "blocker": "aco_not_attempted", "count": stages["aco_isa"]["denominator"],
            "recommendation": (
                "Real ACO ISA was available but not attempted until an entry passes AIR decode and NIR; "
                "no synthetic or fixture result is substituted for corpus coverage."
            ),
        })
    if inventory["helper_symbols"]["unique"] > 0 or inventory["non_enumerable"]["compiled_macho_slices"] > 0:
        recommendations.append({
            "blocker": "compiled_slices_and_helper_symbols",
            "count": inventory["non_enumerable"]["compiled_macho_slices"],
            "recommendation": (
                "Keep compiled Mach-O slices, embedded metadata-only MTLBs and __visible helper symbols "
                "in their own inventory categories; they are not enumerable AIR bitcode entries."
            ),
        })
    return blockers, unattempted_blockers, recommendations


def sanitize_summary(report: dict) -> dict:
    """Deterministic, path-free, name-free summary suitable for committing."""
    return {
        "schema": SUMMARY_SCHEMA,
        "baseline": report["baseline"],
        "status": report["status"],
        "scope": report["scope"],
        "limits": report["limits"],
        "dependency_evidence": report["dependency_evidence"],
        "inventory": report["inventory"],
        "stages": report["stages"],
        "per_framework": OrderedDict(
            (fw, {
                "status": info["status"],
                "inputs": {k: v for k, v in info["inputs"].items()
                           if k in ("listed", "present", "duplicate_excluded", "missing")},
                "inventory": info["inventory"],
                "non_enumerable": info["non_enumerable"],
                "stages": info["stages"],
            })
            for fw, info in report["per_framework"].items()
        ),
        "blockers": report["blockers"],
        "unattempted_blockers": report["unattempted_blockers"],
        "recommendations": report["recommendations"],
        "runtime": {
            "probe_entries_attempted": report["runtime"]["probe_entries_attempted"],
            "probe_timeouts": report["runtime"]["probe_timeouts"],
            "probe_abnormal_exits": report["runtime"]["probe_abnormal_exits"],
            "cache_isolated": report["runtime"]["cache_isolated"],
            "security_violations": report["runtime"]["security_violations"],
            "forbidden_calls_total": report["runtime"]["forbidden_calls_total"],
            "dlopen_bad_total": report["runtime"]["dlopen_bad_total"],
        },
        "privacy": report["privacy"],
        "limitations": report["limitations"],
    }


def run_corpus(manifest_path: pathlib.Path | str | None = None,
               manifest_obj: dict | None = None,
               roots: dict | None = None,
               limits_override: dict | None = None,
               probe_cmd: list[str] | None = None,
               deps_override: dict | None = None,
               use_build: bool = True,
               mesa_env: dict | None = None,
               cache_parent: pathlib.Path | str | None = None,
               required_frameworks: tuple[str, ...] | None = None) -> tuple[dict, int]:
    """Run the inventory + bounded probe pipeline and return (report, exit_code)."""
    manifest = manifest_obj if manifest_obj is not None else load_manifest(manifest_path or DEFAULT_MANIFEST)
    limits = dict(manifest["limits"])
    if limits_override:
        for k, v in limits_override.items():
            if k in limits:
                limits[k] = v
    start = time.monotonic()
    budget = Budget(int(limits["max_read_bytes_total"]))
    containers, fw_info = resolve_inputs(manifest, roots=roots, budget=budget, limits=limits)

    inv = Inventory(manifest, limits, budget)
    for fw in SYSTEM_FRAMEWORK_ROOTS:
        # A framework with zero present inputs is UNAVAILABLE for every stage.
        if fw_info[fw]["status"] != "ok":
            inv.frameworks[fw]["unavailable_inputs"] = True
    for c in containers:
        if c["framework"] in inv.frameworks and inv.frameworks[c["framework"]].get("unavailable_inputs"):
            continue
        inventory_container(inv, c)

    cache_root = pathlib.Path(cache_parent) if cache_parent else BUILD_DIR
    cache_root.mkdir(parents=True, exist_ok=True)
    cache_dir = pathlib.Path(tempfile.mkdtemp(prefix="cache-", dir=str(cache_root)))
    try:
        if deps_override is not None:
            deps = deps_override
            if probe_cmd is None and PROBE_BIN.is_file():
                probe_cmd = [str(PROBE_BIN)]
        else:
            deps = assess_dependencies(use_build, limits, mesa_env, str(cache_dir))
            probe_cmd = probe_cmd or ([str(PROBE_BIN)] if PROBE_BIN.is_file() else None)
        gateway_available = deps["gateway"]["status"] == "available" and probe_cmd is not None
        if deps["gateway"]["status"] == "available" and probe_cmd is None:
            deps["gateway"] = {"status": "unavailable", "reason": "missing_probe_binary"}
            gateway_available = False
        nir_available = deps["nir_aco"]["status"] == "available" and gateway_available

        selected = select_samples(inv, limits)
        probe_results: dict[int, dict] = {}
        skipped_selected: dict[int, str] = {}
        security_violations = list(deps.get("security_violations", []))
        timeouts = 0
        abnormal = 0
        forbidden_total = 0
        dlopen_bad_total = 0
        deadline = start + float(limits["timeout_total_sec"])

        if gateway_available:
            for fw in SYSTEM_FRAMEWORK_ROOTS:
                for idx in selected[fw]:
                    entry = inv.entries[idx]
                    remaining = deadline - time.monotonic()
                    if remaining <= 0.05:
                        skipped_selected[idx] = "time_budget_exhausted"
                        continue
                    dylib_arg = (deps.get("dylib_path") if nir_available
                                 else str(cache_dir / "unavailable" / "libnullarc_air_nir.dylib"))
                    py = run_probe(probe_cmd, entry, entry["stage"], str(cache_dir),
                                   dylib_arg, limits, remaining)
                    if "_probe_error" in py:
                        if py["_probe_error"] == "probe_timeout":
                            timeouts += 1
                        else:
                            abnormal += 1
                    res = summarize_probe(entry, entry["stage"], py)
                    forbidden_total += res["forbidden_calls"]
                    dlopen_bad_total += res["dlopen_bad"]
                    for v in res["security_violations"]:
                        if v not in security_violations:
                            security_violations.append(v)
                    probe_results[idx] = res
        else:
            for fw in SYSTEM_FRAMEWORK_ROOTS:
                for idx in selected[fw]:
                    skipped_selected[idx] = "dependency_unavailable"

        per_fw_stages, global_stages = aggregate_stages(
            inv, selected, probe_results, {
                "gateway": deps["gateway"], "nir_aco": deps["nir_aco"],
            }, skipped_selected)
    finally:
        shutil.rmtree(cache_dir, ignore_errors=True)

    per_fw_inv, global_inv = _clean_inventory_view(inv, fw_info, containers)
    per_fw_report = OrderedDict()
    for fw in SYSTEM_FRAMEWORK_ROOTS:
        entry = dict(per_fw_inv[fw])
        entry["stages"] = per_fw_stages[fw]["stages"]
        per_fw_report[fw] = entry

    blockers, unattempted_blockers, recommendations = _derive_blockers_and_recommendations(
        global_stages, global_inv, per_fw_stages)

    # Dependency evidence summary (sanitized)
    ev = deps.get("evidence", {})
    evidences = {
        "metal2vulkan": {
            "dependency_matches": ev.get("metal2vulkan_dependency_matches", 0),
            "required": 0, "ok": ev.get("metal2vulkan_dependency_matches", 0) == 0,
        },
        "vulkan_turnip_radv_runtime": {
            "dependency_matches": ev.get("vulkan_turnip_radv_dependency_matches", 0),
            "required": 0,
            "ok": ev.get("vulkan_turnip_radv_dependency_matches", 0) == 0,
        },
        "libllvm": {
            "dependency_matches": ev.get("libllvm_dependency_matches", 0),
            "required": 0, "ok": ev.get("libllvm_dependency_matches", 0) == 0,
        },
        "legacy_backend_fallback": {
            "paths_executed": ev.get("legacy_backend_fallback_paths_executed", 0),
            "required": 0,
            "ok": ev.get("legacy_backend_fallback_paths_executed", 0) == 0,
        },
        "strict_entry": ev.get("strict_compile_entry", "nvmtl_air_strict_compile_expected"),
        "strict_gateway_abi_version": ev.get("strict_gateway_abi_version"),
        "strict_decoder_contract_version": ev.get("strict_decoder_contract_version"),
        "all_audited_artifacts_system_only": ev.get("all_audited_artifacts_system_only"),
        "forbidden_dependency_matches_total": ev.get("forbidden_dependency_matches_total", 0),
        "forbidden_undefined_matches_total": ev.get("forbidden_undefined_matches_total", 0),
        "artifacts": ev.get("artifacts", {}),
        "probe_runtime_forbidden_calls": forbidden_total,
        "probe_runtime_dlopen_bad": dlopen_bad_total,
        "probe_dlopen_allowlist": ev.get("probe_dlopen_allowlist"),
        "gateway_status": deps["gateway"]["status"],
        "nir_aco_status": deps["nir_aco"]["status"],
        "nir_aco_reason": deps["nir_aco"].get("reason"),
    }

    req = tuple(required_frameworks) if required_frameworks is not None else tuple(SYSTEM_FRAMEWORK_ROOTS)
    limits_hit = (
        int(global_inv["non_enumerable"]["read_budget_exhausted"]) > 0
        or int(global_inv["non_enumerable"]["section_size_limit_skipped"]) > 0
        or any(int(fw_info[fw].get("inputs_missing", 0)) > 0 and
               any(x.get("reason") in ("max_files_limit", "read_budget_exhausted")
                   for x in fw_info[fw].get("rejected", []))
               for fw in req)
    )
    any_unavailable = (
        any(fw_info[fw]["status"] != "ok" or fw_info[fw].get("unavailable_reason")
            for fw in req)
        or deps["gateway"]["status"] != "available"
        or deps["nir_aco"]["status"] != "available"
        or int(global_inv["containers"]["missing"]) > 0
        or limits_hit
    )
    security_failed = bool(security_violations) or forbidden_total > 0 or dlopen_bad_total > 0 or \
        ev.get("forbidden_dependency_matches_total", 0) > 0 or \
        ev.get("forbidden_undefined_matches_total", 0) > 0
    if security_failed:
        status = "SECURITY_OR_CONSISTENCY_FAILURE"
        exit_code = 3
    elif any_unavailable:
        status = "UNAVAILABLE"
        exit_code = 2
    else:
        status = "OK"
        exit_code = 0

    stages_report = OrderedDict((name, global_stages[name]) for name in MAP_STAGES)
    runtime = {
        "probe_entries_attempted": len(probe_results),
        "probe_timeouts": timeouts,
        "probe_abnormal_exits": abnormal,
        "cache_isolated": True,
        "security_violations": security_violations,
        "forbidden_calls_total": forbidden_total,
        "dlopen_bad_total": dlopen_bad_total,
        "bytes_read_from_inputs": budget.used,
        "total_seconds": round(time.monotonic() - start, 3),
    }
    report = {
        "schema": REPORT_SCHEMA,
        "baseline": BASELINE,
        "status": status,
        "scope": {
            "system_inputs": list(SYSTEM_FRAMEWORK_ROOTS.keys()),
            "allowed_resource_roots": list(ALLOWED_RESOURCE_ROOTS),
            "manifest_schema": MANIFEST_SCHEMA,
            "stages": list(MAP_STAGES),
            "stage_definitions": {
                "mtlb": "metadata function entry -> validated wrapper + raw AIR bitstream extracted",
                "air_decode": "mainline strict gateway v3 produced canonical AIR text",
                "nir": "mainline libnullarc_air_nir ABI accepted AIR text and lowered/validated NIR",
                "aco_isa": "mainline libnullarc_air_nir returned real ACO GFX11 Wave32 ISA ending in s_endpgm",
            },
            "function_type_to_stage": {str(k): v for k, v in TYPE_TO_STAGE.items()},
        },
        "limits": limits,
        "dependency_evidence": evidences,
        "inventory": global_inv,
        "stages": stages_report,
        "per_framework": per_fw_report,
        "blockers": blockers,
        "unattempted_blockers": unattempted_blockers,
        "recommendations": recommendations,
        "runtime": runtime,
        "privacy": {
            "sanitized": True,
            "system_binaries_committed": 0,
            "bitcode_or_ir_committed": 0,
            "entry_names_in_report": 0,
            "local_paths_in_report": 0,
            "source_paths_in_report": 0,
            "raw_diagnostics_in_report": 0,
        },
        "limitations": [
            "Only the explicit manifest's system framework Resources files are sampled; no other system, user, /Volumes or root path is scanned.",
            "Stage sample size is bounded per framework and globally; unattempted entries are reported explicitly and are never counted as 0% success.",
            "AIR decode uses the mainline strict hand-authored-subset gateway; genuine Apple AIR bitcode may be refused before NIR/ACO.",
            "NIR/ACO stage attribution is measured only for entries that pass strict AIR decode; if Mesa static libraries are unavailable these stages are marked UNAVAILABLE.",
            "Compiled Mach-O slices and embedded metadata-only MTLBs are inventory categories and are not enumerable AIR bitcode entries; helper symbols come only from bounded __visible LC_SYMTAB parsing.",
            "Offline CPU-only measurement: no GPU submission, hardware acceptance, deployment or merge is claimed.",
        ],
    }
    return report, exit_code


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv: list[str] | None = None) -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    ap = argparse.ArgumentParser(description="Item 330 AIR corpus bounded strict-stage inventory")
    ap.add_argument("--manifest", default=str(DEFAULT_MANIFEST))
    ap.add_argument("--max-entries-per-framework", type=int, default=None)
    ap.add_argument("--max-entries-total", type=int, default=None)
    ap.add_argument("--max-entry-bytes", type=int, default=None)
    ap.add_argument("--timeout-per-entry", type=float, default=None)
    ap.add_argument("--timeout-total", type=float, default=None)
    ap.add_argument("--mem-mb", type=int, default=None)
    ap.add_argument("--max-read-bytes", type=int, default=None)
    ap.add_argument("--report-out", default=str(DEFAULT_REPORT))
    ap.add_argument("--summary-out", default=None)
    ap.add_argument("--no-build", action="store_true")
    args = ap.parse_args(argv)
    override = {}
    if args.max_entries_per_framework is not None:
        override["max_entries_per_framework"] = args.max_entries_per_framework
    if args.max_entries_total is not None:
        override["max_entries_total"] = args.max_entries_total
    if args.max_entry_bytes is not None:
        override["max_entry_bytes"] = args.max_entry_bytes
    if args.timeout_per_entry is not None:
        override["timeout_per_entry_sec"] = args.timeout_per_entry
    if args.timeout_total is not None:
        override["timeout_total_sec"] = args.timeout_total
    if args.mem_mb is not None:
        override["memory_limit_mb"] = args.mem_mb
    if args.max_read_bytes is not None:
        override["max_read_bytes_total"] = args.max_read_bytes
    try:
        report, code = run_corpus(manifest_path=args.manifest, limits_override=override,
                                  use_build=not args.no_build)
    except ManifestError as exc:
        print(f"item330_air_corpus: manifest error: {exc}", file=sys.stderr)
        return 1
    report_out = pathlib.Path(args.report_out)
    report_out.parent.mkdir(parents=True, exist_ok=True)
    report_out.write_text(json.dumps(report, indent=2, sort_keys=False) + "\n", encoding="utf-8")
    if args.summary_out:
        summary = sanitize_summary(report)
        sout = pathlib.Path(args.summary_out)
        sout.parent.mkdir(parents=True, exist_ok=True)
        sout.write_text(json.dumps(summary, indent=2, sort_keys=False) + "\n", encoding="utf-8")
    print(json.dumps({
        "schema": REPORT_SCHEMA, "baseline": report["baseline"], "status": report["status"],
        "exit_code": code,
        "entries_unique": report["inventory"]["bitcode_entries"]["unique"],
        "air_decode": {k: report["stages"]["air_decode"][k]
                       for k in ("status", "denominator", "attempted", "success", "failure",
                                 "unattempted", "success_rate")},
        "nir": {k: report["stages"]["nir"][k]
                for k in ("status", "denominator", "attempted", "success", "failure",
                          "unattempted", "success_rate")},
        "aco_isa": {k: report["stages"]["aco_isa"][k]
                    for k in ("status", "denominator", "attempted", "success", "failure",
                              "unattempted", "success_rate")},
        "report": str(report_out),
    }, indent=2))
    return code


if __name__ == "__main__":
    sys.exit(main())
