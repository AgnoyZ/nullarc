#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Offline assembler & fail-closed verifier for standalone NVMTLDriver.bundle.

Produces an offline staging layout:
  <out-dir>/PhxGPU/NVMTLDriver.bundle/Contents/Info.plist
  <out-dir>/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver
  <out-dir>/PhxGPU/nvmtl/libnullarc_air_nir.dylib
  <out-dir>/bundle_manifest.json

Supports pluggable driver binaries so strict standalone builds, P1-A zero-dep
production binaries, or diagnostic main-branch builds can all be staged and
audited with explicit provenance and zero-dependency classification:
  --driver-mode strict-standalone : (default) require 0 forbidden links,
                                    0 forbidden undefs, 0 forbidden anchor
                                    strings, 0 _posix_spawn, 0 LC_RPATH/weak/reexport.
  --driver-mode p1a-zero-dep      : same strict zero-dependency contract as
                                    strict-standalone, tagged as P1-A plug-in input.
  --driver-mode main-legacy-diag  : diagnostic-only staging for current main's
                                    NVMTLDriver.new; records legacy anchors
                                    explicitly and sets zero_dependency_eligible=False.

Fail-closed validation (`verify` subcommand or post-assembly gate) rejects:
  - missing Info.plist, missing Contents/MacOS/NVMTLDriver, missing libnullarc_air_nir.dylib
  - plutil -lint failure or invalid CFBundleIdentifier/Executable/PackageType/NSPrincipalClass/version
  - wrong Mach-O filetype (driver must be MH_BUNDLE, compiler dylib must be MH_DYLIB)
  - tampered libnullarc_air_nir.dylib install_name (must be @rpath/libnullarc_air_nir.dylib)
  - unexpected LC_RPATH, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB, or non-system deps
  - missing _OBJC_CLASS_$_NVMTLDevice in driver or export mismatch in compiler dylib
  - forbidden dependency links/symbols/strings in strict modes.

CPU-only offline tool: never writes /System, /Library, EFI, AuxKC, or opens any GPU/IOKit device.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import plistlib
import re
import shutil
import stat
import struct
import subprocess
import sys
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent
INFO_PLIST_TEMPLATE = ROOT / "src/nmplugin/Info.plist.in"
STRICT_AUDITOR = ROOT / "tools/audit_strict_air_zero_deps.py"

EXPECTED_BUNDLE_ID = "com.nullmoth.NVMTLDriver"
EXPECTED_EXECUTABLE = "NVMTLDriver"
EXPECTED_PRINCIPAL_CLASS = "NVMTLDevice"
EXPECTED_DYLIB_INSTALL_NAME = "@rpath/libnullarc_air_nir.dylib"

EXPECTED_DYLIB_EXPORTS: tuple[str, ...] = (
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_result_free",
)

MH_MAGIC_64 = 0xFEEDFACF
MH_DYLIB = 6
MH_BUNDLE = 8

FORBIDDEN_LIB_SUBSTRINGS: tuple[str, ...] = (
    "libLLVM",
    "libvulkan",
    "vulkan_radeon",
    "libnvk",
    "Turnip",
    "turnip",
    "libnvmtl_translate",
    "air-opt",
    "air-runtime",
    "metal2vulkan",
)


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

def verify_signed_input(path: pathlib.Path, expected_sha256: str | None, label: str) -> list[str]:
    errors: list[str] = []
    digest = sha256_file(path)
    if expected_sha256 and digest.lower() != expected_sha256.strip().lower():
        errors.append(f"{label} SHA-256 mismatch: got {digest}, expected {expected_sha256}")
    rc, _out, err = run_cmd(["codesign", "--verify", "--strict", "--verbose=2", str(path)])
    if rc != 0:
        errors.append(f"{label} codesign --verify --strict failed: {err.strip()}")
    return errors


def run_cmd(argv: list[str], *, timeout: int = 300) -> tuple[int, str, str]:
    p = subprocess.run(
        ["nice", "-n", "15"] + [str(a) for a in argv],
        capture_output=True,
        timeout=timeout,
    )
    return p.returncode, p.stdout.decode("latin-1"), p.stderr.decode("latin-1")


