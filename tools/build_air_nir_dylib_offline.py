#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Offline LLVM-free builder and verifier for standalone libnullarc_air_nir.dylib.

Pre-audits the 8 external Mesa NIR/ACO static archives (confirming llvm=disabled
in Meson build options when present and zero undefined LLVM/Vulkan/Turnip/translator
symbols across every archive), invokes tools/stage3_air_nir_poc/build_dylib.sh
under nice -n 15, verifies the resulting Mach-O dylib via otool -L, dyld_info,
nm -gU (exact 6 ABI exports), nm -u, strings, and tools/audit_strict_air_zero_deps.py,
and optionally executes the CPU-only offline load/compile smoke test
(tools/air_nir_dylib_smoke.c).

Never links system or Homebrew libLLVM, never opens a GPU/IOKit device, never
mutates live system paths, and fails closed on any missing or forbidden input.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD_DYLIB_SH = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"
STRICT_AUDITOR = ROOT / "tools/audit_strict_air_zero_deps.py"
SMOKE_SRC = ROOT / "tools/air_nir_dylib_smoke.c"

REQUIRED_MESA_ARCHIVES: tuple[str, ...] = (
    "src/compiler/nir/libnir.a",
    "src/compiler/libcompiler.a",
    "src/amd/compiler/libaco.a",
    "src/amd/common/libamd_common.a",
    "src/amd/addrlib/libaddrlib.a",
    "src/util/libmesa_util.a",
    "src/util/blake3/libblake3.a",
    "src/c11/impl/libmesa_util_c11.a",
)

EXPECTED_EXPORTS: tuple[str, ...] = (
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_result_free",
)

FORBIDDEN_ARCHIVE_UNDEF_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(r"LLVM[A-Za-z0-9_]*"),
    re.compile(r"\b_?llvm[_A-Za-z0-9]*"),
    re.compile(r"vk[A-Z][A-Za-z0-9_]*"),
    re.compile(r"nvmtl_translate[A-Za-z0-9_]*"),
    re.compile(r"xlate_[A-Za-z0-9_]*"),
    re.compile(r"metal2vulkan", re.I),
)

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


def run_cmd(
    argv: list[str],
    *,
    env: dict[str, str] | None = None,
    timeout: int = 300,
) -> tuple[int, str, str]:
    p = subprocess.run(
        ["nice", "-n", "15"] + [str(a) for a in argv],
        capture_output=True,
        env=env,
        timeout=timeout,
    )
    return (
        p.returncode,
        p.stdout.decode("latin-1"),
        p.stderr.decode("latin-1"),
    )


def preaudit_mesa_archives(
    mesa_dir: pathlib.Path,
    mesa_build: pathlib.Path,
) -> dict[str, Any]:
    errors: list[str] = []
    if not mesa_dir.is_dir():
        errors.append(f"missing MESA_DIR: {mesa_dir}")
    if not mesa_build.is_dir():
        errors.append(f"missing MESA_BUILD: {mesa_build}")

    meson_llvm_opt: Any = None
    opts_path = mesa_build / "meson-info/intro-buildoptions.json"
    if opts_path.is_file():
        try:
            opts = json.loads(opts_path.read_text(encoding="utf-8"))
            for item in opts:
                if item.get("name") == "llvm":
                    meson_llvm_opt = item.get("value")
                    break
            if meson_llvm_opt != "disabled":
                errors.append(
                    f"Mesa build option llvm={meson_llvm_opt!r} (must be 'disabled')"
                )
        except (OSError, json.JSONDecodeError) as exc:
            errors.append(f"failed to parse {opts_path}: {exc}")

    missing_archives: list[str] = []
    archives_info: list[dict[str, Any]] = []
    for rel in REQUIRED_MESA_ARCHIVES:
        arch_path = mesa_build / rel
        if not arch_path.is_file():
            missing_archives.append(rel)
            errors.append(f"missing Mesa static archive: {arch_path}")
            continue
        rc, out, err = run_cmd(["nm", "-u", str(arch_path)])
        if rc != 0:
            errors.append(f"nm -u failed on {arch_path} (rc={rc}): {err.strip()[:200]}")
            continue
        forbidden_hits: list[str] = []
        for line in out.splitlines():
            s = line.strip()
            if not s or s.endswith(":"):
                continue
            for pat in FORBIDDEN_ARCHIVE_UNDEF_PATTERNS:
                if pat.search(s):
                    forbidden_hits.append(s)
                    break
        if forbidden_hits:
            errors.append(
                f"archive {rel} has forbidden undefined symbols: {forbidden_hits[:5]}"
            )
        archives_info.append(
            {
                "rel": rel,
                "path": str(arch_path),
                "size": arch_path.stat().st_size,
                "sha256": sha256_file(arch_path),
                "forbidden_undef_count": len(forbidden_hits),
                "forbidden_undef_sample": forbidden_hits[:5],
            }
        )

    return {
        "ok": not errors,
        "mesa_dir": str(mesa_dir),
        "mesa_build": str(mesa_build),
        "meson_llvm_option": meson_llvm_opt,
        "missing_archives": missing_archives,
        "archives": archives_info,
        "errors": errors,
    }


