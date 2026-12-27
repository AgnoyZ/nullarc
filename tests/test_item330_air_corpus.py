#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 330 AIR corpus dedicated regression, bounds, privacy and dependency tests.

Run with:
  nice -n 15 python3 -B tests/test_item330_air_corpus.py

The suite always runs hermetic synthetic MTLB/FAT/Mach-O and fake-probe tests
under build/item330/ (ignored). Mesa-dependent end-to-end fixture and real
system-corpus checks mark UNAVAILABLE/skip when MESA_DIR/MESA_BUILD or the
manifested system inputs are absent; they never fabricate a 0% result.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOL_DIR = ROOT / "tools" / "item330_air_corpus"
TOOL_PATH = TOOL_DIR / "air_corpus.py"
BUILD = ROOT / "build" / "item330"

spec = importlib.util.spec_from_file_location("item330_air_corpus", TOOL_PATH)
T = importlib.util.module_from_spec(spec)
sys.modules["item330_air_corpus"] = T
spec.loader.exec_module(T)

CHECKS = 0
FAILURES = 0


def check(cond, msg):
    global CHECKS, FAILURES
    CHECKS += 1
    if not cond:
        FAILURES += 1
        print(f"FAIL: {msg}", file=sys.stderr)


def eq(a, b, msg=""):
    check(a == b, f"{msg}: {a!r} != {b!r}")


def section(name):
    print(f"-- {name}")


# ---------------------------------------------------------------------------
# Synthetic MTLB / wrapper / Mach-O builders (test-only, no system data)
# ---------------------------------------------------------------------------

def tlv(key: bytes, data: bytes) -> bytes:
    return key + struct.pack("<H", len(data)) + data


def wrap_raw(raw: bytes, cpu: int = 0xFFFFFFFF) -> bytes:
    return struct.pack("<IIIII", 0x0B17C0DE, 0, 20, len(raw), cpu) + raw


def build_mtlb(entries: list[dict], f6_override: int | None = None) -> bytes:
    """Build a minimal valid MTLB container for parser/inventory tests.

    entries: [{"name": str, "typ": int, "raw": bytes|None, "share": int|None}]
    """
    count = len(entries)
    specs = []
    for e in entries:
        name_b = e["name"].encode("ascii") + b"\0"
        typ_b = bytes([e["typ"]])
        hash_b = hashlib.sha256(e["name"].encode("ascii")).digest()
        tlvs_len = (len(tlv(b"NAME", name_b)) + len(tlv(b"TYPE", typ_b)) +
                    len(tlv(b"HASH", hash_b)) + len(tlv(b"OFFT", b"\0" * 24)) +
                    len(tlv(b"VERS", b"\x02\x00\x08\x00\x04\x00\x00\x00")) +
                    len(b"ENDT"))
        specs.append({"e": e, "name_b": name_b, "typ_b": typ_b, "hash_b": hash_b,
                      "tlvs_len": tlvs_len})
    block_lens = [sp["tlvs_len"] + (4 if i < count - 1 else 0) for i, sp in enumerate(specs)]
    meta_total = sum(block_lens)
    base = 0x60 + meta_total
    wrappers = bytearray()
    rels: dict[int, int] = {}
    for i, sp in enumerate(specs):
        e = sp["e"]
        if e.get("share") is not None:
            sp["offt2"] = rels[e["share"]]
            continue
        if e.get("raw") is None:
            sp["offt2"] = 0xFFFFFFFFFFFFFFFF
            continue
        rels[i] = len(wrappers)
        sp["offt2"] = len(wrappers)
        wrappers += wrap_raw(e["raw"])
    blocks = bytearray()
    for i, sp in enumerate(specs):
        offt = struct.pack("<QQQ", 0, i * 8, sp["offt2"])
        blk = (tlv(b"NAME", sp["name_b"]) + tlv(b"TYPE", sp["typ_b"]) +
               tlv(b"HASH", sp["hash_b"]) + tlv(b"OFFT", offt) +
               tlv(b"VERS", b"\x02\x00\x08\x00\x04\x00\x00\x00") + b"ENDT")
        if i < count - 1:
            blk += struct.pack("<I", block_lens[i + 1])
        eq(len(blk), block_lens[i], f"synthetic block length {i}")
        blocks += blk
    file_size = base + len(wrappers)
    hdr = bytearray(0x60)
    hdr[0:4] = b"MTLB"
    struct.pack_into("<III", hdr, 4, 0x00028001, 0x81000009, 0x0007001A)
    struct.pack_into("<Q", hdr, 0x10, file_size)
    struct.pack_into("<Q", hdr, 0x18, 0x58)
    struct.pack_into("<Q", hdr, 0x48, base if f6_override is None else f6_override)
    struct.pack_into("<II", hdr, 0x58, count, block_lens[0])
    out = bytes(hdr) + bytes(blocks) + bytes(wrappers)
    eq(len(out), file_size, "synthetic MTLB size")
    return out


def build_mini_visible(symbols: list[str]) -> bytes:
    strtab = b"".join(s.encode("ascii") + b"\0" for s in symbols)
    stroff = 56
    lc = struct.pack("<IIIIII", 0x2, 24, 0, len(symbols), stroff, len(strtab))
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x01000013, 0x53, 1, 1, 24, 0, 0)
    return hdr + lc + strtab


def build_macho_slice(sections: dict[str, bytes]) -> bytes:
    names = list(sections)
    n = len(names)
    seg_size = 72 + 80 * n
    data_off = 32 + seg_size
    offs = {}
    cur = data_off
    for name in names:
        cur = (cur + 7) & ~7
        offs[name] = cur
        cur += len(sections[name])
    total = cur
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x01000013, 0x53, 1, 1, seg_size, 0, 0)
    seg = struct.pack("<II16sQQQQIIII", 0x19, seg_size, b"__TEXT", 0, 0, 0, 0, 7, 5, n, 0)
    sh = bytearray()
    for name in names:
        data = sections[name]
        sh += struct.pack("<16s16sQQIIIIIIII",
                          name.encode("ascii").ljust(16, b"\0"),
                          b"__TEXT".ljust(16, b"\0"), 0, len(data), offs[name],
                          3, 0, 0, 0, 0, 0, 0)
    out = bytearray(total)
    out[0:32] = hdr
    out[32:32 + seg_size] = seg + bytes(sh)
    for name in names:
        out[offs[name]:offs[name] + len(sections[name])] = sections[name]
    return bytes(out)


def build_fat(slices: list[bytes]) -> bytes:
    n = len(slices)
    hdr = struct.pack(">II", 0xCAFEBABE, n)
    pos = 8 + n * 20
    entries = []
    body = bytearray()
    for s in slices:
        aligned = (pos + 7) & ~7
        if aligned > pos:
            body += b"\0" * (aligned - pos)
            pos = aligned
        entries.append(struct.pack(">IIIII", 0x01000013, 0x53, pos, len(s), 3))
        body += s
        pos += len(s)
    return hdr + b"".join(entries) + bytes(body)


def default_limits(**over):
    lim = T._validate_limits({})
    lim.update(over)
    return lim


def manifest_for(framework: str, inputs: list[dict], limits: dict | None = None) -> dict:
    return {
        "schema": T.MANIFEST_SCHEMA, "baseline": T.BASELINE,
        "frameworks": {framework: {"inputs": inputs}},
        "limits": limits or default_limits(),
    }


def setup_fake_fw(tmp: pathlib.Path, fw: str, files: dict[str, bytes]) -> tuple[dict, pathlib.Path]:
    fw_dir = tmp / f"{fw}.framework"
    res = fw_dir / "Versions" / "A" / "Resources"
    res.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        p = res / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
    (fw_dir / "Versions" / "Current").symlink_to("A")
    (fw_dir / "Resources").symlink_to("Versions/Current/Resources")
    return {fw: str(fw_dir)}, res