def read_macho_filetype(path: pathlib.Path) -> tuple[int | None, str | None]:
    try:
        with path.open("rb") as fp:
            hdr = fp.read(16)
        if len(hdr) < 16:
            return None, "file shorter than Mach-O header"
        magic, _cputype, _cpusubtype, filetype = struct.unpack("<IIII", hdr)
        if magic != MH_MAGIC_64:
            return None, f"unexpected Mach-O magic 0x{magic:08x} (expected 0x{MH_MAGIC_64:08x})"
        return filetype, None
    except OSError as exc:
        return None, str(exc)


def render_info_plist(
    template_path: pathlib.Path,
    *,
    short_version: str,
    bundle_version: str,
    bundle_id: str = EXPECTED_BUNDLE_ID,
    executable: str = EXPECTED_EXECUTABLE,
) -> bytes:
    if not template_path.is_file():
        raise FileNotFoundError(f"missing Info.plist template: {template_path}")
    text = template_path.read_text(encoding="utf-8")
    replacements = {
        "@CF_BUNDLE_EXECUTABLE@": executable,
        "@CF_BUNDLE_IDENTIFIER@": bundle_id,
        "@CF_BUNDLE_NAME@": executable,
        "@CF_BUNDLE_SHORT_VERSION@": short_version,
        "@CF_BUNDLE_VERSION@": bundle_version,
    }
    for key, val in replacements.items():
        text = text.replace(key, val)
    if "@" in text:
        unreplaced = re.findall(r"@[A-Z0-9_]+@", text)
        if unreplaced:
            raise ValueError(f"unreplaced template placeholders: {unreplaced}")
    return text.encode("utf-8")


def parse_otool_l(text: str, *, is_dylib: bool) -> tuple[str | None, list[str]]:
    entries: list[str] = []
    for line in text.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            entries.append(m.group(1))
    if is_dylib:
        if not entries:
            return None, []
        return entries[0], entries[1:]
    return None, entries


def parse_load_command_names(text: str) -> list[str]:
    return re.findall(r"^\s+cmd:\s+(LC_\S+)", text, flags=re.MULTILINE)


def verify_info_plist(plist_path: pathlib.Path) -> dict[str, Any]:
    errors: list[str] = []
    if not plist_path.is_file():
        return {"ok": False, "path": str(plist_path), "errors": [f"missing Info.plist: {plist_path}"]}

    rc_lint, out_lint, err_lint = run_cmd(["plutil", "-lint", str(plist_path)])
    if rc_lint != 0:
        errors.append(f"plutil -lint failed (rc={rc_lint}): {(out_lint + err_lint).strip()}")

    data: dict[str, Any] = {}
    try:
        data = plistlib.loads(plist_path.read_bytes())
        if not isinstance(data, dict):
            errors.append("Info.plist root is not a dictionary")
            data = {}
    except Exception as exc:
        errors.append(f"plistlib parse failed: {exc}")

    if data:
        if data.get("CFBundleIdentifier") != EXPECTED_BUNDLE_ID:
            errors.append(
                f"CFBundleIdentifier={data.get('CFBundleIdentifier')!r} "
                f"(expected {EXPECTED_BUNDLE_ID!r})"
            )
        if data.get("CFBundleExecutable") != EXPECTED_EXECUTABLE:
            errors.append(
                f"CFBundleExecutable={data.get('CFBundleExecutable')!r} "
                f"(expected {EXPECTED_EXECUTABLE!r})"
            )
        if data.get("CFBundlePackageType") != "BNDL":
            errors.append(
                f"CFBundlePackageType={data.get('CFBundlePackageType')!r} (expected 'BNDL')"
            )
        if data.get("NSPrincipalClass") != EXPECTED_PRINCIPAL_CLASS:
            errors.append(
                f"NSPrincipalClass={data.get('NSPrincipalClass')!r} "
                f"(expected {EXPECTED_PRINCIPAL_CLASS!r})"
            )
        for ver_key in ("CFBundleShortVersionString", "CFBundleVersion", "CFBundleInfoDictionaryVersion"):
            val = data.get(ver_key)
            if not isinstance(val, str) or not val.strip():
                errors.append(f"missing or empty {ver_key}")

    return {
        "ok": not errors,
        "path": str(plist_path),
        "sha256": sha256_file(plist_path),
        "plutil_rc": rc_lint,
        "plutil_output": (out_lint + err_lint).strip(),
        "bundle_id": data.get("CFBundleIdentifier"),
        "executable": data.get("CFBundleExecutable"),
        "package_type": data.get("CFBundlePackageType"),
        "principal_class": data.get("NSPrincipalClass"),
        "short_version": data.get("CFBundleShortVersionString"),
        "bundle_version": data.get("CFBundleVersion"),
        "errors": errors,
    }