def parse_otool_l(text: str) -> tuple[str | None, list[str]]:
    lines = []
    for line in text.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            lines.append(m.group(1))
    if not lines:
        return None, []
    return lines[0], lines[1:]


def parse_nm_exports(text: str) -> list[str]:
    exports: list[str] = []
    for line in text.splitlines():
        parts = line.strip().split()
        if len(parts) >= 3 and parts[1] in ("T", "D", "S", "B", "C"):
            exports.append(parts[2])
    return sorted(set(exports))


def parse_nm_undefs(text: str) -> list[str]:
    syms: list[str] = []
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        m = re.match(r"^U\s+(\S+)$", s)
        if m:
            syms.append(m.group(1))
        elif len(s.split()) == 1 and s.startswith("_"):
            syms.append(s)
    return sorted(set(syms))


def verify_dylib(dylib_path: pathlib.Path) -> dict[str, Any]:
    errors: list[str] = []
    if not dylib_path.is_file():
        return {
            "ok": False,
            "path": str(dylib_path),
            "errors": [f"missing dylib: {dylib_path}"],
        }

    rc_ot, out_ot, err_ot = run_cmd(["otool", "-L", str(dylib_path)])
    install_name, deps = parse_otool_l(out_ot) if rc_ot == 0 else (None, [])
    if rc_ot != 0:
        errors.append(f"otool -L failed (rc={rc_ot}): {err_ot.strip()}")
    if install_name != "@rpath/libnullarc_air_nir.dylib":
        errors.append(
            f"unexpected install_name {install_name!r} "
            "(expected '@rpath/libnullarc_air_nir.dylib')"
        )
    if not deps:
        errors.append("otool -L returned no dependencies")
    for dep in deps:
        if any(tok.lower() in dep.lower() for tok in FORBIDDEN_LIB_SUBSTRINGS):
            errors.append(f"forbidden dylib dependency: {dep}")
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            errors.append(f"non-system dylib dependency: {dep}")

    rc_di, out_di, err_di = run_cmd(
        ["dyld_info", "-linked_dylibs", "-load_commands", str(dylib_path)]
    )
    if rc_di != 0:
        errors.append(f"dyld_info failed (rc={rc_di}): {err_di.strip()}")
    for forbidden_lc in ("LC_RPATH", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB"):
        if re.search(rf"\bcmd:\s*{forbidden_lc}\b", out_di):
            errors.append(f"unexpected load command {forbidden_lc} in compiler dylib")

    rc_exp, out_exp, err_exp = run_cmd(["nm", "-gU", str(dylib_path)])
    exports = parse_nm_exports(out_exp) if rc_exp == 0 else []
    if rc_exp != 0:
        errors.append(f"nm -gU failed (rc={rc_exp}): {err_exp.strip()}")
    if tuple(exports) != EXPECTED_EXPORTS:
        errors.append(
            f"exported symbols mismatch: got={exports} expected={list(EXPECTED_EXPORTS)}"
        )

    rc_u, out_u, err_u = run_cmd(["nm", "-u", str(dylib_path)])
    undefs = parse_nm_undefs(out_u) if rc_u == 0 else []
    if rc_u != 0:
        errors.append(f"nm -u failed (rc={rc_u}): {err_u.strip()}")
    forbidden_undefs: list[str] = []
    for sym in undefs:
        if sym in ("_dlopen", "_dlsym", "_dlclose", "_posix_spawn", "_posix_spawnp"):
            forbidden_undefs.append(sym)
            continue
        for pat in FORBIDDEN_ARCHIVE_UNDEF_PATTERNS:
            if pat.search(sym):
                forbidden_undefs.append(sym)
                break
    if forbidden_undefs:
        errors.append(f"forbidden undefined symbols: {forbidden_undefs[:10]}")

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
    auditor_doc: dict[str, Any] | None = None
    if out_aud.strip():
        try:
            auditor_doc = json.loads(out_aud)
        except json.JSONDecodeError as exc:
            errors.append(f"failed to parse strict auditor JSON: {exc}")
    auditor_ok = bool(
        rc_aud == 0
        and auditor_doc
        and auditor_doc.get("ok") is True
        and all(
            v.get("ok") is True
            for v in (auditor_doc.get("artifacts") or {}).values()
        )
    )
    if not auditor_ok:
        errors.append(
            f"audit_strict_air_zero_deps failed (rc={rc_aud}): {err_aud.strip()[:200]}"
        )

    return {
        "ok": not errors,
        "path": str(dylib_path),
        "size": dylib_path.stat().st_size,
        "sha256": sha256_file(dylib_path),
        "install_name": install_name,
        "otool_deps": deps,
        "exports": exports,
        "undef_count": len(undefs),
        "forbidden_undefs": forbidden_undefs,
        "strict_auditor_ok": auditor_ok,
        "errors": errors,
    }


def run_smoke_tests(
    dylib_path: pathlib.Path,
    *,
    work_dir: pathlib.Path,
    apple_vertex_ll: pathlib.Path | None = None,
) -> dict[str, Any]:
    smoke_bin = work_dir / "air_nir_dylib_smoke"
    rc_cc, out_cc, err_cc = run_cmd(
        [
            "xcrun",
            "clang",
            "-std=c11",
            "-arch",
            "x86_64",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O1",
            f"-I{ROOT / 'src/nmplugin'}",
            str(SMOKE_SRC),
            "-o",
            str(smoke_bin),
        ]
    )
    if rc_cc != 0:
        return {
            "ok": False,
            "compile_rc": rc_cc,
            "compile_stderr": err_cc.strip(),
            "run_rc": None,
            "stdout": "",
            "stderr": "",
        }

    cmd = [
        str(smoke_bin),
        "--dylib",
        str(dylib_path),
        "--compute-ll",
        str(ROOT / "tests/fixtures/stage3_air/vecadd.ll"),
        "--fragment-ll",
        str(ROOT / "tests/fixtures/stage3_air/gfx_ps_solid_color.ll"),
        "--unsupported-ll",
        str(ROOT / "tests/fixtures/stage3_air/phase18_compute_fc_unsupported_double.ll"),
    ]
    if apple_vertex_ll is not None and apple_vertex_ll.is_file():
        cmd += ["--apple-vertex-ll", str(apple_vertex_ll)]

    clean_env = {
        "PATH": "/usr/bin:/bin",
        "TMPDIR": str(work_dir),
    }
    rc_run, out_run, err_run = run_cmd(cmd, env=clean_env)
    return {
        "ok": rc_cc == 0 and rc_run == 0,
        "compile_rc": rc_cc,
        "run_rc": rc_run,
        "smoke_bin": str(smoke_bin),
        "smoke_bin_sha256": sha256_file(smoke_bin),
        "apple_vertex_ll": str(apple_vertex_ll) if apple_vertex_ll else None,
        "stdout": out_run.strip(),
        "stderr": err_run.strip(),
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Offline LLVM-free builder and verifier for libnullarc_air_nir.dylib"
    )
    ap.add_argument(
        "--mesa-dir",
        default=os.environ.get(
            "MESA_DIR", str(pathlib.Path.home() / "gpu/stage3-phase0/mesa-min")
        ),
        help="Path to external Mesa checkout (read-only)",
    )
    ap.add_argument(
        "--mesa-build",
        default=os.environ.get("MESA_BUILD", ""),
        help="Path to Mesa build directory containing LLVM-disabled static archives",
    )
    ap.add_argument(
        "--profile",
        choices=("release", "debug"),
        default="release",
        help="Default Mesa build subdir when --mesa-build is omitted (build vs build-dbg)",
    )
    ap.add_argument(
        "--out",
        required=True,
        help="Output path for built libnullarc_air_nir.dylib",
    )
    ap.add_argument(
        "--manifest-out",
        default="",
        help="Optional path to write JSON build/audit manifest",
    )
    ap.add_argument(
        "--run-smoke-tests",
        action="store_true",
        help="Compile and run CPU-only offline positive/negative smoke tests against the built dylib",
    )
    ap.add_argument(
        "--apple-vertex-ll",
        default="",
        help="Optional decoded Apple-generated vertex AIR text file for extra smoke positive case",
    )
    ap.add_argument(
        "--json",
        action="store_true",
        help="Emit JSON summary to stdout",
    )
    args = ap.parse_args(argv)

    mesa_dir = pathlib.Path(args.mesa_dir).expanduser().resolve()
    if args.mesa_build:
        mesa_build = pathlib.Path(args.mesa_build).expanduser().resolve()
    else:
        mesa_build = mesa_dir / ("build" if args.profile == "release" else "build-dbg")
    out_path = pathlib.Path(args.out).resolve()

    pre = preaudit_mesa_archives(mesa_dir, mesa_build)
    build_rc: int | None = None
    build_stdout = ""
    build_stderr = ""
    verify: dict[str, Any] = {"ok": False, "errors": ["skipped due to pre-audit failure"]}
    smoke: dict[str, Any] | None = None

    if pre["ok"]:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        env = os.environ.copy()
        env["MESA_DIR"] = str(mesa_dir)
        env["MESA_BUILD"] = str(mesa_build)
        build_rc, build_stdout, build_stderr = run_cmd(
            ["sh", str(BUILD_DYLIB_SH), str(out_path)],
            env=env,
            timeout=600,
        )
        if build_rc == 0:
            verify = verify_dylib(out_path)
            if args.run_smoke_tests and verify["ok"]:
                with tempfile.TemporaryDirectory(
                    dir=str(out_path.parent), prefix=".air_nir_smoke."
                ) as td:
                    apple_ll = (
                        pathlib.Path(args.apple_vertex_ll).resolve()
                        if args.apple_vertex_ll
                        else None
                    )
                    smoke = run_smoke_tests(
                        out_path,
                        work_dir=pathlib.Path(td),
                        apple_vertex_ll=apple_ll,
                    )
        else:
            verify = {
                "ok": False,
                "errors": [f"build_dylib.sh failed (rc={build_rc}): {build_stderr.strip()[:400]}"],
            }

    overall_ok = bool(
        pre["ok"]
        and build_rc == 0
        and verify["ok"]
        and (smoke is None or smoke["ok"])
    )
    report: dict[str, Any] = {
        "schema": "nullarc-air-nir-dylib-offline/1",
        "overall_ok": overall_ok,
        "profile": args.profile,
        "build_script": str(BUILD_DYLIB_SH.relative_to(ROOT)),
        "build_script_sha256": sha256_file(BUILD_DYLIB_SH),
        "preaudit": pre,
        "build": {
            "rc": build_rc,
            "stdout": build_stdout.strip(),
            "stderr": build_stderr.strip(),
        },
        "verify": verify,
        "smoke": smoke,
    }
    if args.manifest_out:
        mp = pathlib.Path(args.manifest_out).resolve()
        mp.parent.mkdir(parents=True, exist_ok=True)
        mp.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print(
            f"build_air_nir_dylib_offline: ok={overall_ok} out={out_path} "
            f"sha256={verify.get('sha256', '-')}"
        )
        for err in pre.get("errors", []) + verify.get("errors", []):
            print(f"  ERROR: {err}", file=sys.stderr)
        if smoke and not smoke["ok"]:
            print(f"  SMOKE FAILED: {smoke.get('stderr', '')}", file=sys.stderr)
    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