FAKE_PROBE = r'''#!/usr/bin/env python3
import json, sys, time
mode = "ok"
if "--mode" in sys.argv:
    mode = sys.argv[sys.argv.index("--mode") + 1]
entry = ""
if "--entry" in sys.argv:
    entry = sys.argv[sys.argv.index("--entry") + 1]
if mode == "sleep":
    time.sleep(5)
if mode == "exit":
    sys.exit(7)
if mode == "garbage":
    print("this is not json")
    sys.exit(0)
base = {
    "schema": "nullarc-item330-probe/1", "mode": "request",
    "gw_status": -4, "gw_status_name": "decode", "decode_ok": 0,
    "decode_status": -18, "decode_status_name": "unsupported_block",
    "decode_block_id": 13, "decode_record_code": 4294967295,
    "guard_reason": 0, "guard_reason_name": "ok",
    "nir_ok": 0, "aco_ok": 0, "nir_reason": "not_attempted",
    "aco_reason": "not_attempted", "isa_bytes": 0, "instructions": 0,
    "wave_size": 0, "endpgm_ok": 0, "consistency_ok": 1,
    "forbidden_calls": 0, "dlopen_bad": 0, "direct_dlopen_bad": 0,
    "env_clean": 1, "cache_dir_ok": 1,
}
if mode == "violate":
    base["forbidden_calls"] = 1
elif mode == "ok":
    if entry.startswith("good") or entry.startswith("emb_k"):
        base.update({"decode_ok": 1, "gw_status": 0, "decode_status": 0,
                     "decode_status_name": "ok", "nir_ok": 1, "aco_ok": 1,
                     "nir_reason": "ok", "aco_reason": "ok", "isa_bytes": 8,
                     "instructions": 1, "wave_size": 32, "endpgm_ok": 1})
    elif entry.startswith("nirfail"):
        base.update({"decode_ok": 1, "gw_status": 0, "decode_status": 0,
                     "decode_status_name": "ok", "nir_ok": 0,
                     "nir_reason": "dylib_nir_validation"})
    elif entry.startswith("acofail"):
        base.update({"decode_ok": 1, "gw_status": 0, "decode_status": 0,
                     "decode_status_name": "ok", "nir_ok": 1, "aco_ok": 0,
                     "nir_reason": "ok", "aco_reason": "dylib_aco_refusal"})
print(json.dumps(base))
'''


def fake_deps() -> dict:
    return {
        "gateway": {"status": "available", "reason": "ok"},
        "nir_aco": {"status": "available", "reason": "ok"},
        "dylib_path": "/nonexistent/libnullarc_air_nir.dylib",
        "evidence": {"strict_compile_entry": "nvmtl_air_strict_compile_expected",
                     "legacy_backend_fallback_paths_executed": 0,
                     "metal2vulkan_dependency_matches": 0,
                     "vulkan_turnip_radv_dependency_matches": 0,
                     "libllvm_dependency_matches": 0},
        "security_violations": [],
    }


def assert_report_consistency(report: dict, label: str = ""):
    inv = report["inventory"]
    pe = inv["bitcode_entries"]
    check(pe["occurrences"] == pe["unique"] + pe["duplicate_excluded"], f"{label} entry dedupe math")
    check(pe["unique"] == pe["valid_wrapper"] + pe["invalid_wrapper"], f"{label} wrapper split")
    check(pe["unique"] == pe["mapped_type"] + pe["unmapped_type"], f"{label} type split")
    check(pe["unique"] == sum(pe["by_type"].values()), f"{label} by_type sum")
    check(inv["bitcode_modules"]["occurrences"] == pe["occurrences"], f"{label} module/entry occurrence equality")
    check(inv["bitcode_modules"]["unique"] + inv["bitcode_modules"]["duplicate_references"] ==
          inv["bitcode_modules"]["occurrences"], f"{label} module dedupe math")
    # per-framework sums
    sum_keys = [
        ("entries_occurrences", "bitcode_entries", "occurrences"),
        ("entries_unique", "bitcode_entries", "unique"),
        ("entries_duplicate_excluded", "bitcode_entries", "duplicate_excluded"),
        ("entries_valid_wrapper", "bitcode_entries", "valid_wrapper"),
        ("entries_mapped_type", "bitcode_entries", "mapped_type"),
        ("entries_unmapped_type", "bitcode_entries", "unmapped_type"),
        ("modules_unique", "bitcode_modules", "unique"),
        ("modules_occurrences", "bitcode_modules", "occurrences"),
        ("slices_unique", "slices", "unique"),
        ("slices_compiled_macho", "slices", "compiled_macho"),
        ("slices_mtlb", "slices", "mtlb_bitcode"),
        ("helper_symbols_unique", "helper_symbols", "unique"),
        ("visible_symbols_unique", "visible_symbols", "unique"),
    ]
    for fw_key, section, key in sum_keys:
        fw_sum = sum(info["inventory"][fw_key] for info in report["per_framework"].values())
        check(fw_sum == inv[section][key], f"{label} per-framework {section}.{key} sum")
    for fw, info in report["per_framework"].items():
        if info["status"] != "ok":
            for st in T.MAP_STAGES:
                check(info["stages"][st]["status"] == "unavailable", f"{label} {fw} unavailable stage")
                check(info["stages"][st]["success_rate"] is None, f"{label} {fw} unavailable rate")
        for st_name, st in info["stages"].items():
            if st["status"] == "unavailable":
                check(st["success_rate"] is None, f"{label} {fw}.{st_name} unavailable rate null")
                continue
            eq(st["denominator"], st["attempted"] + st["unattempted"],
               f"{label} {fw}.{st_name} denominator accounting")
            eq(sum(st["unattempted_reasons"].values()), st["unattempted"],
               f"{label} {fw}.{st_name} unattempted reasons sum")
            if st["status"] == "measured":
                eq(st["success"] + st["failure"], st["attempted"], f"{label} {fw}.{st_name} outcome sum")
                eq(sum(st["failure_reasons"].values()), st["failure"], f"{label} {fw}.{st_name} failure reasons sum")
                eq(st["success_rate"], st["success"] / st["attempted"], f"{label} {fw}.{st_name} rate")
            else:
                eq(st["attempted"], 0, f"{label} {fw}.{st_name} not_attempted count")
                check(st["success_rate"] is None, f"{label} {fw}.{st_name} not_attempted rate null")
    # global stage sums equal per-framework sums
    for st_name in T.MAP_STAGES:
        g = report["stages"][st_name]
        for key in ("denominator", "attempted", "success", "failure", "unattempted"):
            eq(g[key], sum(info["stages"][st_name][key] for info in report["per_framework"].values()),
               f"{label} global {st_name}.{key} sum")
        if g["status"] == "unavailable":
            check(g["success_rate"] is None, f"{label} global {st_name} unavailable rate null")
        else:
            eq(sum(g["unattempted_reasons"].values()), g["unattempted"],
               f"{label} global {st_name} unattempted reasons")
            eq(sum(g["failure_reasons"].values()), g["failure"],
               f"{label} global {st_name} failure reasons")
    ev = report["dependency_evidence"]
    if ev.get("gateway_status") == "available" and ev.get("nir_aco_status") == "available":
        eq(report["stages"]["nir"]["attempted"], report["stages"]["air_decode"]["success"],
           f"{label} nir attempted chain")
        eq(report["stages"]["aco_isa"]["attempted"], report["stages"]["nir"]["success"],
           f"{label} aco attempted chain")
    text = json.dumps(report)
    for bad in ("/" + "Users/", "/" + "home/", "zhazha" + "tao", "stage3-" + "phase0",
                "mesa-" + "min"):
        check(bad not in text, f"{label} privacy token absent from report")
    json.dumps(report, sort_keys=True)


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def test_manifest_and_path_confinement(tmp: pathlib.Path):
    section("manifest and path confinement")
    files = {"a.metallib": b"MTLB" + b"\0" * 100}
    roots, res = setup_fake_fw(tmp, "QuartzCore", files)
    m = manifest_for("QuartzCore", [{"root": "Resources", "file": "a.metallib"}])
    budget = T.Budget(10_000_000)
    containers, info = T.resolve_inputs(m, roots=roots, budget=budget, limits=m["limits"])
    eq(len(containers), 1, "single input resolved")
    eq(info["QuartzCore"]["status"], "ok", "framework ok")
    eq(info["QuartzCore"]["inputs_present"], 1, "one present")

    # duplicate path via Resources and Versions/Current/Resources
    m2 = manifest_for("QuartzCore", [
        {"root": "Resources", "file": "a.metallib"},
        {"root": "Versions/Current/Resources", "file": "a.metallib"},
    ])
    c2, i2 = T.resolve_inputs(m2, roots=roots, budget=T.Budget(10_000_000), limits=m2["limits"])
    eq(len(c2), 1, "duplicate resolved path excluded")
    eq(i2["QuartzCore"]["inputs_duplicate_excluded"], 1, "duplicate path counted")
    eq(i2["QuartzCore"]["duplicate_reasons"].get("duplicate_path"), 1, "duplicate path reason")

    # duplicate content
    (res / "b.metallib").write_bytes(files["a.metallib"])
    m3 = manifest_for("QuartzCore", [
        {"root": "Resources", "file": "a.metallib"},
        {"root": "Resources", "file": "b.metallib"},
    ])
    c3, i3 = T.resolve_inputs(m3, roots=roots, budget=T.Budget(10_000_000), limits=m3["limits"])
    eq(len(c3), 1, "duplicate content excluded")
    eq(i3["QuartzCore"]["duplicate_reasons"].get("duplicate_content"), 1, "duplicate content reason")

    # hardlink duplicate inode
    os.link(res / "a.metallib", res / "c.metallib")
    m4 = manifest_for("QuartzCore", [
        {"root": "Resources", "file": "a.metallib"},
        {"root": "Resources", "file": "c.metallib"},
    ])
    c4, i4 = T.resolve_inputs(m4, roots=roots, budget=T.Budget(10_000_000), limits=m4["limits"])
    eq(len(c4), 1, "duplicate inode excluded")
    eq(i4["QuartzCore"]["duplicate_reasons"].get("duplicate_inode"), 1, "duplicate inode reason")

    # symlink escape outside framework must be rejected
    outside = tmp / "outside.bin"
    outside.write_bytes(b"outside data")
    (res / "escape.metallib").symlink_to(outside)
    m5 = manifest_for("QuartzCore", [{"root": "Resources", "file": "escape.metallib"}])
    c5, i5 = T.resolve_inputs(m5, roots=roots, budget=T.Budget(10_000_000), limits=m5["limits"])
    eq(len(c5), 0, "symlink escape not accepted")
    eq(i5["QuartzCore"]["inputs_missing"], 1, "symlink escape missing")
    eq(i5["QuartzCore"]["status"], "unavailable", "symlink escape status unavailable")
    rej = i5["QuartzCore"].get("rejected", [])
    check(any(x.get("reason") == "symlink_escape_framework" for x in rej), "symlink escape reason recorded")

    # traversal rejected by manifest validation
    m6 = manifest_for("QuartzCore", [{"root": "Resources", "file": "../a.metallib"}])
    bad = False
    try:
        T._validate_rel_path("../a.metallib")
    except T.ManifestError:
        bad = True
    check(bad, "path traversal rejected")

    # disallowed framework/root rejected by load_manifest
    tmp_manifest = tmp / "bad_manifest.json"
    tmp_manifest.write_text(json.dumps({
        "schema": T.MANIFEST_SCHEMA, "baseline": T.BASELINE,
        "frameworks": {"Other": {"inputs": [{"root": "Resources", "file": "a.metallib"}]}},
        "limits": {},
    }), encoding="utf-8")
    bad = False
    try:
        T.load_manifest(tmp_manifest)
    except T.ManifestError:
        bad = True
    check(bad, "disallowed framework rejected")
    tmp_manifest.write_text(json.dumps({
        "schema": T.MANIFEST_SCHEMA, "baseline": T.BASELINE,
        "frameworks": {"QuartzCore": {"inputs": [{"root": "bin", "file": "a.metallib"}]}},
        "limits": {},
    }), encoding="utf-8")
    bad = False
    try:
        T.load_manifest(tmp_manifest)
    except T.ManifestError:
        bad = True
    check(bad, "disallowed resource root rejected")

    # missing file -> UNAVAILABLE, not zero
    m7 = manifest_for("QuartzCore", [{"root": "Resources", "file": "absent.metallib"}])
    c7, i7 = T.resolve_inputs(m7, roots=roots, budget=T.Budget(10_000_000), limits=m7["limits"])
    eq(len(c7), 0, "missing input not enumerated")
    eq(i7["QuartzCore"]["status"], "unavailable", "missing input unavailable")
    eq(i7["QuartzCore"]["unavailable_reason"], "input_missing", "missing reason")

    # read budget exhaustion marked unavailable, never parsed
    m8 = manifest_for("QuartzCore", [{"root": "Resources", "file": "a.metallib"}])
    c8, i8 = T.resolve_inputs(m8, roots=roots, budget=T.Budget(4), limits=m8["limits"])
    eq(len(c8), 0, "budget exhausted no container")
    rej8 = i8["QuartzCore"].get("rejected", [])
    check(any(x.get("reason") == "read_budget_exhausted" for x in rej8), "read budget reason")