def verify_staged_bundle(
    stage_dir: pathlib.Path,
    *,
    driver_mode: str = "strict-standalone",
) -> dict[str, Any]:
    errors: list[str] = []
    bundle_dir = stage_dir / "PhxGPU/NVMTLDriver.bundle"
    plist_path = bundle_dir / "Contents/Info.plist"
    driver_path = bundle_dir / "Contents/MacOS/NVMTLDriver"
    dylib_path = stage_dir / "PhxGPU/nvmtl/libnullarc_air_nir.dylib"

    plist_res = verify_info_plist(plist_path)
    if not plist_res["ok"]:
        errors.extend(plist_res["errors"])

    # Verify driver binary
    driver_info: dict[str, Any] = {"ok": False, "path": str(driver_path), "errors": []}
    if not driver_path.is_file():
        msg = f"missing bundle executable: {driver_path}"
        driver_info["errors"].append(msg)
        errors.append(msg)
    else:
        ft, ft_err = read_macho_filetype(driver_path)
        if ft_err:
            driver_info["errors"].append(f"driver Mach-O check failed: {ft_err}")
        elif ft != MH_BUNDLE:
            driver_info["errors"].append(
                f"driver Mach-O filetype={ft} (expected MH_BUNDLE={MH_BUNDLE})"
            )

        rc_ot, out_ot, err_ot = run_cmd(["otool", "-L", str(driver_path)])
        _, deps = parse_otool_l(out_ot, is_dylib=False) if rc_ot == 0 else (None, [])
        if rc_ot != 0:
            driver_info["errors"].append(f"driver otool -L failed: {err_ot.strip()}")
        for dep in deps:
            if any(tok.lower() in dep.lower() for tok in FORBIDDEN_LIB_SUBSTRINGS):
                driver_info["errors"].append(f"driver forbidden dep: {dep}")
            if not dep.startswith(("/usr/lib/", "/System/Library/")):
                driver_info["errors"].append(f"driver non-system dep: {dep}")

        rc_lc, out_lc, err_lc = run_cmd(["dyld_info", "-load_commands", str(driver_path)])
        lcs = parse_load_command_names(out_lc) if rc_lc == 0 else []
        if rc_lc != 0:
            driver_info["errors"].append(f"driver dyld_info failed: {err_lc.strip()}")
        for bad_lc in ("LC_RPATH", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB"):
            if bad_lc in lcs:
                driver_info["errors"].append(f"driver has disallowed load command {bad_lc}")

        rc_exp, out_exp, err_exp = run_cmd(["nm", "-gU", str(driver_path)])
        has_objc_class = "_OBJC_CLASS_$_NVMTLDevice" in out_exp if rc_exp == 0 else False
        if not has_objc_class:
            driver_info["errors"].append("driver missing exported symbol _OBJC_CLASS_$_NVMTLDevice")

        rc_aud, out_aud, err_aud = run_cmd(
            [
                sys.executable,
                "-B",
                str(STRICT_AUDITOR),
                "--format",
                "json",
                "--artifact",
                f"production-bundle={driver_path}",
            ]
        )
        aud_doc: dict[str, Any] | None = None
        if out_aud.strip():
            try:
                aud_doc = json.loads(out_aud)
            except json.JSONDecodeError as exc:
                driver_info["errors"].append(f"driver auditor JSON error: {exc}")
        art = (aud_doc or {}).get("artifacts", {}).get(str(driver_path), {})
        legacy_anchors = (art.get("strings") or {}).get("legacy_anchors") or []
        legacy_loader_syms = (art.get("nm") or {}).get("legacy_loader_symbols") or []
        if rc_aud != 0 or not art.get("ok"):
            driver_info["errors"].append(
                f"driver failed audit_strict_air_zero_deps (rc={rc_aud}): {err_aud.strip()[:200]}"
            )
        if driver_mode in ("strict-standalone", "p1a-zero-dep"):
            if legacy_anchors:
                driver_info["errors"].append(
                    f"strict driver mode forbids legacy anchor strings ({len(legacy_anchors)} found): "
                    f"{legacy_anchors[:5]}"
                )
            if "_posix_spawn" in legacy_loader_syms or "_posix_spawnp" in legacy_loader_syms:
                driver_info["errors"].append(
                    f"strict driver mode forbids subprocess import: {legacy_loader_syms}"
                )

        driver_info.update(
            {
                "ok": not driver_info["errors"],
                "size": driver_path.stat().st_size,
                "sha256": sha256_file(driver_path),
                "macho_filetype": ft,
                "otool_deps": deps,
                "has_objc_nvmtl_device": has_objc_class,
                "legacy_anchor_count": len(legacy_anchors),
                "legacy_anchors_sample": legacy_anchors[:8],
                "legacy_loader_symbols": legacy_loader_syms,
                "bundle_wide_zero_anchor": len(legacy_anchors) == 0,
            }
        )
        errors.extend(driver_info["errors"])

    # Verify compiler dylib
    dylib_info: dict[str, Any] = {"ok": False, "path": str(dylib_path), "errors": []}
    if not dylib_path.is_file():
        msg = f"missing compiler dylib: {dylib_path}"
        dylib_info["errors"].append(msg)
        errors.append(msg)
    else:
        ft, ft_err = read_macho_filetype(dylib_path)
        if ft_err:
            dylib_info["errors"].append(f"dylib Mach-O check failed: {ft_err}")
        elif ft != MH_DYLIB:
            dylib_info["errors"].append(
                f"dylib Mach-O filetype={ft} (expected MH_DYLIB={MH_DYLIB})"
            )

        rc_ot, out_ot, err_ot = run_cmd(["otool", "-L", str(dylib_path)])
        install_name, deps = parse_otool_l(out_ot, is_dylib=True) if rc_ot == 0 else (None, [])
        if rc_ot != 0:
            dylib_info["errors"].append(f"dylib otool -L failed: {err_ot.strip()}")
        if install_name != EXPECTED_DYLIB_INSTALL_NAME:
            dylib_info["errors"].append(
                f"dylib install_name={install_name!r} "
                f"(expected {EXPECTED_DYLIB_INSTALL_NAME!r})"
            )
        for dep in deps:
            if any(tok.lower() in dep.lower() for tok in FORBIDDEN_LIB_SUBSTRINGS):
                dylib_info["errors"].append(f"dylib forbidden dep: {dep}")
            if not dep.startswith(("/usr/lib/", "/System/Library/")):
                dylib_info["errors"].append(f"dylib non-system dep: {dep}")

        rc_lc, out_lc, err_lc = run_cmd(["dyld_info", "-load_commands", str(dylib_path)])
        lcs = parse_load_command_names(out_lc) if rc_lc == 0 else []
        if rc_lc != 0:
            dylib_info["errors"].append(f"dylib dyld_info failed: {err_lc.strip()}")
        for bad_lc in ("LC_RPATH", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB"):
            if bad_lc in lcs:
                dylib_info["errors"].append(f"dylib has disallowed load command {bad_lc}")

        rc_exp, out_exp, err_exp = run_cmd(["nm", "-gU", str(dylib_path)])
        exports: list[str] = []
        if rc_exp == 0:
            for line in out_exp.splitlines():
                parts = line.strip().split()
                if len(parts) >= 3 and parts[1] in ("T", "D", "S", "B", "C"):
                    exports.append(parts[2])
            exports = sorted(set(exports))
        else:
            dylib_info["errors"].append(f"dylib nm -gU failed: {err_exp.strip()}")
        if tuple(exports) != EXPECTED_DYLIB_EXPORTS:
            dylib_info["errors"].append(
                f"dylib exports mismatch: got={exports} expected={list(EXPECTED_DYLIB_EXPORTS)}"
            )

        rc_aud, out_aud, err_aud = run_cmd(
            [
                sys.executable,
                "-B",
                str(STRICT_AUDITOR),
                "--format",
                "json",
                "--artifact",
                f"compiler-dylib={dylib_path}",
            ]
        )
        aud_doc = None
        if out_aud.strip():
            try:
                aud_doc = json.loads(out_aud)
            except json.JSONDecodeError as exc:
                dylib_info["errors"].append(f"dylib auditor JSON error: {exc}")
        art = (aud_doc or {}).get("artifacts", {}).get(str(dylib_path), {})
        if rc_aud != 0 or not art.get("ok"):
            dylib_info["errors"].append(
                f"dylib failed audit_strict_air_zero_deps (rc={rc_aud}): {err_aud.strip()[:200]}"
            )

        dylib_info.update(
            {
                "ok": not dylib_info["errors"],
                "size": dylib_path.stat().st_size,
                "sha256": sha256_file(dylib_path),
                "macho_filetype": ft,
                "install_name": install_name,
                "otool_deps": deps,
                "exports": exports,
            }
        )
        errors.extend(dylib_info["errors"])

    # Reject unexpected extra Mach-O / legacy files under PhxGPU/
    allowed_rel_files = {
        "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist",
        "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
        "PhxGPU/nvmtl/libnullarc_air_nir.dylib",
    }
    extra_files: list[str] = []
    phxgpu = stage_dir / "PhxGPU"
    if phxgpu.is_dir():
        for p in sorted(phxgpu.rglob("*")):
            if p.is_file() or p.is_symlink():
                rel = p.relative_to(stage_dir).as_posix()
                if rel not in allowed_rel_files:
                    extra_files.append(rel)
    if extra_files:
        errors.append(f"unexpected extra files under PhxGPU/: {extra_files}")

    zero_dep_eligible = bool(
        not errors
        and driver_mode in ("strict-standalone", "p1a-zero-dep")
        and driver_info.get("bundle_wide_zero_anchor") is True
    )
    return {
        "schema": "nullarc-offline-nvmtl-bundle/1",
        "ok": not errors,
        "driver_mode": driver_mode,
        "zero_dependency_eligible": zero_dep_eligible,
        "stage_dir": str(stage_dir),
        "info_plist": plist_res,
        "driver": driver_info,
        "compiler_dylib": dylib_info,
        "extra_files": extra_files,
        "errors": errors,
    }


def assemble_bundle(
    *,
    out_dir: pathlib.Path,
    driver_binary: pathlib.Path,
    air_nir_dylib: pathlib.Path,
    driver_mode: str,
    short_version: str,
    bundle_version: str,
    template_path: pathlib.Path = INFO_PLIST_TEMPLATE,
    expected_driver_sha256: str | None = None,
    expected_compiler_sha256: str | None = None,
) -> dict[str, Any]:
    if not driver_binary.is_file():
        return {
            "schema": "nullarc-offline-nvmtl-bundle/1",
            "ok": False,
            "driver_mode": driver_mode,
            "zero_dependency_eligible": False,
            "errors": [f"REFUSED: missing driver binary: {driver_binary}"],
        }
    if not air_nir_dylib.is_file():
        return {
            "schema": "nullarc-offline-nvmtl-bundle/1",
            "ok": False,
            "driver_mode": driver_mode,
            "zero_dependency_eligible": False,
            "errors": [f"REFUSED: missing libnullarc_air_nir.dylib: {air_nir_dylib}"],
        }
    input_errors = verify_signed_input(driver_binary, expected_driver_sha256, "driver")
    input_errors += verify_signed_input(air_nir_dylib, expected_compiler_sha256, "compiler dylib")
    if input_errors:
        return {
            "schema": "nullarc-offline-nvmtl-bundle/1", "ok": False,
            "driver_mode": driver_mode, "zero_dependency_eligible": False,
            "errors": ["REFUSED: " + e for e in input_errors],
        }

    # Build cleanly inside out_dir/PhxGPU (never touch system paths)
    phxgpu = out_dir / "PhxGPU"
    if phxgpu.exists():
        shutil.rmtree(phxgpu)

    macos_dir = phxgpu / "NVMTLDriver.bundle/Contents/MacOS"
    nvmtl_dir = phxgpu / "nvmtl"
    macos_dir.mkdir(parents=True, exist_ok=True)
    nvmtl_dir.mkdir(parents=True, exist_ok=True)

    plist_bytes = render_info_plist(
        template_path,
        short_version=short_version,
        bundle_version=bundle_version,
    )
    plist_dst = phxgpu / "NVMTLDriver.bundle/Contents/Info.plist"
    plist_dst.write_bytes(plist_bytes)
    os.chmod(plist_dst, 0o644)

    driver_dst = macos_dir / EXPECTED_EXECUTABLE
    shutil.copyfile(driver_binary, driver_dst)
    os.chmod(driver_dst, 0o755)

    dylib_dst = nvmtl_dir / "libnullarc_air_nir.dylib"
    shutil.copyfile(air_nir_dylib, dylib_dst)
    os.chmod(dylib_dst, 0o755)

    report = verify_staged_bundle(out_dir, driver_mode=driver_mode)
    report["inputs"] = {
        "driver_binary_src": str(driver_binary),
        "driver_binary_sha256": sha256_file(driver_binary),
        "air_nir_dylib_src": str(air_nir_dylib),
        "air_nir_dylib_sha256": sha256_file(air_nir_dylib),
        "info_plist_template": str(template_path),
        "info_plist_template_sha256": sha256_file(template_path),
    }

    manifest_path = out_dir / "bundle_manifest.json"
    manifest_path.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    report["manifest_path"] = str(manifest_path)
    return report


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Offline assembler & fail-closed verifier for NVMTLDriver.bundle"
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_asm = sub.add_parser("assemble", help="Assemble and verify an offline NVMTLDriver.bundle stage")
    p_asm.add_argument("--out-dir", required=True, help="Offline staging output directory")
    p_asm.add_argument("--driver-binary", required=True, help="Path to NVMTLDriver Mach-O MH_BUNDLE")
    p_asm.add_argument("--air-nir-dylib", required=True, help="Path to LLVM-free libnullarc_air_nir.dylib")
    p_asm.add_argument(
        "--driver-mode",
        choices=("strict-standalone", "p1a-zero-dep", "main-legacy-diag"),
        default="strict-standalone",
        help="Validation mode for the driver binary",
    )
    p_asm.add_argument("--short-version", default="0.14.0", help="CFBundleShortVersionString")
    p_asm.add_argument("--bundle-version", default="36", help="CFBundleVersion")
    p_asm.add_argument("--template", default=str(INFO_PLIST_TEMPLATE), help="Info.plist.in template")
    p_asm.add_argument("--expected-driver-sha256", metavar="HEX")
    p_asm.add_argument("--expected-compiler-sha256", metavar="HEX")
    p_asm.add_argument("--json", action="store_true", help="Print JSON report to stdout")

    p_ver = sub.add_parser("verify", help="Fail-closed verification of an existing offline stage")
    p_ver.add_argument("--stage-dir", required=True, help="Existing offline staging directory")
    p_ver.add_argument(
        "--driver-mode",
        choices=("strict-standalone", "p1a-zero-dep", "main-legacy-diag"),
        default="strict-standalone",
        help="Validation mode for the driver binary",
    )
    p_ver.add_argument("--json", action="store_true", help="Print JSON report to stdout")

    args = ap.parse_args(argv)
    if args.cmd == "assemble":
        report = assemble_bundle(
            out_dir=pathlib.Path(args.out_dir).resolve(),
            driver_binary=pathlib.Path(args.driver_binary).resolve(),
            air_nir_dylib=pathlib.Path(args.air_nir_dylib).resolve(),
            driver_mode=args.driver_mode,
            short_version=args.short_version,
            bundle_version=args.bundle_version,
            template_path=pathlib.Path(args.template).resolve(),
            expected_driver_sha256=args.expected_driver_sha256,
            expected_compiler_sha256=args.expected_compiler_sha256,
        )
    else:
        report = verify_staged_bundle(
            pathlib.Path(args.stage_dir).resolve(),
            driver_mode=args.driver_mode,
        )

    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print(
            f"assemble_nvmtl_bundle_offline ({args.cmd}): ok={report['ok']} "
            f"mode={report['driver_mode']} "
            f"zero_dependency_eligible={report.get('zero_dependency_eligible')}"
        )
        for err in report.get("errors", []):
            print(f"  ERROR: {err}", file=sys.stderr)
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
