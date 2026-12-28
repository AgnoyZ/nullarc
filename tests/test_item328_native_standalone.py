#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 328 - independent strict native standalone artifact build and closure test.

Builds the production Objective-C umbrella (NVMTLDevice.m) and the full
production native backend object set with the dedicated
tools/item328_native_standalone/strict_config.h configuration, then audits:

  * object provenance (manifest source/object SHA-256 + per-object Mach-O and
    symbol/string checks), archive provenance for the optional Mesa-built
    libnullarc_air_nir.dylib, and link-command hygiene;
  * Mach-O recursive linking, load commands, undefined/exported symbols and
    forbidden loader string literals on the strict bundle and native dylib;
  * no-GPU runtime loading of the prebuilt strict artifact in a separate
    probe process (ObjC class registration, strict gate, fail-closed Vulkan
    init, strict AIR byte-to-text, production ObjC compile entry, real native
    backend positive and missing-dependency/forbidden-fallback negatives).

No GPU, Metal device, IOKit device open, deployment or live-path write is
performed. If Vulkan headers are unavailable the build/runtime part is SKIPPED
(after the source/config audit still runs). If MESA_DIR (or MESA_BUILD) is not
set the real native backend positive case is SKIPPED, but the strict artifact
is still built and the missing/forbidden negatives still run.