def test_inventory_parser_and_dedupe(tmp: pathlib.Path):
    section("MTLB parser, dedupe, truncation and FAT/Mach-O inventory")
    base = tmp / "inv"
    base.mkdir(parents=True, exist_ok=True)
    raw1 = b"BC\xc0\xde" + bytes(range(64))
    raw2 = b"BC\xc0\xde" + bytes(reversed(range(64)))

    # shared module: two entries reference one wrapper; metadata-only entry
    mtlb_shared = build_mtlb([
        {"name": "shared_a", "typ": 2, "raw": raw1, "share": None},
        {"name": "shared_b", "typ": 2, "raw": None, "share": 0},
        {"name": "meta_only", "typ": 2, "raw": None},
    ])
    p = base / "shared.metallib"
    p.write_bytes(mtlb_shared)
    manifest = manifest_for("QuartzCore", [{"root": "Resources", "file": "shared.metallib"}])
    roots, _ = setup_fake_fw(base, "QuartzCore", {"shared.metallib": mtlb_shared})
    inv = T.Inventory(manifest, manifest["limits"], T.Budget(10_000_000))
    containers, _ = T.resolve_inputs(manifest, roots=roots, budget=inv.budget, limits=manifest["limits"])
    eq(len(containers), 1, "shared container resolved")
    T.inventory_container(inv, containers[0])
    f = inv.frameworks["QuartzCore"]
    eq(f["entries_occurrences"], 2, "two bitcode entry occurrences")
    eq(f["entries_unique"], 2, "two unique bitcode entries")
    eq(f["modules_occurrences"], 2, "module referenced twice")
    eq(f["modules_unique"], 1, "one unique module for shared wrapper")
    eq(f["metadata_entries_without_bitcode"], 1, "metadata-only OFFT=-1 entry counted")
    eq(f["entries_mapped_type"], 2, "mapped compute entries")

    # duplicate entry across two containers with different container content
    mtlb_dup = build_mtlb([
        {"name": "shared_a", "typ": 2, "raw": raw1, "share": None},
    ])
    roots2, _ = setup_fake_fw(base / "dup", "QuartzCore", {
        "a.metallib": mtlb_shared,
        "b.metallib": mtlb_dup,
    })
    m2 = manifest_for("QuartzCore", [
        {"root": "Resources", "file": "a.metallib"},
        {"root": "Resources", "file": "b.metallib"},
    ])
    inv2 = T.Inventory(m2, m2["limits"], T.Budget(10_000_000))
    c2, _ = T.resolve_inputs(m2, roots=roots2, budget=inv2.budget, limits=m2["limits"])
    eq(len(c2), 2, "two distinct containers")
    for c in c2:
        T.inventory_container(inv2, c)
    f2 = inv2.frameworks["QuartzCore"]
    eq(f2["entries_occurrences"], 3, "duplicate entry occurrence counted")
    eq(f2["entries_unique"], 2, "duplicate entry excluded from unique")
    eq(f2["entries_duplicate_excluded"], 1, "duplicate entry counter")

    # truncated header / size mismatch
    bad_mtlb = bytearray(mtlb_shared)
    struct.pack_into("<Q", bad_mtlb, 0x10, len(bad_mtlb) + 100)
    roots3, _ = setup_fake_fw(base / "trunc", "QuartzCore", {"t.metallib": bytes(bad_mtlb)})
    m3 = manifest_for("QuartzCore", [{"root": "Resources", "file": "t.metallib"}])
    inv3 = T.Inventory(m3, m3["limits"], T.Budget(10_000_000))
    c3, _ = T.resolve_inputs(m3, roots=roots3, budget=inv3.budget, limits=m3["limits"])
    T.inventory_container(inv3, c3[0])
    f3 = inv3.frameworks["QuartzCore"]
    eq(f3["entries_unique"], 0, "truncated container has no entries")
    eq(f3["container_parse_failures"].get("mtlb_size_mismatch"), 1, "mtlb truncated reason")
    eq(f3["slices_mtlb"], 1, "mtlb slice counted")

    # truncated metadata block
    bad_block = bytearray(mtlb_shared)
    struct.pack_into("<I", bad_block, 0x5C, 5000)
    roots4, _ = setup_fake_fw(base / "trunc2", "QuartzCore", {"t2.metallib": bytes(bad_block)})
    m4 = manifest_for("QuartzCore", [{"root": "Resources", "file": "t2.metallib"}])
    inv4 = T.Inventory(m4, m4["limits"], T.Budget(10_000_000))
    c4, _ = T.resolve_inputs(m4, roots=roots4, budget=inv4.budget, limits=m4["limits"])
    T.inventory_container(inv4, c4[0])
    eq(inv4.frameworks["QuartzCore"]["container_parse_failures"].get("metadata_block_truncated"), 1,
       "metadata block truncated reason")

    # invalid wrapper magic
    bad_w = bytearray(mtlb_shared)
    base_off = struct.unpack_from("<Q", bad_w, 0x48)[0]
    bad_w[base_off] = 0x00
    roots5, _ = setup_fake_fw(base / "badw", "QuartzCore", {"w.metallib": bytes(bad_w)})
    m5 = manifest_for("QuartzCore", [{"root": "Resources", "file": "w.metallib"}])
    inv5 = T.Inventory(m5, m5["limits"], T.Budget(10_000_000))
    c5, _ = T.resolve_inputs(m5, roots=roots5, budget=inv5.budget, limits=m5["limits"])
    T.inventory_container(inv5, c5[0])
    f5 = inv5.frameworks["QuartzCore"]
    eq(f5["entries_valid_wrapper"], 0, "corrupt shared wrapper invalidates both shared entries")
    eq(f5["entries_invalid_wrapper"], 2, "both shared entries invalid wrapper")
    eq(f5["container_parse_failures"].get("entry_wrapper_bad_magic"), 2, "invalid wrapper reason")
    eq(f5["metadata_entries_without_bitcode"], 1, "metadata-only ignored for wrapper errors")

    # FAT with MTLB slice + compiled Mach-O slice containing metadata-only MTLB and helper/visible symbols
    embedded_meta = build_mtlb([{"name": "embedded_meta", "typ": 2, "raw": None}])
    vis = build_mini_visible([
        "_agc.helper_alpha", "_visible_entry", "_visible_entry@md", "_agc.helper_alpha@md",
    ])
    macho = build_macho_slice({"__metallib": embedded_meta, "__visible": vis})
    mtlb_slice = build_mtlb([{"name": "fat_entry", "typ": 0, "raw": raw2, "share": None}])
    fat = build_fat([mtlb_slice, macho])
    roots6, _ = setup_fake_fw(base / "fat", "QuartzCore", {"fat.metallib": fat})
    m6 = manifest_for("QuartzCore", [{"root": "Resources", "file": "fat.metallib"}])
    inv6 = T.Inventory(m6, m6["limits"], T.Budget(10_000_000))
    c6, _ = T.resolve_inputs(m6, roots=roots6, budget=inv6.budget, limits=m6["limits"])
    T.inventory_container(inv6, c6[0])
    f6 = inv6.frameworks["QuartzCore"]
    eq(f6["slices_total"], 2, "fat two slices")
    eq(f6["slices_mtlb"], 1, "fat mtlb slice")
    eq(f6["slices_compiled_macho"], 1, "fat compiled slice")
    eq(f6["entries_unique"], 1, "fat mtlb bitcode entry")
    eq(f6["compiled_macho_slices"], 1, "compiled slice counted non-enumerable")
    eq(f6["embedded_metadata_only_mtlb_unique"], 1, "embedded metadata-only mtlb unique")
    eq(f6["embedded_metadata_only_entries_occurrences"], 1, "embedded metadata-only entries")
    eq(f6["embedded_bitcode_mtlb_unique"], 0, "no embedded bitcode")
    eq(f6["helper_symbols_unique"], 1, "helper symbol extracted")
    eq(f6["helper_symbols_occurrences"], 1, "helper symbol occurrence dedupe @md")
    eq(f6["visible_symbols_unique"], 1, "visible symbol extracted")
    eq(f6["visible_symbols_occurrences"], 1, "visible symbol @md deduped")

    # FAT with embedded bitcode-bearing metallib (shared content dedupe across slices)
    emb_bc = build_mtlb([{"name": "emb_k", "typ": 2, "raw": raw1, "share": None}])
    macho_bc = build_macho_slice({"__metallib": emb_bc})
    fat_bc = build_fat([macho_bc, build_macho_slice({"__metallib": emb_bc,
                                                     "__visible": build_mini_visible(["_ub_vis"])})])
    roots7, _ = setup_fake_fw(base / "fatbc", "QuartzCore", {"fatbc.metallib": fat_bc})
    m7 = manifest_for("QuartzCore", [{"root": "Resources", "file": "fatbc.metallib"}])
    inv7 = T.Inventory(m7, m7["limits"], T.Budget(10_000_000))
    c7, _ = T.resolve_inputs(m7, roots=roots7, budget=inv7.budget, limits=m7["limits"])
    T.inventory_container(inv7, c7[0])
    f7 = inv7.frameworks["QuartzCore"]
    eq(f7["embedded_mtlb_occurrences"], 2, "embedded mtlb occurrences")
    eq(f7["embedded_mtlb_duplicate_excluded"], 1, "embedded duplicate content excluded")
    eq(f7["embedded_bitcode_mtlb_unique"], 1, "one unique embedded bitcode mtlb")
    eq(f7["entries_occurrences_embedded"], 1, "embedded entry counted once")
    eq(f7["entries_unique_embedded"], 1, "embedded entry unique")

    # FAT bounds / unknown container magic
    bad_fat = bytearray(fat)
    struct.pack_into(">I", bad_fat, 8 + 12, len(bad_fat) + 4096)  # slice 0 size OOB
    roots8, _ = setup_fake_fw(base / "badfat", "QuartzCore", {"bf.metallib": bytes(bad_fat)})
    m8 = manifest_for("QuartzCore", [{"root": "Resources", "file": "bf.metallib"}])
    inv8 = T.Inventory(m8, m8["limits"], T.Budget(10_000_000))
    c8, _ = T.resolve_inputs(m8, roots=roots8, budget=inv8.budget, limits=m8["limits"])
    T.inventory_container(inv8, c8[0])
    eq(inv8.frameworks["QuartzCore"]["container_parse_failures"].get("fat_slice_out_of_bounds"), 1,
       "fat slice bounds rejected")
    roots9, _ = setup_fake_fw(base / "unk", "QuartzCore", {"u.metallib": b"NOPE" + b"\0" * 64})
    m9 = manifest_for("QuartzCore", [{"root": "Resources", "file": "u.metallib"}])
    inv9 = T.Inventory(m9, m9["limits"], T.Budget(10_000_000))
    c9, _ = T.resolve_inputs(m9, roots=roots9, budget=inv9.budget, limits=m9["limits"])
    T.inventory_container(inv9, c9[0])
    eq(inv9.frameworks["QuartzCore"]["container_parse_failures"].get("unsupported_container_magic"), 1,
       "unknown container magic rejected")


def test_stage_sampling_fake_probe(tmp: pathlib.Path):
    section("stage chain, sampling, duplicate, timeout and abnormal probe handling")
    fake = tmp / "fake_probe.py"
    fake.write_text(FAKE_PROBE, encoding="utf-8")
    raw = b"BC\xc0\xde" + b"\x11" * 16
    mtlb = build_mtlb([
        {"name": "good_a", "typ": 2, "raw": raw, "share": None},
        {"name": "nirfail_a", "typ": 2, "raw": b"BC\xc0\xde" + b"\x22" * 16, "share": None},
        {"name": "acofail_a", "typ": 2, "raw": b"BC\xc0\xde" + b"\x33" * 16, "share": None},
        {"name": "bad_a", "typ": 2, "raw": b"BC\xc0\xde" + b"\x44" * 16, "share": None},
        {"name": "good_b", "typ": 0, "raw": b"BC\xc0\xde" + b"\x55" * 16, "share": None},
    ])
    roots, _ = setup_fake_fw(tmp / "stage", "QuartzCore", {"s.metallib": mtlb})
    limits = default_limits(max_entries_per_framework=10, max_entries_total=10,
                            timeout_per_entry_sec=2.0, max_read_bytes_total=10_000_000)
    manifest = manifest_for("QuartzCore", [{"root": "Resources", "file": "s.metallib"}], limits)

    def run(mode="ok", lim=None):
        return T.run_corpus(manifest_obj=manifest, roots=roots,
                            limits_override=lim or {}, probe_cmd=[sys.executable, "-B", str(fake),
                                                                   "--mode", mode],
                            deps_override=fake_deps(), use_build=False,
                            cache_parent=tmp, required_frameworks=("QuartzCore",))

    report, code = run("ok")
    eq(code, 0, "fake probe exit 0")
    eq(report["status"], "OK", "fake probe status OK")
    st = report["stages"]
    eq(st["air_decode"]["attempted"], 5, "all 5 decode attempted")
    eq(st["air_decode"]["success"], 4, "4 decode successes (nirfail/acofail/good x2)")
    eq(st["air_decode"]["failure"], 1, "1 decode failure")
    eq(st["air_decode"]["failure_reasons"].get("decode_unsupported_block:block=13"), 1, "decode reason")
    eq(st["nir"]["attempted"], 4, "nir attempted chain")
    eq(st["nir"]["success"], 3, "nir success count")
    eq(st["nir"]["failure"], 1, "nir failure count")
    eq(st["nir"]["failure_reasons"].get("dylib_nir_validation"), 1, "nir failure reason")
    eq(st["aco_isa"]["attempted"], 3, "aco attempted chain")
    eq(st["aco_isa"]["success"], 2, "aco success count")
    eq(st["aco_isa"]["failure"], 1, "aco failure count")
    eq(st["aco_isa"]["failure_reasons"].get("dylib_aco_refusal"), 1, "aco failure reason")
    eq(report["inventory"]["bitcode_entries"]["by_type"], {"0": 1, "2": 4}, "by_type unique")
    assert_report_consistency(report, "fake-success")

    # sampling cap: per-framework 2, total 2 -> attempted 2, not_sampled 3
    r_cap, _ = run("ok", {"max_entries_per_framework": 2, "max_entries_total": 2})
    eq(r_cap["stages"]["air_decode"]["attempted"], 2, "sampling cap attempted")
    eq(r_cap["stages"]["air_decode"]["unattempted_reasons"].get("not_sampled"), 3, "not_sampled count")
    eq(r_cap["stages"]["nir"]["unattempted_reasons"].get("air_decode_failure", 0) +
       r_cap["stages"]["nir"]["unattempted_reasons"].get("not_sampled", 0), 3,
       "nir unattempted composition")
    assert_report_consistency(r_cap, "fake-cap")

    # global total cap trimming across frameworks (single fw here)
    r_cap2, _ = run("ok", {"max_entries_per_framework": 5, "max_entries_total": 3})
    eq(r_cap2["stages"]["air_decode"]["attempted"], 3, "global total cap")

    # repeat determinism
    r_a, _ = run("ok", {"max_entries_per_framework": 3, "max_entries_total": 3})
    r_b, _ = run("ok", {"max_entries_per_framework": 3, "max_entries_total": 3})
    eq(T.sanitize_summary(r_a), T.sanitize_summary(r_b), "repeat summary deterministic")

    # oversize entry bound
    r_over, _ = run("ok", {"max_entry_bytes": 8})
    eq(r_over["inventory"]["bitcode_entries"]["oversize"], 5, "all wrappers over tiny entry bound")
    eq(r_over["stages"]["air_decode"]["attempted"], 0, "oversize entries not attempted")
    eq(r_over["stages"]["air_decode"]["unattempted_reasons"].get("entry_oversize"), 5, "oversize reason")
    check(r_over["stages"]["air_decode"]["success_rate"] is None, "no fake rate for zero attempts")
    assert_report_consistency(r_over, "fake-oversize")

    # timeout
    r_to, code_to = run("sleep", {"timeout_per_entry_sec": 0.25, "max_entries_per_framework": 1,
                                  "max_entries_total": 1})
    check(code_to == 0, "timeout run still completes")
    eq(r_to["runtime"]["probe_timeouts"], 1, "timeout counted")
    eq(r_to["stages"]["air_decode"]["failure_reasons"].get("probe_timeout"), 1, "timeout failure reason")
    assert_report_consistency(r_to, "fake-timeout")

    # abnormal exit
    r_ex, _ = run("exit", {"max_entries_per_framework": 1, "max_entries_total": 1})
    eq(r_ex["runtime"]["probe_abnormal_exits"], 1, "abnormal exit counted")
    eq(r_ex["stages"]["air_decode"]["failure_reasons"].get("probe_abnormal_exit:7"), 1, "abnormal reason")
    assert_report_consistency(r_ex, "fake-exit")

    # garbage output
    r_gb, _ = run("garbage", {"max_entries_per_framework": 1, "max_entries_total": 1})
    eq(r_gb["stages"]["air_decode"]["failure_reasons"].get("probe_bad_output"), 1, "bad output reason")
    assert_report_consistency(r_gb, "fake-garbage")

    # security violation from forbidden call counter
    r_v, code_v = run("violate", {"max_entries_per_framework": 1, "max_entries_total": 1})
    eq(code_v, 3, "forbidden violation exit 3")
    eq(r_v["status"], "SECURITY_OR_CONSISTENCY_FAILURE", "forbidden violation status")
    check("forbidden_call_count" in r_v["runtime"]["security_violations"], "forbidden violation recorded")

    # dependency unavailable: no probe calls, stages UNAVAILABLE, null rates, exit 2
    deps_un = fake_deps()
    deps_un["nir_aco"] = {"status": "unavailable", "reason": "mesa_env_unset"}
    r_un, code_un = T.run_corpus(manifest_obj=manifest, roots=roots, probe_cmd=[sys.executable, "-B", str(fake)],
                                 deps_override=deps_un, use_build=False, cache_parent=tmp,
                                 required_frameworks=("QuartzCore",))
    eq(code_un, 2, "unavailable dependency exit 2")
    eq(r_un["stages"]["air_decode"]["status"], "measured", "decode still measured")
    eq(r_un["stages"]["nir"]["status"], "unavailable", "nir unavailable")
    check(r_un["stages"]["nir"]["success_rate"] is None, "nir unavailable null rate")
    eq(r_un["stages"]["nir"]["unattempted_reasons"].get("dependency_unavailable"), 5,
       "nir dependency unattempted")
    # when gateway unavailable, decode unattempted & unavailable
    deps_gw = fake_deps()
    deps_gw["gateway"] = {"status": "unavailable", "reason": "missing"}
    r_gw, code_gw = T.run_corpus(manifest_obj=manifest, roots=roots, deps_override=deps_gw,
                                 use_build=False, cache_parent=tmp,
                                 required_frameworks=("QuartzCore",))
    eq(code_gw, 2, "gateway unavailable exit 2")
    eq(r_gw["stages"]["air_decode"]["status"], "unavailable", "decode unavailable")
    check(r_gw["stages"]["air_decode"]["success_rate"] is None, "decode unavailable null rate")
    eq(r_gw["stages"]["air_decode"]["unattempted_reasons"].get("dependency_unavailable"), 5,
       "decode dependency unattempted")
    assert_report_consistency(r_un, "fake-nir-unavailable")
    assert_report_consistency(r_gw, "fake-gw-unavailable")