Run with `nice -n 15 python3 -B tests/test_item328_native_standalone.py`.
"""
from __future__ import annotations

import csv
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD_SH = ROOT / "tools" / "item328_native_standalone" / "build_strict.sh"
CONFIG_H = ROOT / "tools" / "item328_native_standalone" / "strict_config.h"
PROBE_M = ROOT / "tests" / "item328_strict_load_probe.m"
TRAP_C = ROOT / "tests" / "item328_trap_dylib.c"
DOC = ROOT / "docs" / "item328-native-standalone.md"
PROD_BUILD = ROOT / "src" / "nmplugin" / "build.sh"

FORBIDDEN_LIB_SUBSTRINGS = (
    "libLLVM", "libvulkan", "vulkan_radeon", "vulkan_intel", "vulkan_nouveau",
    "radeon_icd", "turnip", "Turnip", "metal2vulkan", "libnvmtl_translate",
    "air-runtime", "air-opt",
)
FORBIDDEN_STRING_LITERALS = (
    "libvulkan", "vulkan_radeon", "vulkan_intel", "vulkan_nouveau",
    "radeon_icd.json", "libLLVM", "GPUCompiler", "air-runtime/libLLVM",
    "/air-opt", "libnvmtl_translate", "metal2vulkan", "turnip", "Turnip",
)
FORBIDDEN_LLVM_API_RE = re.compile(r"\bLLVM[A-Z][A-Za-z0-9_]*")
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|air-opt"
)
SYSTEM_PREFIXES = ("/usr/lib/", "/System/Library/")


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, *, env=None, cwd=ROOT, timeout=1800):
    return subprocess.run(
        [str(c) for c in cmd], cwd=str(cwd), env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
        errors="replace",
    )


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("NVMTL_", "NULLARC_AIR_", "ITEM328_", "DYLD_"))
           and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "AIR_PERFTEST",
                         "RADV_PERFTEST", "ASAN_OPTIONS")}
    if extra:
        env.update(extra)
    return env


def vulkan_headers_dir():
    cands = [os.environ.get("VULKAN_HEADERS"), os.environ.get("VULKAN_HEADERS_INCLUDE")]
    cands.append(str(pathlib.Path.home() / "gpu" / "Vulkan-Headers" / "include"))
    for c in cands:
        if c and (pathlib.Path(c) / "vulkan" / "vulkan_core.h").is_file():
            return pathlib.Path(c)
    return None


def parse_otool_L(path: pathlib.Path, failures: list[str], checks: list[int]) -> list[str]:
    p = run(["otool", "-L", str(path)])
    if p.returncode != 0:
        failures.append(f"otool -L {path.name} failed: {p.stdout.strip()}")
        return []
    deps = []
    for line in p.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    if not deps:
        failures.append(f"otool -L {path.name} produced no dependencies")
    checks[0] += 1
    return deps


def parse_macho_commands(path: pathlib.Path, failures: list[str], checks: list[int]):
    p = run(["otool", "-l", str(path)])
    if p.returncode != 0:
        failures.append(f"otool -l {path.name} failed: {p.stdout.strip()}")
        return []
    cmds = []
    cur = None
    for line in p.stdout.splitlines():
        m = re.match(r"^\s*cmd\s+(LC_[A-Z0-9_]+)", line)
        if m:
            cur = {"cmd": m.group(1), "name": None, "path": None}
            cmds.append(cur)
            continue
        if cur is None:
            continue
        m = re.match(r"^\s+name\s+(.+?)\s+\(offset", line)
        if m:
            cur["name"] = m.group(1)
        m = re.match(r"^\s+path\s+(.+?)\s+\(offset", line)
        if m:
            cur["path"] = m.group(1)
    checks[0] += 1
    return cmds


def audit_macho_recursive(path: pathlib.Path, kind: str, failures: list[str], checks: list[int]):
    visited: set[pathlib.Path] = set()

    def walk(p: pathlib.Path, k: str) -> None:
        try:
            rp = p.resolve()
        except OSError:
            rp = p
        if rp in visited:
            return
        visited.add(rp)
        deps = parse_otool_L(p, failures, checks)
        self_name = f"@rpath/{p.name}"
        for dep in deps:
            checks[0] += 1
            for needle in FORBIDDEN_LIB_SUBSTRINGS:
                if needle in dep:
                    failures.append(f"{p.name}: forbidden dependency {dep!r} matches {needle!r}")
            if dep.startswith(SYSTEM_PREFIXES):
                continue
            if k == "dylib" and dep == self_name:
                continue
            if dep.startswith(("@rpath/", "@loader_path/", "@executable_path/")):
                failures.append(f"{p.name}: disallowed non-system dependency {dep!r}")
                continue
            cand = pathlib.Path(dep)
            if not cand.is_absolute():
                cand = p.parent / dep
            if cand.is_file():
                failures.append(f"{p.name}: non-system recursive dependency {dep!r}")
                walk(cand, "dylib")
            else:
                failures.append(f"{p.name}: unexpected non-system dependency {dep!r} for {k}")

    walk(path, kind)
    cmds = parse_macho_commands(path, failures, checks)
    names = [c["cmd"] for c in cmds]
    for c in cmds:
        for val in (c.get("name") or "", c.get("path") or ""):
            for needle in FORBIDDEN_LIB_SUBSTRINGS:
                if needle in val:
                    failures.append(f"{path.name}: forbidden load command {c['cmd']} value {val!r}")
            if c["cmd"] in ("LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB",
                            "LC_LAZY_LOAD_DYLIB", "LC_ID_DYLIB") and val:
                checks[0] += 1
                if val.startswith(SYSTEM_PREFIXES):
                    continue
                if kind == "dylib" and c["cmd"] == "LC_ID_DYLIB" and val == f"@rpath/{path.name}":
                    continue
                if val.startswith(("@rpath/", "@loader_path/", "@executable_path/")):
                    failures.append(f"{path.name}: unexpected load command {c['cmd']} {val!r}")
                else:
                    failures.append(f"{path.name}: unexpected load command {c['cmd']} {val!r}")
    if "LC_RPATH" in names or "LC_LOAD_WEAK_DYLIB" in names or "LC_REEXPORT_DYLIB" in names:
        failures.append(f"{path.name}: unexpected rpath/weak/re-export load commands: {names}")
    checks[0] += 1


def audit_artifact_strings(path: pathlib.Path, label: str, failures: list[str], checks: list[int]):
    p = run(["strings", "-a", str(path)])
    if p.returncode != 0:
        failures.append(f"strings {label} failed")
        return
    text = p.stdout
    for needle in FORBIDDEN_STRING_LITERALS:
        if needle in text:
            failures.append(f"{label}: forbidden string literal token {needle!r}")
        checks[0] += 1
    for m in FORBIDDEN_LLVM_API_RE.findall(text):
        failures.append(f"{label}: forbidden LLVM API token {m!r}")
    checks[0] += 1


def parse_nm_symbols(text: str) -> list[str]:
    syms = []
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        m = re.match(r"^(?:U\s+|[0-9A-Fa-f]{8,16}\s+[A-Za-z]\s+)?(_[A-Za-z0-9_$.@]+)$", s)
        if m:
            syms.append(m.group(1))
    return syms


def audit_undefined(path: pathlib.Path, kind: str, failures: list[str], checks: list[int]):
    p = run(["nm", "-u", str(path)])
    if p.returncode != 0:
        failures.append(f"nm -u {path.name} failed: {p.stdout.strip()}")
        return set()
    syms = set(parse_nm_symbols(p.stdout))
    checks[0] += 1
    if not syms:
        failures.append(f"{path.name}: nm -u listed no undefined symbols")
    for sym in sorted(syms):
        checks[0] += 1
        if FORBIDDEN_SYMBOL_RE.search(sym):
            failures.append(f"{path.name}: forbidden undefined symbol {sym!r}")
    if kind == "bundle":
        for sym in ("_posix_spawn", "_posix_spawnp"):
            if sym in syms:
                failures.append(f"{path.name}: legacy subprocess import {sym!r} still present")
    elif kind == "dylib":
        for sym in ("_dlopen", "_dlsym", "_posix_spawn", "_posix_spawnp"):
            if sym in syms:
                failures.append(f"{path.name}: unexpected dynamic loader/subprocess import {sym!r}")
    return syms


def audit_exports(path: pathlib.Path, failures: list[str], checks: list[int]):
    p = run(["nm", "-gU", str(path)])
    if p.returncode != 0:
        failures.append(f"nm -gU {path.name} failed: {p.stdout.strip()}")
        return
    syms = parse_nm_symbols(p.stdout)
    checks[0] += 1
    if len(syms) < 500:
        failures.append(f"{path.name}: only {len(syms)} exported symbols; not the production bundle")
    for need in ("_OBJC_CLASS_$_NVMTLDevice", "_nvmtl_vk_init",
                 "_nvmtl_air_strict_air_to_text", "_nvmtl_air_strict_compile_expected",
                 "_nvmtl_compile_library_entry"):
        checks[0] += 1
        if need not in syms:
            failures.append(f"{path.name}: missing production export {need!r}")
    for sym in syms:
        if re.search(r"LLVM|vulkan|Vulkan|libnvmtl_translate|radeon|Radeon|turnip|Turnip", sym):
            failures.append(f"{path.name}: forbidden exported symbol {sym!r}")


def expected_production_sources(failures: list[str], checks: list[int]) -> set[str]:
    prod = read("src/nmplugin/build.sh")
    m = re.search(r"for u in (.*?); do", prod, re.S)
    if not m:
        failures.append("could not parse production TU list from src/nmplugin/build.sh")
        return set()
    units = m.group(1).split()
    expected = {f"src/nmplugin/{u}.c" for u in units}
    for rel in ("src/nmplugin/nvmtl_surf_share.c",
                "src/uapi/phx_surf_share_client.cpp",
                "src/uapi/phx_surf_share_c.cpp",
                "src/common/phx_ctx_recovery.c",
                "src/nmplugin/NVMTLDevice.m"):
        expected.add(rel)
    checks[0] += len(expected)
    return expected


def audit_sources(failures: list[str], checks: list[int]) -> None:
    build = read("tools/item328_native_standalone/build_strict.sh")
    config = read("tools/item328_native_standalone/strict_config.h")
    prod_build = read("src/nmplugin/build.sh")
    probe = read("tests/item328_strict_load_probe.m")

    for tok in ("#define NVMTL_NATIVE_STANDALONE 1",
                '#error "strict_config.h requires NVMTL_NATIVE_STANDALONE == 1"'):
        checks[0] += 1
        if tok not in config:
            failures.append(f"strict_config.h missing token {tok!r}")
    for tok in ("-DNVMTL_NATIVE_STANDALONE=1", '-include "$here/strict_config.h"',
                "NVMTLDriver.strict", "manifest.tsv", "build_dylib.sh"):
        checks[0] += 1
        if tok not in build:
            failures.append(f"build_strict.sh missing token {tok!r}")
    checks[0] += 1
    if "NVMTL_NATIVE_STANDALONE=1" not in prod_build or "strict_config.h" not in prod_build:
        failures.append("production src/nmplugin/build.sh must enable zero-dep standalone config/macro")

    non_comment = [ln for ln in build.splitlines() if not ln.lstrip().startswith("#")]
    for rx, label in (
        (re.compile(r"(?<!\S)-l(?:LLVM|vulkan)[A-Za-z0-9_]*\b"), "forbidden direct link flag"),
        (re.compile(r"(?<!\S)-Wl,-(?:force_load|all_load)\b"), "static archive force-load"),
        (re.compile(r"install_name_tool|otool\s+-"), "post-link rewrite"),
    ):
        for ln in non_comment:
            if rx.search(ln):
                failures.append(f"build_strict.sh contains {label}: {ln.strip()!r}")
            checks[0] += 1
    # Strict TU list must match the production build.sh loop exactly.
    s_m = re.search(r"for u in \\\n(.*?); do", build, re.S)
    p_m = re.search(r"for u in (.*?); do", prod_build, re.S)
    if not s_m or not p_m:
        failures.append("could not parse TU loops for production/strict build comparison")
    else:
        s_units = re.sub(r"\\\n", " ", s_m.group(1)).split()
        p_units = p_m.group(1).split()
        checks[0] += 1
        if s_units != p_units:
            failures.append("strict build TU list deviates from production build.sh")

    # Shared-source guards must be present and default legacy anchors preserved.
    for rel, tokens in (
        ("src/nmplugin/NVMTLLibraryLoad.m",
         ("defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE",
          "nvmtl_air_strict_gate_selected(getenv(NVMTL_AIR_STRICT_ENV))",
          "libnvmtl_translate.dylib", "NVMTL_AIR_OPT", "air-runtime/libLLVM.dylib",
          "LLVMParseBitcodeInContext2", "nvmtl_xlate_ready(void) {",
          "nvmtl_run_air_opt(", "nvmtl_bitcode_reader_ready(void) {")),
        ("src/nmplugin/nvmtl_vk.c",
         ("defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE",
          "libvulkan_radeon.dylib", "dlopen(NVMTL_ICD_LIB, RTLD_NOW | RTLD_LOCAL)",
          "nvmtl_vk_cmd_dispatch_sass(nvk_cmdbuf *c,")),
        ("src/nmplugin/NVMTLGL.m",
         ("defined(NVMTL_NATIVE_STANDALONE) && NVMTL_NATIVE_STANDALONE",
          "if (nvmtl_air_strict_enabled())",
          "GL lowering disabled in strict AIR mode (no indirect GPUCompiler libLLVM load)",
          "#define NVGL_LLVM")),
    ):
        text = read(rel)
        for tok in tokens:
            checks[0] += 1
            if tok not in text:
                failures.append(f"{rel}: missing expected guard/default anchor {tok!r}")

    # The strict macro may appear in src/nmplugin only in the three guarded files.
    macro_files = set()
    for p in (ROOT / "src" / "nmplugin").iterdir():
        if p.suffix in (".c", ".h", ".m", ".mm"):
            if "NVMTL_NATIVE_STANDALONE" in p.read_text(encoding="utf-8", errors="replace"):
                macro_files.add(p.name)
    checks[0] += 1
    if macro_files != {"NVMTLLibraryLoad.m", "nvmtl_vk.c", "NVMTLGL.m"}:
        failures.append(f"NVMTL_NATIVE_STANDALONE leaked outside the three guarded files: {sorted(macro_files)}")
    for rel in ("Makefile", "tools/nullarc_offline_ci.py", "tools/audit_native_g2_dependencies.py"):
        checks[0] += 1
        if "NVMTL_NATIVE_STANDALONE" in read(rel):
            failures.append(f"shared {rel} must not reference the strict standalone macro")

    # Probe must stay no-GPU / no-IOKit-device.
    for bad in ("MTLCreateSystemDefaultDevice", "MTLCopyAllDevices", "IOServiceOpen",
                "NVMTL_DEVICE_OPEN"):
        checks[0] += 1
        if bad in probe:
            failures.append(f"probe must remain GPU/IOKit-device free: found {bad!r}")

    # Privacy: no private host paths in committed files.
    for rel in ("tools/item328_native_standalone/build_strict.sh",
                "tools/item328_native_standalone/strict_config.h",
                "tests/test_item328_native_standalone.py",
                "tests/item328_strict_load_probe.m",
                "tests/item328_trap_dylib.c",
                "docs/item328-native-standalone.md"):
        text = read(rel)
        for pref in ("/" + "Users" + "/", "/" + "Volumes" + "/"):
            checks[0] += 1
            if pref in text:
                failures.append(f"private absolute path in {rel}")

    # Doc token audit (written below).
    doc = read("docs/item328-native-standalone.md")
    for tok in ("Item 328", "strict", "NVMTL_NATIVE_STANDALONE", "metal2vulkan",
                "Vulkan/Turnip", "libLLVM", "air-opt", "NVMTLDriver.strict",
                "libnullarc_air_nir.dylib", "manifest.tsv", "Mach-O", "recursive",
                "object provenance", "archive provenance", "no-GPU",
                "missing dependency", "forbidden fallback", "GPU submission",
                "not claimed", "privacy"):
        checks[0] += 1
        if tok.lower() not in doc.lower():
            failures.append(f"doc missing token {tok!r}")


def audit_manifest(out_dir: pathlib.Path, mesa_build: pathlib.Path | None,
                    failures: list[str], checks: list[int]) -> dict | None:
    manifest = out_dir / "manifest.tsv"
    if not manifest.is_file():
        failures.append("missing manifest.tsv")
        return None
    rows = list(csv.DictReader(manifest.open(encoding="utf-8"), delimiter="\t"))
    expected_cols = ["kind", "name", "origin", "sha256", "source_sha256"]
    checks[0] += 1
    if manifest.read_text(encoding="utf-8").splitlines()[0].split("\t") != expected_cols:
        failures.append("manifest.tsv header mismatch")
    objects = [r for r in rows if r["kind"] == "object"]
    artifacts = [r for r in rows if r["kind"] == "artifact"]
    archives = [r for r in rows if r["kind"] == "archive"]
    expected = expected_production_sources(failures, checks)
    origins = [r["origin"] for r in objects]
    checks[0] += 1
    if set(origins) != expected or len(origins) != len(set(origins)):
        failures.append(
            f"object source set mismatch: missing={sorted(expected - set(origins))} "
            f"extra={sorted(set(origins) - expected)}"
        )
    for r in objects:
        checks[0] += 1
        src = ROOT / r["origin"]
        obj = out_dir / "objects" / r["name"]
        if not src.is_file():
            failures.append(f"manifest source missing: {r['origin']}")
            continue
        if not obj.is_file():
            failures.append(f"manifest object missing: {obj}")
            continue
        if sha256_file(src) != r["source_sha256"]:
            failures.append(f"source provenance mismatch for {r['origin']}")
        if sha256_file(obj) != r["sha256"]:
            failures.append(f"object provenance mismatch for {r['name']}")
        if not r["origin"].startswith("src/") or ".." in r["origin"].split("/"):
            failures.append(f"object source outside src/: {r['origin']}")
        hv = run(["otool", "-hv", str(obj)])
        if "OBJECT" not in hv.stdout or "X86_64" not in hv.stdout:
            failures.append(f"{r['name']}: not an x86_64 Mach-O object")
        checks[0] += 1
        audit_artifact_strings(obj, f"object {r['name']}", failures, checks)
        p = run(["nm", "-u", str(obj)])
        if p.returncode != 0:
            failures.append(f"nm -u object {r['name']} failed")
        else:
            for sym in sorted(set(parse_nm_symbols(p.stdout))):
                checks[0] += 1
                if re.search(r"LLVM|vulkan|Vulkan|vk[A-Z]|radeon|Radeon|turnip|Turnip|air-opt", sym):
                    failures.append(f"object {r['name']}: forbidden undefined symbol {sym!r}")
    art_names = {r["name"] for r in artifacts}
    checks[0] += 1
    if "NVMTLDriver.strict" not in art_names:
        failures.append("manifest missing NVMTLDriver.strict artifact row")
    for r in artifacts:
        p = out_dir / r["name"]
        checks[0] += 1
        if not p.is_file():
            failures.append(f"manifest artifact missing: {r['name']}")
        elif sha256_file(p) != r["sha256"]:
            failures.append(f"artifact hash mismatch: {r['name']}")
    if mesa_build is not None and "libnullarc_air_nir.dylib" in art_names:
        checks[0] += 1
        if len(archives) != 8:
            failures.append(f"expected 8 Mesa archive provenance rows, got {len(archives)}")
        for r in archives:
            checks[0] += 1
            rel = r["origin"].removeprefix("mesa-build/")
            ap = mesa_build / rel
            if not ap.is_file():
                failures.append(f"archive provenance path missing: {rel}")
                continue
            if sha256_file(ap) != r["sha256"]:
                failures.append(f"archive hash mismatch: {r['name']}")
            ar = run(["ar", "-t", str(ap)])
            if ar.returncode != 0:
                failures.append(f"ar -t {rel} failed")
                continue
            for member in ar.stdout.splitlines():
                ml = member.lower()
                if any(tok in ml for tok in ("llvm", "radv", "vulkan", "turnip", "ac_darwin_iokit")):
                    failures.append(f"archive {r['name']} contains suspicious member {member!r}")
    return {"rows": rows, "artifacts": art_names, "native": (out_dir / "libnullarc_air_nir.dylib").is_file()}


def parse_probe_output(text: str):
    m = re.search(r"item328_strict_load_probe: mode=(\w+) checks=(\d+) failures=(\d+)", text)
    if not m:
        return None
    return m.group(1), int(m.group(2)), int(m.group(3))


def check_image_log(path: pathlib.Path, allowed_extra: list[str], failures: list[str], checks: list[int],
                    expect_native: bool, forbidden_extra: list[str] | None = None):
    imgs = []
    if path.is_file():
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("IMAGE\t"):
                imgs.append(line.split("\t", 1)[1])
    checks[0] += 1
    if not imgs:
        failures.append(f"probe image log empty: {path.name}")
        return
    native_seen = False
    for name in imgs:
        checks[0] += 1
        for needle in FORBIDDEN_LIB_SUBSTRINGS:
            if needle in name:
                failures.append(f"runtime image log contains forbidden image {name!r} ({needle})")
        if forbidden_extra:
            for needle in forbidden_extra:
                if needle in name:
                    failures.append(f"runtime image log contains trap image {name!r}")
        if "libnullarc_air_nir.dylib" in name:
            native_seen = True
        if name.startswith(SYSTEM_PREFIXES):
            continue
        if any(name == a for a in allowed_extra):
            continue
        failures.append(f"runtime image log contains unexpected image {name!r}")
    checks[0] += 1
    if native_seen != expect_native:
        failures.append(f"native backend image presence {native_seen} != expected {expect_native}")


def main() -> int:
    failures: list[str] = []
    checks = [0]
    audit_sources(failures, checks)

    vk = vulkan_headers_dir()
    if vk is None:
        for m in failures:
            print(f"test_item328_native_standalone: FAIL: {m}", file=sys.stderr)
        print("test_item328_native_standalone: SKIP runtime/build (Vulkan headers not found; set VULKAN_HEADERS)")
        return 1 if failures else 0

    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    mesa_build = None
    if mesa_dir:
        mesa_build = pathlib.Path(os.environ.get("MESA_BUILD", "").strip() or (pathlib.Path(mesa_dir) / "build"))
    if failures:
        for m in failures:
            print(f"test_item328_native_standalone: FAIL: {m}", file=sys.stderr)
        print(f"test_item328_native_standalone: {len(failures)} source audit violation(s)", file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item328-native-standalone-", dir=str(build_root)))
    keep = os.environ.get("ITEM328_KEEP") == "1"
    try:
        out_dir = tmp / "strict-out"
        benv = clean_env()
        if mesa_dir:
            benv["MESA_DIR"] = mesa_dir
            benv["MESA_BUILD"] = str(mesa_build)
        print(f"  building strict production artifact into {out_dir} ...")
        p = run(["nice", "-n", "15", "sh", str(BUILD_SH), str(vk), str(out_dir)], env=benv)
        if p.returncode != 0:
            print(p.stdout[-4000:])
            print("test_item328_native_standalone: FAIL: strict build failed", file=sys.stderr)
            return 1
        checks[0] += 1

        info = audit_manifest(out_dir, mesa_build, failures, checks)
        if info is None:
            raise SystemExit(1)
        bundle = out_dir / "NVMTLDriver.strict"
        native = out_dir / "libnullarc_air_nir.dylib"
        checks[0] += 1
        if bundle.stat().st_size < 1_000_000:
            failures.append(f"strict bundle unexpectedly small: {bundle.stat().st_size} B")

        audit_macho_recursive(bundle, "bundle", failures, checks)
        audit_undefined(bundle, "bundle", failures, checks)
        audit_exports(bundle, failures, checks)
        audit_artifact_strings(bundle, "NVMTLDriver.strict", failures, checks)

        have_native = info["native"]
        if have_native:
            audit_macho_recursive(native, "dylib", failures, checks)
            audit_undefined(native, "dylib", failures, checks)
            audit_artifact_strings(native, "libnullarc_air_nir.dylib", failures, checks)
            nm_g = run(["nm", "-gU", str(native)])
            expected_exports = {
                "_nullarc_air_nir_abi_version", "_nullarc_air_nir_compile",
                "_nullarc_air_nir_compile_graphics", "_nullarc_air_nir_free_graphics_result",
                "_nullarc_air_nir_graphics_abi_version", "_nullarc_air_nir_result_free",
            }
            got = set(parse_nm_symbols(nm_g.stdout))
            checks[0] += 1
            if got != expected_exports:
                failures.append(f"native backend export set mismatch: {sorted(got)}")
        else:
            print("  native backend positive SKIPPED (set MESA_DIR to build libnullarc_air_nir.dylib)")

        # Build probe and trap dylib (test-only tools).
        cc = os.environ.get("CC", "clang")
        probe_bin = tmp / "item328_strict_load_probe"
        p = run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                 "-Wno-incomplete-implementation", "-Wno-unused-function", "-Wno-unused-variable",
                 "-I" + str(ROOT / "src" / "nmplugin"), "-I" + str(ROOT / "tests"),
                 "-c", str(PROBE_M), "-o", str(tmp / "probe.o")], env=clean_env())
        if p.returncode != 0:
            failures.append(f"probe compile failed:\n{p.stdout}")
        else:
            p = run([cc, "-arch", "x86_64", "-framework", "Foundation",
                     str(tmp / "probe.o"), "-o", str(probe_bin)], env=clean_env())
            if p.returncode != 0:
                failures.append(f"probe link failed:\n{p.stdout}")
        checks[0] += 1

        trap_dylib = tmp / "libitem328_trap.dylib"
        p = run([cc, "-arch", "x86_64", "-dynamiclib", "-O1", "-Wall", "-Wextra", "-Werror",
                 str(TRAP_C), "-o", str(trap_dylib)], env=clean_env())
        checks[0] += 1
        if p.returncode != 0:
            failures.append(f"trap dylib build failed:\n{p.stdout}")

        if not failures:
            cache_root = tmp / "caches"
            missing_native = tmp / "missing" / "libnullarc_air_nir.dylib"

            def run_probe(label: str, mode: str, bundle_path: pathlib.Path, extra_env: dict[str, str],
                          expect_native: bool, allowed_extra: list[str],
                          forbidden_extra: list[str] | None = None):
                cache = cache_root / label
                cache.mkdir(parents=True, exist_ok=True)
                img_log = tmp / f"images-{label}.log"
                env = clean_env({
                    "PATH": "/usr/bin:/bin",
                    "HOME": str(tmp),
                    "TMPDIR": str(tmp),
                    "NVMTL_AIRCACHE": str(cache),
                    "NVMTL_AIR_NIR_DYLIB": str(missing_native),
                    "ITEM328_IMAGE_LOG": str(img_log),
                })
                env.update(extra_env)
                env.pop("NVMTL_AIR_STRICT", None)
                p = run([str(probe_bin), str(bundle_path), mode, str(cache)], env=env, timeout=60)
                checks[0] += 1
                if p.returncode != 0:
                    failures.append(f"probe[{label}] failed rc={p.returncode}:\n{p.stdout[-3000:]}")
                    return
                parsed = parse_probe_output(p.stdout)
                if parsed is None:
                    failures.append(f"probe[{label}] malformed output:\n{p.stdout[-2000:]}")
                    return
                pmode, pchecks, pfail = parsed
                print(f"  probe[{label}]: mode={pmode} checks={pchecks} failures={pfail}")
                if pmode != mode or pfail != 0:
                    failures.append(f"probe[{label}] reported mode={pmode} failures={pfail}")
                checks[0] += pchecks + 1
                check_image_log(img_log, [str(bundle_path), str(probe_bin)] + allowed_extra,
                                failures, checks, expect_native, forbidden_extra)

            # 1. Decode-only: strict compile-time path works with NVMTL_AIR_STRICT unset.
            run_probe("decode", "decode", bundle, {}, False, [])
            # 2. Missing native dependency negative: fail closed, no fallback.
            run_probe("missing", "missing", bundle, {}, False, [])
            # 3. Real native backend positive (only when built).
            if have_native:
                run_probe("native", "native", bundle,
                          {"NVMTL_AIR_NIR_DYLIB": str(native)}, True, [str(native)])
            # 4. Forbidden fallback negative: fake legacy libs next to the bundle and in env paths.
            trap_dir = tmp / "forbidden-trap"
            trap_dir.mkdir()
            trap_names = ("libvulkan.dylib", "libvulkan_radeon.dylib", "libvulkan_intel.dylib",
                          "libvulkan_nouveau.dylib", "libLLVM.dylib", "libnvmtl_translate.dylib")
            for name in trap_names:
                shutil.copy2(trap_dylib, trap_dir / name)
            trap_bundle = trap_dir / "NVMTLDriver.strict"
            shutil.copy2(bundle, trap_bundle)
            marker = tmp / "trap-marker.log"
            trap_env = {
                "DYLD_LIBRARY_PATH": str(trap_dir),
                "ITEM328_TRAP_MARKER": str(marker),
                "NVMTL_ICD_LIB": str(trap_dir / "libvulkan_radeon.dylib"),
                "NVMTL_NVK_DYLIB": str(trap_dir / "libvulkan_nouveau.dylib"),
                "NVMTL_VENDOR_COMPILER": "1",
                "NVMTL_VENDOR_PLUGIN_PATH": str(trap_dir / "libnvmtl_translate.dylib"),
                "NVMTL_COMPUTE_BACKEND": "native",
                "NVMTL_AIR_COMPILER": "nir",
            }
            run_probe("forbidden", "forbidden", trap_bundle, trap_env, False, [],
                      forbidden_extra=[str(trap_dir / n) for n in trap_names])
            checks[0] += 1
            if marker.exists() and marker.stat().st_size > 0:
                failures.append(f"forbidden trap dylib was loaded: {marker.read_text()!r}")

            # Positive case must show a real native frame and strict decode must not be env-gated.
            if have_native:
                native_log = (tmp / "images-native.log").read_text(encoding="utf-8", errors="replace")
                checks[0] += 1
                if "libnullarc_air_nir.dylib" not in native_log:
                    failures.append("native positive probe did not load libnullarc_air_nir.dylib")

        for m in failures:
            print(f"test_item328_native_standalone: FAIL: {m}", file=sys.stderr)
        if failures:
            print(f"test_item328_native_standalone: FAIL ({len(failures)} violation(s), {checks[0]} checks)")
            return 1
        print(f"test_item328_native_standalone: PASS ({checks[0]} checks)")
        return 0
    finally:
        if not keep:
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print(f"  kept test workspace: {tmp}")


if __name__ == "__main__":
    raise SystemExit(main())