def test_missing_inputs_and_bounds_stats(tmp: pathlib.Path):
    section("missing inputs UNAVAILABLE and stats consistency edges")
    roots, _ = setup_fake_fw(tmp / "miss", "QuartzCore", {"x.metallib": build_mtlb([
        {"name": "good_x", "typ": 2, "raw": b"BC\xc0\xde" + b"\x01" * 8, "share": None}])})
    manifest = manifest_for("QuartzCore", [{"root": "Resources", "file": "missing.metallib"}],
                            default_limits())
    fake = tmp / "fake_probe_min.py"
    fake.write_text(FAKE_PROBE, encoding="utf-8")
    r, code = T.run_corpus(manifest_obj=manifest, roots=roots, probe_cmd=[sys.executable, "-B", str(fake)],
                           deps_override=fake_deps(), use_build=False, cache_parent=tmp,
                           required_frameworks=("QuartzCore",))
    eq(code, 2, "missing input exit 2")
    eq(r["status"], "UNAVAILABLE", "missing input status")
    eq(r["per_framework"]["QuartzCore"]["status"], "unavailable", "missing fw unavailable")
    for st in T.MAP_STAGES:
        eq(r["per_framework"]["QuartzCore"]["stages"][st]["status"], "unavailable",
           f"missing fw stage {st} unavailable")
        check(r["per_framework"]["QuartzCore"]["stages"][st]["success_rate"] is None,
              f"missing fw stage {st} null rate")
    assert_report_consistency(r, "missing-input")
    # pure unattempted accounting check
    st = {"status": "measured", "denominator": 5, "attempted": 2, "success": 1, "failure": 1,
          "unattempted": 3, "unattempted_reasons": {"not_sampled": 2}}
    raised = False
    try:
        T._check_unattempted(st)
    except AssertionError:
        raised = True
    check(raised, "unattempted accounting mismatch asserted")
    # read budget exhaustion at pipeline level
    m2 = manifest_for("QuartzCore", [{"root": "Resources", "file": "x.metallib"}],
                      default_limits(max_read_bytes_total=2))
    r2, code2 = T.run_corpus(manifest_obj=m2, roots=roots, deps_override=fake_deps(),
                             use_build=False, cache_parent=tmp, required_frameworks=("QuartzCore",))
    eq(code2, 2, "read budget exhaustion exit 2")
    assert_report_consistency(r2, "read-budget")


def test_dependency_and_static_audits():
    section("dependency audit and static source audit")
    check("metal2vulkan" in " ".join(T.FORBIDDEN_DEP_SUBSTRINGS), "metal2vulkan forbidden token")
    check("vulkan" in " ".join(T.FORBIDDEN_DEP_SUBSTRINGS), "vulkan forbidden token")
    check("radeon" in " ".join(T.FORBIDDEN_DEP_SUBSTRINGS), "radeon forbidden token")
    check("turnip" in " ".join(T.FORBIDDEN_DEP_SUBSTRINGS), "turnip forbidden token")
    check("libllvm" in " ".join(T.FORBIDDEN_DEP_SUBSTRINGS), "libLLVM forbidden token")
    for sym in ("_LLVMParseBitcodeInContext2", "_vkCreateInstance", "_vulkan_x",
                "_radeon_ib_emit", "_turnip_foo", "_metal2vulkan_run", "_nvmtl_translate_xlate",
                "_nvmtl_run_air_opt"):
        check(T.FORBIDDEN_SYMBOL_RE.search(sym) is not None, f"forbidden symbol matches {sym}")
    for sym in ("_malloc", "_nvmtl_air_gateway_free", "_nullarc_air_nir_compile", "_open"):
        check(T.FORBIDDEN_SYMBOL_RE.search(sym) is None, f"normal symbol allowed {sym}")

    tool_src = TOOL_PATH.read_text(encoding="utf-8")
    check("os.walk" not in tool_src, "tool uses no os.walk")
    check("rglob" not in tool_src, "tool uses no rglob")
    check("glob(" not in tool_src, "tool uses no glob scan")
    check(not re.search(r"['\"]find['\"]", tool_src), "tool has no find command")
    check(not re.search(r"['\"]/(?:Volumes|Users|home|private/tmp)", tool_src),
          "tool has no volume-root or user-scan literal")
    check("SYSTEM_FRAMEWORK_ROOTS" in tool_src, "tool hard-codes allowed framework roots")
    check("ALLOWED_RESOURCE_ROOTS" in tool_src, "tool hard-codes allowed resource roots")
    check("symlink_escape_framework" in tool_src, "tool enforces symlink confinement")
    check("nvmtl_air_strict_compile_expected" in tool_src, "strict compile entry referenced")
    check("FORBIDDEN_DEP_SUBSTRINGS" in tool_src, "dependency denylist present")

    probe_src = (TOOL_DIR / "air_corpus_probe.c").read_text(encoding="utf-8")
    check("nvmtl_air_strict_compile_expected(" in probe_src, "probe calls production strict compile entry")
    check("path_has_forbidden_token" in probe_src, "probe has forbidden path denylist")
    check("strcmp(resolved, g_expected_dylib) != 0" in probe_src, "probe requires exact resolved dylib path")
    check("libnullarc_air_nir.dylib" in probe_src, "probe allows only mainline NIR dylib")
    check("dlsym(h, \"nullarc_air_nir_abi_version\")" in probe_src, "probe checks NIR ABI")
    check("forbidden_calls" in probe_src, "probe reports forbidden call counter")
    # Probe JSON never echoes entry names, input paths or raw diagnostics.
    json_prints = [part.split(";", 1)[0] for part in probe_src.split("printf(")[1:]]
    for chunk in json_prints:
        check("entry_name" not in chunk and "input_path" not in chunk, "probe JSON omits entry/path fields")

    build_src = (TOOL_DIR / "build_probe.sh").read_text(encoding="utf-8")
    check("build_gateway.sh" in build_src, "build reuses mainline gateway build")
    check("build_dylib.sh" in build_src, "build reuses mainline NIR/ACO dylib build")
    check("make " not in build_src, "build does not invoke full make/CI")


def test_artifact_audit_if_built():
    section("built artifact dependency evidence")
    # Build the probe/gateway (and NIR dylib only when Mesa env is available).
    env = dict(os.environ)
    try:
        proc = subprocess.run(["sh", str(TOOL_DIR / "build_probe.sh"), str(BUILD)],
                              cwd=str(ROOT), env=env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=180)
        check(proc.returncode == 0, "build_probe.sh succeeds")
    except (OSError, subprocess.TimeoutExpired) as exc:
        check(False, f"build_probe.sh executable: {exc}")
        return
    if not T.PROBE_BIN.is_file() or not T.GATEWAY_DYLIB.is_file():
        check(False, "probe and gateway artifacts built")
        return
    pa = T.audit_artifact(T.PROBE_BIN, "probe")
    ga = T.audit_artifact(T.GATEWAY_DYLIB, "gateway")
    check(pa["audit_ok"], "probe artifact audit ok")
    check(ga["audit_ok"], "gateway artifact audit ok")
    eq(ga["exported_symbol_count"], 11, "gateway exact export count")
    check(ga["dependencies_system_only"] is True, "gateway deps system only")
    check(pa["forbidden_dependency_matches"] == 0, "probe no forbidden deps")
    check(pa["forbidden_undefined_matches"] == 0, "probe no forbidden undefined symbols")
    check("libSystem.B.dylib" in pa["dependency_basenames"], "probe links only libSystem")
    mesa_dir = env.get("MESA_DIR") or ""
    mesa_build = env.get("MESA_BUILD") or ""
    ok, reason = T._mesa_libs_present(mesa_dir, mesa_build)
    if ok and T.NIR_DYLIB.is_file():
        na = T.audit_artifact(T.NIR_DYLIB, "nir_aco")
        check(na["audit_ok"], "nir dylib artifact audit ok")
        eq(na["exported_symbol_count"], 6, "nir exact export count")
        check(na["dependencies_system_only"] is True, "nir deps system only")
        check(na["forbidden_dependency_matches"] == 0, "nir no forbidden deps")
        check(na["forbidden_undefined_matches"] == 0, "nir no forbidden undefined symbols")
        selfcheck = subprocess.run([str(T.PROBE_BIN), "--selfcheck", "--dylib", str(T.NIR_DYLIB),
                                    "--cache-dir", str(BUILD)],
                                   cwd=str(ROOT), env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
                                   text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   timeout=30)
        eq(selfcheck.returncode, 0, "selfcheck exit 0")
        payload = json.loads(selfcheck.stdout.strip().splitlines()[-1])
        eq(payload["gateway_abi_version"], 3, "gateway ABI 3")
        eq(payload["decoder_contract_version"], 1, "decoder contract 1")
        eq(payload["dylib_loaded"], 1, "nir dylib loaded")
        eq(payload["dylib_exports_found"], 6, "nir exports found")
        eq(payload["dylib_abi_version"], 1, "nir compute ABI 1")
        eq(payload["dylib_graphics_abi_version"], 2, "nir graphics ABI 2")
        eq(payload["forbidden_calls"], 0, "selfcheck forbidden calls zero")
        eq(payload["dlopen_bad"], 0, "selfcheck bad dlopen zero")
    else:
        print(f"-- NIR/ACO dylib UNAVAILABLE for artifact audit ({reason}); skipped")


def test_fixture_end_to_end(tmp: pathlib.Path):
    section("synthetic MTLB -> AIR decode -> NIR -> real ACO ISA fixture")
    env = dict(os.environ)
    ok, reason = T._mesa_libs_present(env.get("MESA_DIR") or "", env.get("MESA_BUILD") or "")
    if not ok or not T.NIR_DYLIB.is_file():
        print(f"-- SKIP end-to-end fixture: NIR/ACO UNAVAILABLE ({reason}); no synthetic result substituted")
        return
    gen_src = ROOT / "tests" / "item330_fixture_gen.c"
    gen_bin = BUILD / "test_item330_fixture_gen"
    proc = subprocess.run(["cc", "-std=c11", "-O1", "-I", str(ROOT / "tests"),
                           "-I", str(ROOT / "src" / "nmplugin"), str(gen_src), "-o", str(gen_bin)],
                          cwd=str(ROOT), text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=60)
    eq(proc.returncode, 0, f"fixture generator compiles: {proc.stdout[:200]}")
    if proc.returncode != 0:
        return
    raw_path = tmp / "fixture.raw"
    proc = subprocess.run([str(gen_bin), str(raw_path)], text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    eq(proc.returncode, 0, "fixture generator runs")
    raw = raw_path.read_bytes()
    check(raw[:4] == b"BC\xc0\xde", "fixture raw AIR magic")
    mtlb = build_mtlb([{"name": "item319_add_one", "typ": 2, "raw": raw, "share": None}])
    roots, _ = setup_fake_fw(tmp / "e2e", "QuartzCore", {"fixture.metallib": mtlb})
    limits = default_limits(max_entries_per_framework=2, max_entries_total=2,
                            max_read_bytes_total=16 * 1024 * 1024, timeout_per_entry_sec=20,
                            timeout_total_sec=60, max_entry_bytes=2 * 1024 * 1024,
                            max_section_bytes=1024 * 1024)
    manifest = manifest_for("QuartzCore", [{"root": "Resources", "file": "fixture.metallib"}], limits)
    report, code = T.run_corpus(manifest_obj=manifest, roots=roots, use_build=True,
                                mesa_env=env, cache_parent=tmp,
                                required_frameworks=("QuartzCore",))
    eq(code, 0, "fixture pipeline exit 0")
    eq(report["status"], "OK", "fixture pipeline status OK")
    st = report["stages"]
    eq(st["mtlb"]["success"], 1, "fixture mtlb success")
    eq(st["air_decode"]["attempted"], 1, "fixture decode attempted")
    eq(st["air_decode"]["success"], 1, "fixture decode success")
    eq(st["nir"]["attempted"], 1, "fixture nir attempted")
    eq(st["nir"]["success"], 1, "fixture nir success")
    eq(st["aco_isa"]["attempted"], 1, "fixture aco attempted")
    eq(st["aco_isa"]["success"], 1, "fixture real ACO ISA success")
    eq(st["aco_isa"]["success_rate"], 1.0, "fixture aco rate")
    ev = report["dependency_evidence"]
    eq(ev["strict_entry"], "nvmtl_air_strict_compile_expected", "fixture uses strict compile entry")
    eq(ev["strict_gateway_abi_version"], 3, "fixture gateway abi")
    eq(ev["strict_decoder_contract_version"], 1, "fixture decoder contract")
    eq(ev["nir_aco_status"], "available", "fixture nir dep available")
    eq(ev["probe_runtime_forbidden_calls"], 0, "fixture forbidden calls zero")
    eq(ev["probe_runtime_dlopen_bad"], 0, "fixture dlopen bad zero")
    check(ev["all_audited_artifacts_system_only"] is True, "fixture artifacts system-only")
    eq(ev["metal2vulkan"]["dependency_matches"], 0, "fixture metal2vulkan zero")
    eq(ev["vulkan_turnip_radv_runtime"]["dependency_matches"], 0, "fixture vulkan/radv zero")
    eq(ev["libllvm"]["dependency_matches"], 0, "fixture libLLVM zero")
    eq(report["runtime"]["security_violations"], [], "fixture no security violations")
    blob = json.dumps(report)
    check("item319_add_one" not in blob, "entry name not leaked into report")
    check(str(tmp) not in blob, "temp path not leaked into report")
    assert_report_consistency(report, "fixture-e2e")
    leftovers = [p.name for p in tmp.iterdir() if p.name.startswith("cache-")]
    eq(leftovers, [], "isolated cache directories cleaned")
    # repeat determinism of end-to-end fixture summary
    report2, _ = T.run_corpus(manifest_obj=manifest, roots=roots, use_build=False,
                              mesa_env=env, cache_parent=tmp,
                              required_frameworks=("QuartzCore",))
    eq(T.sanitize_summary(report), T.sanitize_summary(report2), "fixture repeat summary deterministic")


def test_real_corpus_bounded(tmp: pathlib.Path):
    section("real system corpus bounded sample")
    missing = [fw for fw, base in T.SYSTEM_FRAMEWORK_ROOTS.items()
               if not os.path.isdir(os.path.join(base, "Resources"))]
    if missing:
        print(f"-- SKIP real corpus (system framework inputs absent: {missing}); UNAVAILABLE not 0%")
        return
    manifest = T.load_manifest(T.DEFAULT_MANIFEST)
    env = dict(os.environ)
    report, code = T.run_corpus(manifest_path=T.DEFAULT_MANIFEST,
                                limits_override={"max_entries_per_framework": 1,
                                                 "max_entries_total": 2,
                                                 "timeout_per_entry_sec": 15,
                                                 "timeout_total_sec": 90},
                                use_build=True, mesa_env=env, cache_parent=tmp)
    inv = report["inventory"]
    check(inv["bitcode_entries"]["unique"] >= 1, "real entries enumerated")
    check(inv["containers"]["present"] == inv["containers"]["unique"] or
          inv["containers"]["duplicate_excluded"] >= 0, "containers present")
    eq(inv["slices"]["unknown"], 0, "no unknown real slices")
    eq(inv["bitcode_entries"]["invalid_wrapper"], 0, "all real wrappers valid")
    check(inv["bitcode_entries"]["duplicate_excluded"] > 0, "content dedupe excludes duplicates")
    check(inv["non_enumerable"]["compiled_macho_slices"] > 0, "compiled slices separated")
    check(inv["non_enumerable"]["embedded_metadata_only_mtlb_containers_unique"] > 0,
          "metadata-only embedded mtlbs separated")
    check(report["stages"]["air_decode"]["attempted"] >= 1, "real decode attempts bounded >0")
    check(report["stages"]["air_decode"]["attempted"] <= 2, "real decode attempts bounded")
    if report["stages"]["air_decode"]["attempted"] > 0:
        eq(report["stages"]["air_decode"]["success"] + report["stages"]["air_decode"]["failure"],
           report["stages"]["air_decode"]["attempted"], "real decode outcomes sum")
    # Measured Apple AIR baseline after PR #301 PARAMATTR support: every
    # attempted real entry fails closed at the deferred TYPE_BLOCK semantic
    # consumer (block 17 records 6/10/16); block 13 and block 10 are no longer
    # the first error and no entry is reported as a decode success. The old
    # block-10 and pre-Item-339 block-17 distributions remain rejected negatives.
    air = report["stages"]["air_decode"]
    reasons = air["failure_reasons"]
    if air["attempted"] > 0:
        eq(air["success"], 0, "real decode success remains 0 (fail-closed)")
        eq(air["failure"], air["attempted"], "real decode failures equal attempts")
        check(not any("block=13" in r for r in reasons),
              "real decode block 13 is no longer the first error")
        check(not any("block=10" in r for r in reasons),
              "real decode block 10 is no longer the first error")
        check(reasons != {"decode_unsupported_block:block=10": air["attempted"]},
              "real decode old block 10 distribution rejected")
        check(reasons != {"decode_semantic_limit:block=17:record=1": air["attempted"]},
              "real decode old block 17 distribution rejected")
        eq(reasons, {"decode_unsupported_semantic:block=17:record=6": 1,
                     "decode_unsupported_semantic:block=17:record=10": 1},
           "real decode measured block 17 deferred-type first-error distribution")
    # Full 19-file/187-entry baseline recorded by Item 336 for the same manifest:
    # AIR decode 0/187 success with the measured block-17 first-error distribution;
    # NIR and real ACO ISA remain not attempted with null rates.
    corpus = json.loads((ROOT / "docs" / "item336-air-block13-summary.json").read_text(encoding="utf-8"))
    after = corpus["stage_comparison"]["after"]
    eq(after["air_decode"]["attempted"], 187, "full corpus AIR attempted 187")
    eq(after["air_decode"]["success"], 0, "full corpus AIR success 0/187")
    eq(after["air_decode"]["failure"], 187, "full corpus AIR failure 187/187")
    eq(after["air_decode"]["failure_reasons"],
       {"decode_semantic_limit:block=17:record=1": 181,
        "decode_unsupported_semantic:block=17:record=18": 3,
        "decode_unsupported_semantic:block=17:record=8": 3},
       "full corpus measured block 17 first-error distribution")
    check(not any("block=13" in r for r in after["air_decode"]["failure_reasons"]),
          "full corpus block 13 is no longer the first error")
    for stage in ("nir", "aco_isa"):
        eq(after[stage]["status"], "not_attempted", f"full corpus {stage} not attempted")
        eq(after[stage]["attempted"], 0, f"full corpus {stage} attempted 0")
        eq(after[stage]["success"], 0, f"full corpus {stage} success 0")
        check(after[stage]["success_rate"] is None, f"full corpus {stage} null success_rate")
    # Item 339 + PR #301 measured transition on the same 187 SHA sample: old
    # block-10 and pre-Item-339 block-17 distributions are rejected as current,
    # the measured block-17 deferred-type distribution is strict, AIR remains
    # 0/187 and NIR/ACO remain not_attempted/null.
    current = json.loads((ROOT / "docs" / "item339-air-type-table-summary.json").read_text(encoding="utf-8"))
    cur_after = current["stage_comparison"]["after"]
    eq(cur_after["air_decode"]["attempted"], 187, "item339 full corpus AIR attempted 187")
    eq(cur_after["air_decode"]["success"], 0, "item339 full corpus AIR success 0/187")
    eq(cur_after["air_decode"]["failure"], 187, "item339 full corpus AIR failure 187/187")
    eq(cur_after["air_decode"]["failure_reasons"],
       {"decode_unsupported_semantic:block=17:record=6": 81,
        "decode_unsupported_semantic:block=17:record=10": 72,
        "decode_unsupported_semantic:block=17:record=16": 34},
       "item339 full corpus measured block 17 deferred-type first-error distribution")
    check(cur_after["air_decode"]["failure_reasons"] != {"decode_unsupported_block:block=10": 187},
          "item339 old block 10 distribution rejected")
    check(cur_after["air_decode"]["failure_reasons"] != {
        "decode_semantic_limit:block=17:record=1": 181,
        "decode_unsupported_semantic:block=17:record=18": 3,
        "decode_unsupported_semantic:block=17:record=8": 3,
    }, "item339 old pre-339 block 17 distribution rejected")
    for stage in ("nir", "aco_isa"):
        st = cur_after[stage]
        eq(st["status"], "not_attempted", f"item339 full corpus {stage} not attempted")
        eq(st["attempted"], 0, f"item339 full corpus {stage} attempted 0")
        eq(st["success"], 0, f"item339 full corpus {stage} success 0")
        check(st["success_rate"] is None, f"item339 full corpus {stage} null success_rate")
    mesa_ok, _ = T._mesa_libs_present(env.get("MESA_DIR") or "", env.get("MESA_BUILD") or "")
    if mesa_ok and T.NIR_DYLIB.is_file():
        eq(report["status"], "OK", "real corpus status OK with Mesa available")
        eq(code, 0, "real corpus exit 0 with Mesa available")
        eq(report["stages"]["nir"]["status"],
           "measured" if report["stages"]["nir"]["attempted"] > 0 else "not_attempted",
           "real nir stage status")
        check(report["stages"]["nir"]["success_rate"] is None or
              report["stages"]["nir"]["attempted"] > 0, "real nir no fake rate")
    else:
        eq(report["status"], "UNAVAILABLE", "real corpus UNAVAILABLE without Mesa")
        eq(code, 2, "real corpus exit 2 without Mesa")
        eq(report["stages"]["nir"]["status"], "unavailable", "real nir unavailable without Mesa")
        check(report["stages"]["nir"]["success_rate"] is None, "real nir null rate without Mesa")
    for stage in ("nir", "aco_isa"):
        stage_report = report["stages"][stage]
        eq(stage_report["attempted"], 0, f"real {stage} attempted 0 while AIR decode fails")
        eq(stage_report["success"], 0, f"real {stage} success 0")
        check(stage_report["success_rate"] is None, f"real {stage} null success_rate")
    ev = report["dependency_evidence"]
    eq(ev["forbidden_dependency_matches_total"], 0, "real deps no forbidden")
    eq(ev["forbidden_undefined_matches_total"], 0, "real undefined no forbidden")
    eq(ev["probe_runtime_forbidden_calls"], 0, "real probe forbidden calls zero")
    eq(ev["probe_runtime_dlopen_bad"], 0, "real probe dlopen bad zero")
    eq(ev["legacy_backend_fallback"]["paths_executed"], 0, "real legacy fallback zero")
    blob = json.dumps(report)
    for bad in ("/" + "System/Library/", "/" + "Users/", "zhazha" + "tao",
                ".metallib", str(tmp)):
        check(bad not in blob, "no local/system path token in real report")
    assert_report_consistency(report, "real-corpus")
    # repeat run with same bounds should agree on summary counts (excluding none)
    report2, _ = T.run_corpus(manifest_path=T.DEFAULT_MANIFEST,
                              limits_override={"max_entries_per_framework": 1,
                                               "max_entries_total": 2,
                                               "timeout_per_entry_sec": 15,
                                               "timeout_total_sec": 90},
                              use_build=False, mesa_env=env, cache_parent=tmp)
    eq(T.sanitize_summary(report), T.sanitize_summary(report2), "real repeat summary deterministic")


def test_privacy_audit():
    section("privacy audit of committed deliverables")
    files = [
        TOOL_DIR / "air_corpus.py",
        TOOL_DIR / "air_corpus_probe.c",
        TOOL_DIR / "build_probe.sh",
        TOOL_DIR / "manifest.json",
        ROOT / "tests" / "test_item330_air_corpus.py",
        ROOT / "tests" / "item330_fixture_gen.c",
        ROOT / "docs" / "item330-air-corpus.md",
        ROOT / "docs" / "item330-air-corpus-summary.json",
    ]
    forbidden_host = ("/" + "Users/", "/" + "home/", "zhazha" + "tao",
                      "stage3-" + "phase0", "mesa-" + "min", "/" + "Volumes/",
                      "/" + "private/tmp", "\\" + "Users\\")
    for p in files:
        check(p.is_file(), f"deliverable exists: {p.relative_to(ROOT)}")
        if not p.is_file():
            continue
        raw = p.read_bytes()
        check(not raw.startswith(b"\x7fELF") and raw[:4] != b"BC\xc0\xde" and raw[:4] != b"\xcf\xfa\xed\xfe",
              f"deliverable is text not binary: {p.name}")
        check(b"BC\xc0\xde" not in raw, f"no raw AIR bitcode magic in {p.name}")
        text = raw.decode("utf-8", "replace")
        for tok in forbidden_host:
            check(tok not in text, f"no host path token {tok!r} in {p.name}")
    manifest = json.loads((TOOL_DIR / "manifest.json").read_text(encoding="utf-8"))
    eq(manifest["schema"], T.MANIFEST_SCHEMA, "committed manifest schema")
    eq(manifest["baseline"], T.BASELINE, "committed manifest baseline")
    summary_path = ROOT / "docs" / "item330-air-corpus-summary.json"
    if summary_path.is_file():
        summary = json.loads(summary_path.read_text(encoding="utf-8"))
        eq(summary["schema"], T.SUMMARY_SCHEMA, "committed summary schema")
        eq(summary["baseline"], T.BASELINE, "committed summary baseline")
        for key in ("inventory", "stages", "per_framework", "dependency_evidence",
                    "blockers", "recommendations", "limitations", "privacy"):
            check(key in summary, f"summary has {key}")
        check(summary["status"] in ("OK", "UNAVAILABLE", "SECURITY_OR_CONSISTENCY_FAILURE"),
              "summary status valid")
        st = summary["stages"]
        if st["nir"]["attempted"] == 0:
            check(st["nir"]["success_rate"] is None, "summary nir no fake 0%")
            check(st["aco_isa"]["success_rate"] is None, "summary aco no fake 0%")
        sblob = json.dumps(summary)
        check("item319_add_one" not in sblob, "summary has no fixture entry name")
        for sym in ("force_indirect_function_call_support", "const_sampler_heap_index"):
            check(sym not in sblob, f"summary has no real system helper symbol: {sym}")
        check("CIPortrait" not in sblob and "ci_uber" not in sblob, "summary has no system file names")
    # verify manifest input labels resolve nowhere outside the five frameworks
    for fw, block in manifest["frameworks"].items():
        check(fw in T.SYSTEM_FRAMEWORK_ROOTS, f"manifest framework allowed: {fw}")
        for item in block["inputs"]:
            check(item["root"] in T.ALLOWED_RESOURCE_ROOTS, f"manifest root allowed: {item['root']}")
            T._validate_rel_path(item["file"])


def main():
    BUILD.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="testtmp-", dir=str(BUILD)) as td:
        tmp = pathlib.Path(td)
        test_manifest_and_path_confinement(tmp)
        test_inventory_parser_and_dedupe(tmp)
        test_stage_sampling_fake_probe(tmp)
        test_missing_inputs_and_bounds_stats(tmp)
        test_dependency_and_static_audits()
        test_artifact_audit_if_built()
        test_fixture_end_to_end(tmp)
        test_real_corpus_bounded(tmp)
        test_privacy_audit()
    print(f"test_item330_air_corpus: {CHECKS} checks, {FAILURES} failures")
    if FAILURES:
        print("test_item330_air_corpus: FAIL", file=sys.stderr)
        return 1
    print("test_item330_air_corpus: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
