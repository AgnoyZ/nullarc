#!/usr/bin/env python3
"""
Item 337 native integration reproducible offline test runner and audit.

SPDX-License-Identifier: MIT
Copyright (c) 2026 NullArc Contributors

Resolves the four pinned prerequisite commits (3D #288, 3E #289, 3F #291,
3G #285), extracting unmerged files with `git archive` into an ignored
`build/` staging directory. It never modifies prerequisite branches, other
worktrees, Makefile, public CI files or any non-item337 path.

Builds and runs the real-module integration harness in release and
ASan+UBSan modes (single-threaded, `nice -n 15`), then audits symbols,
dynamic dependencies, fallback/dynamic-loading surfaces, source boundaries
and privacy. No GPU, Metal frontend wiring or hardware acceptance is claimed.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_C = ROOT / "tests" / "test_item337_native_integration.c"
INTEG_DIR = ROOT / "src" / "native" / "integration"
BUILD_ROOT = ROOT / "build" / "item337-run"
STAGE_ROOT = ROOT / "build" / "item337-deps-stage"

# Full pinned commits for the four prerequisite PRs.
PINNED = [
    {
        "label": "3D #288",
        "commit": "8a489d6edc0a70df16f426386d782b485568ec90",
        "dir": "src/native/runtime",
        "files": [
            "src/native/runtime/nvmtl_n3d_runtime.h",
            "src/native/runtime/nvmtl_n3d_runtime.c",
            "src/native/runtime/nvmtl_n3d_metal_adapter.h",
            "src/native/runtime/nvmtl_n3d_metal_adapter.c",
            "src/native/runtime/nvmtl_n3d_standalone_adapter.h",
            "src/native/runtime/nvmtl_n3d_standalone_adapter.c",
        ],
        "linked": ["src/native/runtime/nvmtl_n3d_runtime.c"],
    },
    {
        "label": "3E #289",
        "commit": "74e0831b42f0f147b41f2323039caf7c594ed910",
        "dir": "src/native/resources",
        "files": [
            "src/native/resources/nullarc_native_resources.h",
            "src/native/resources/nullarc_native_resources.c",
            "src/native/resources/nullarc_native_resources_device.c",
        ],
        "linked": [
            "src/native/resources/nullarc_native_resources.c",
            "src/native/resources/nullarc_native_resources_device.c",
        ],
    },
    {
        "label": "3F #291",
        "commit": "37a2bbcf74416bb84693960abdab16bcabefe73e",
        "dir": "src/native/plan",
        "files": [
            "src/native/plan/nvmtl_native_plan_abi.h",
            "src/native/plan/nvmtl_native_plan.h",
            "src/native/plan/nvmtl_native_plan.c",
            "src/native/plan/nvmtl_native_plan_capture.h",
            "src/native/plan/nvmtl_native_plan_capture.c",
        ],
        "linked": [
            "src/native/plan/nvmtl_native_plan.c",
            "src/native/plan/nvmtl_native_plan_capture.c",
        ],
    },
    {
        "label": "3G #285",
        "commit": "9225fee5a6a71c41bbec18eede951dc5e1f7661e",
        "dir": "src/native/sync",
        "files": [
            "src/native/sync/nullarc_native_sync.h",
            "src/native/sync/nullarc_native_sync.c",
            "src/native/sync/nullarc_native_sync_g2.h",
            "src/native/sync/nullarc_native_sync_g2.c",
        ],
        "linked": ["src/native/sync/nullarc_native_sync.c"],
    },
]

# Real 2I/2L capture + shared device/heap modules from the branch base
# (origin/main 550c62a7 or successor).
CAPTURE_MODULES = [
    "src/nmplugin/nvmtl_air_compute_capture.c",
    "src/nmplugin/nvmtl_air_render_capture.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_native_render_g1_plan.c",
    "src/nmplugin/nvmtl_native_render_g1_exec.c",
]
BASE_DEVICE_MODULES = [
    "src/nmplugin/nvmtl_native_device.c",
    "src/nmplugin/nvmtl_native_heap.c",
]

ALLOWED_PRIVATE_PATHS = (
    "src/native/integration/",
    "tests/test_item337_native_integration.c",
    "tests/test_item337_native_integration.py",
    "tests/run_item337_native_integration.sh",
    "tools/item337_native_integration_build_audit.sh",
    "docs/item337-native-integration.md",
)
ITEM337_FILES = [
    "src/native/integration/nullarc_native_integration.h",
    "src/native/integration/nullarc_native_integration.c",
    "tests/test_item337_native_integration.c",
    "tests/test_item337_native_integration.py",
    "tests/run_item337_native_integration.sh",
    "tools/item337_native_integration_build_audit.sh",
    "docs/item337-native-integration.md",
]

FORBIDDEN_SYMBOL_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|dlmopen|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|socket|connect|ioctl|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"xlate_[A-Za-z0-9_]*|nvmtl_translate[A-Za-z0-9_]*|nvmtl_native_submit|"
    r"nvmtl_pm4_batch_submit|nvmtl_air_strict_[A-Za-z0-9_]*)$"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "libvulkan", "vulkan", "metal2vulkan", "libnvmtl_translate",
    "turnip", "Turnip", "RADV", "radv", "radeon", "Radeon", "dlopen", "dlsym",
)
OBJ_ALLOWED_EXACT = {
    "calloc", "free", "malloc", "realloc", "memcpy", "memset", "memcmp",
    "snprintf", "vsnprintf", "bzero", "stack_chk_fail", "stack_chk_guard",
    "tlv_bootstrap", "pthread_mutex_init", "pthread_mutex_lock",
    "pthread_mutex_unlock", "pthread_mutex_destroy", "pthread_mutexattr_init",
    "pthread_mutexattr_settype", "pthread_mutexattr_destroy",
}
OBJ_ALLOWED_PREFIXES = (
    "nullarc_native_res_",
    "nullarc_native_sync_",
    "nullarc_native_submit_",
    "nvmtl_n3d_",
    "nvmtl_native_plan_",
)
REQUIRED_DEFINED_SYMBOLS = [
    "_nullarc_native_integration_create",
    "_nullarc_native_integration_destroy",
    "_nullarc_native_integration_plan_create",
    "_nullarc_native_integration_plan_submit_3f",
    "_nullarc_native_integration_event_success",
    "_nullarc_native_integration_event_timeout",
    "_nullarc_native_integration_event_device_lost",
    "_nvmtl_n3d_device_create",
    "_nvmtl_n3d_cmdbuf_commit",
    "_nvmtl_n3d_queue_complete",
    "_nullarc_native_res_manager_create",
    "_nullarc_native_res_lease_acquire",
    "_nullarc_native_res_submission_acquire",
    "_nullarc_native_res_retire_submission_resource",
    "_nullarc_native_res_notify_completion",
    "_nvmtl_native_plan_build_from_sources",
    "_nvmtl_native_plan_verify_sources",
    "_nvmtl_native_plan_validate",
    "_nvmtl_native_plan_submit",
    "_nullarc_native_sync_create",
    "_nullarc_native_sync_submit_begin",
    "_nullarc_native_sync_submit_commit",
    "_nullarc_native_sync_submit_refuse",
    "_nullarc_native_sync_event_success",
    "_nullarc_native_sync_event_failure",
    "_nullarc_native_sync_event_timeout",
    "_nullarc_native_sync_event_device_lost",
    "_nvmtl_air_compute_capture_validate",
    "_nvmtl_air_render_capture_validate",
    "_nvmtl_native_device_bo_alloc",
    "_nvmtl_heap_init",
]


def nice_cmd(*cmd: str) -> list[str]:
    return ["nice", "-n", "15", *cmd]


def run(cmd: list[str], *, cwd: pathlib.Path = ROOT, env: dict[str, str] | None = None,
        text: bool = True) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, cwd=str(cwd), env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=text)
    return proc


def must(cmd: list[str], *, label: str, env: dict[str, str] | None = None) -> str:
    proc = run(cmd, env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"{label} failed ({' '.join(cmd)}):\n{proc.stdout}")
    return proc.stdout


def must_lossy(cmd: list[str], *, label: str) -> str:
    proc = subprocess.run(nice_cmd(*cmd), cwd=str(ROOT), stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=False)
    out = proc.stdout.decode("utf-8", errors="replace")
    if proc.returncode != 0:
        raise RuntimeError(f"{label} failed ({' '.join(cmd)}):\n{out}")
    return out


def git_has_commit(commit: str) -> bool:
    p = run(["git", "cat-file", "-e", commit + "^{commit}"], text=False)
    return p.returncode == 0


def resolve_prerequisites(failures: list[str]) -> tuple[dict[str, dict], list[str]]:
    """Stage pinned components with git archive into build/item337-deps-stage.

    Returns (components, include_dirs). Worktree copies are used only if the
    pinned commit object is unavailable AND all files exist in the worktree
    (for example after the prerequisite PR has been merged and old objects are
    no longer present). Missing prerequisites are reported explicitly.
    """
    if STAGE_ROOT.exists():
        shutil.rmtree(STAGE_ROOT)
    stage_src = STAGE_ROOT / "src"
    stage_src.mkdir(parents=True)
    resolved: dict[str, dict] = {}
    include_dirs: list[str] = []

    nmplugin_link = stage_src / "nmplugin"
    os.symlink(str(ROOT / "src" / "nmplugin"), str(nmplugin_link))

    for comp in PINNED:
        label = comp["label"]
        commit = comp["commit"]
        use_repo = all((ROOT / rel).exists() for rel in comp["files"])
        if use_repo:
            for rel in comp["files"]:
                data = (ROOT / rel).read_bytes()
                pinned = run(["git", "show", f"{commit}:{rel}"], text=False)
                if pinned.returncode == 0 and pinned.stdout != data:
                    # Worktree was merged/updated past the pin; report clearly.
                    print(f"  WARN {label}: worktree {rel} differs from pinned commit {commit[:7]}")
            resolved[label] = {"commit": commit, "source": "worktree", "dirs": [str(ROOT / comp["dir"])],
                               "linked": [str(ROOT / rel) for rel in comp["linked"]]}
            include_dirs.append(str(ROOT / comp["dir"]))
            print(f"  pinned: {label} {commit} source=worktree ({len(comp['files'])} files)")
            continue
        if not git_has_commit(commit):
            missing = [rel for rel in comp["files"] if not (ROOT / rel).exists()]
            failures.append(
                f"MISSING PREREQUISITE {label}: commit {commit} not available and "
                f"worktree files absent: {', '.join(missing)}")
            print(f"  MISSING: {label} {commit} (needs {comp['dir']})")
            continue
        # git archive into stage root (strip leading src/native dirs via archive paths)
        proc = subprocess.Popen(["git", "archive", commit, comp["dir"]],
                                cwd=str(ROOT), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        tar = subprocess.Popen(["tar", "-x", "-C", str(STAGE_ROOT)], stdin=proc.stdout,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        proc.stdout.close()
        out, terr = tar.communicate()
        perr = proc.stderr.read()
        rc = proc.wait()
        if rc != 0 or tar.returncode != 0:
            failures.append(f"PREREQUISITE STAGE FAILED {label}: {perr!r} {terr!r}")
            continue
        verified = 0
        for rel in comp["files"]:
            staged = STAGE_ROOT / rel
            if not staged.exists():
                failures.append(f"PREREQUISITE FILE MISSING {label}: {rel}")
                continue
            expected = run(["git", "show", f"{commit}:{rel}"], text=False)
            if expected.returncode != 0:
                failures.append(f"PREREQUISITE BLOB MISSING {label}: {rel}")
                continue
            if hashlib.sha256(staged.read_bytes()).hexdigest() != hashlib.sha256(expected.stdout).hexdigest():
                failures.append(f"PREREQUISITE DIGEST MISMATCH {label}: {rel}")
                continue
            verified += 1
        if verified == len(comp["files"]):
            print(f"  pinned: {label} {commit} source=git-archive ({verified} files verified)")
        else:
            print(f"  pinned: {label} {commit} source=git-archive ({verified}/{len(comp['files'])} verified)")
        resolved[label] = {
            "commit": commit,
            "source": "git-archive",
            "dirs": [str(STAGE_ROOT / comp["dir"])],
            "linked": [str(STAGE_ROOT / rel) for rel in comp["linked"]],
        }
        include_dirs.append(str(STAGE_ROOT / comp["dir"]))

    include_dirs += [str(ROOT / "src" / "nmplugin"), str(INTEG_DIR)]
    return resolved, include_dirs


def strip_c_comments(text: str) -> str:
    out = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "*":
                state = "block"
                i += 2
                continue
            if c == "/" and nxt == "/":
                state = "line"
                i += 2
                continue
            if c == '"':
                state = "str"
            elif c == "'":
                state = "char"
            out.append(c)
            i += 1
        elif state == "block":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
            else:
                if c == "\n":
                    out.append("\n")
                i += 1
        elif state == "line":
            if c == "\n":
                state = "code"
                out.append("\n")
            i += 1
        elif state == "str":
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if c == '"':
                state = "code"
            i += 1
        else:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if c == "'":
                state = "code"
            i += 1
    return "".join(out)


def audit_sources(failures: list[str]) -> dict:
    prod_files = sorted(INTEG_DIR.glob("*.[ch]"))
    allowed_includes = {
        "nullarc_native_integration.h", "nvmtl_n3d_runtime.h",
        "nullarc_native_resources.h", "nvmtl_native_plan_capture.h",
        "nullarc_native_sync.h", "pthread.h", "stddef.h", "stdint.h",
        "stdio.h", "stdlib.h", "string.h",
    }
    includes_seen = []
    for path in prod_files:
        raw = path.read_text()
        for line in raw.splitlines():
            m = re.match(r"\s*#\s*include\s*[<\"]([^>\"]+)[>\"]", line)
            if m:
                name = m.group(1)
                includes_seen.append(name)
                if name not in allowed_includes:
                    failures.append(f"source audit: disallowed include {name!r} in {path.name}")
        code = strip_c_comments(raw)
        for pat, label in [
            (r"\b(?:dlopen|dlsym|dlmopen|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|"
             r"fork|vfork|socket|connect|ioctl)\s*\(", "dynamic-load/process call"),
            (r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|LLVM[A-Za-z0-9_]*|"
             r"nvmtl_translate[A-Za-z0-9_]*|xlate_[A-Za-z0-9_]*|nvmtl_native_submit|"
             r"nvmtl_pm4_batch_submit|nvmtl_air_strict_[A-Za-z0-9_]*)\s*\(", "forbidden backend call"),
            (r"__attribute__\s*\(\(\s*(?:weak|constructor)\s*\)\)", "weak/constructor attribute"),
            (r"#\s*pragma\s+weak", "weak pragma"),
        ]:
            if re.search(pat, code):
                failures.append(f"source audit: {label} found in {path.name}")
        lowered = code.lower()
        for bad in ("dlopen", "dlsym", "dlfcn", "vulkan", "turnip", "radv", "llvm",
                    "metal2vulkan", "libnvmtl_translate", "iokit"):
            if bad in lowered:
                failures.append(f"source audit: forbidden token {bad!r} in {path.name}")
        # No explicit fallback dispatch in the integration layer.
        if re.search(r"\bfallback\b", code, re.IGNORECASE):
            failures.append(f"source audit: fallback path keyword in {path.name}")
    if not prod_files:
        failures.append("source audit: no production files found")
    return {"files": len(prod_files), "includes": sorted(set(includes_seen))}


def source_list(components: dict[str, dict]) -> list[tuple[str, pathlib.Path, list[str]]]:
    items: list[tuple[str, pathlib.Path, list[str]]] = []
    items.append(("integration", INTEG_DIR / "nullarc_native_integration.c", []))
    for comp in components.values():
        for rel in comp["linked"]:
            src = pathlib.Path(rel)
            items.append((src.stem, src, []))
    for rel in CAPTURE_MODULES:
        src = ROOT / rel
        extra = ["-Ddlopen=test_dlopen", "-Ddlsym=test_dlsym"] if rel.endswith("nvmtl_air_nir_loader.c") else []
        items.append((src.stem, src, extra))
    for rel in BASE_DEVICE_MODULES:
        src = ROOT / rel
        items.append((src.stem, src, []))
    items.append(("test_item337_native_integration", TEST_C, []))
    return items


def build_variant(label: str, sanitize: bool, components: dict[str, dict],
                  include_dirs: list[str], cc: str) -> tuple[pathlib.Path, pathlib.Path, pathlib.Path]:
    outdir = BUILD_ROOT / label
    if outdir.exists():
        shutil.rmtree(outdir)
    outdir.mkdir(parents=True)
    flags = ["-std=c11", "-Wall", "-Wextra", "-Werror"]
    if sanitize:
        flags += ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    else:
        flags += ["-O2"]
    inc_flags = [f"-I{d}" for d in include_dirs]
    objs: list[pathlib.Path] = []
    for name, src, extra in source_list(components):
        obj = outdir / f"{name}.o"
        cmd = nice_cmd(cc, *flags, *inc_flags, *extra, "-c", str(src), "-o", str(obj))
        must(cmd, label=f"compile {name} ({label})")
        objs.append(obj)
    archive = outdir / "libnullarc_native_integration.a"
    must(nice_cmd("ar", "rcs", str(archive), str(outdir / "integration.o")),
         label=f"archive ({label})")
    binary = outdir / "test_item337_native_integration"
    link = nice_cmd(cc, "-std=c11", *(["-O1", "-g", "-fsanitize=address,undefined",
                                      "-fno-sanitize-recover=all"] if sanitize else ["-O2"]),
                    *[str(o) for o in objs], "-o", str(binary))
    must(link, label=f"link ({label})")
    return binary, outdir, archive


def run_binary(binary: pathlib.Path, label: str) -> tuple[str, str]:
    env = {
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(BUILD_ROOT / "home"),
        "TMPDIR": str(BUILD_ROOT / "tmp"),
    }
    (BUILD_ROOT / "home").mkdir(exist_ok=True)
    (BUILD_ROOT / "tmp").mkdir(exist_ok=True)
    proc = run(nice_cmd(str(binary)), env=env)
    out = proc.stdout.strip()
    if proc.returncode != 0:
        print(f"  [{label}] " + "\n  ".join(out.splitlines()))
        raise RuntimeError(f"{label} test binary failed (exit {proc.returncode}):\n{out}")
    if "FAIL " in out:
        raise RuntimeError(f"{label} test binary reported FAIL:\n{out}")
    summary = ""
    evidence = ""
    for line in out.splitlines():
        if line.startswith("Item337 native integration:"):
            summary = line
        if line.startswith("EVIDENCE item337"):
            evidence = line
    if not summary or not evidence:
        raise RuntimeError(f"{label} missing summary/evidence:\n{out}")
    m = re.search(r"Item337 native integration: (\d+) checks, 0 failures", summary)
    if not m or int(m.group(1)) < 500:
        raise RuntimeError(f"{label} unexpected summary: {summary}")
    return summary, evidence


def nm_symbols(path: pathlib.Path, args: list[str]) -> list[str]:
    out = must(nice_cmd("nm", *args, str(path)), label=f"nm {' '.join(args)} {path.name}")
    syms = []
    for line in out.splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split()
        syms.append(parts[-1])
    return sorted(set(syms))


def defined_global_symbols(path: pathlib.Path) -> list[str]:
    out = must(nice_cmd("nm", "-g", "--defined-only", str(path)), label=f"nm -g {path.name}")
    syms = []
    for line in out.splitlines():
        parts = line.strip().split()
        if len(parts) >= 3:
            syms.append(parts[-1])
    return sorted(set(syms))


def normalized_import(sym: str) -> str:
    return sym.lstrip("_")


def audit_objects_and_binary(release_dir: pathlib.Path, release_bin: pathlib.Path,
                             san_bin: pathlib.Path, failures: list[str]) -> dict:
    integ_obj = release_dir / "integration.o"
    undefined = [normalized_import(s) for s in nm_symbols(integ_obj, ["-u"])]
    for sym in undefined:
        if sym in OBJ_ALLOWED_EXACT:
            continue
        if any(sym.startswith(p) for p in OBJ_ALLOWED_PREFIXES):
            continue
        failures.append(f"object audit: unexpected integration.o undefined symbol {sym!r}")

    header_text = (INTEG_DIR / "nullarc_native_integration.h").read_text()
    declared = set(re.findall(r"\b(nullarc_native_integration_[a-z0-9_]+)\s*\(", header_text))
    defined = {s.lstrip("_") for s in defined_global_symbols(integ_obj)}
    missing = sorted(declared - defined)
    if missing:
        failures.append(f"ABI audit: declared functions missing: {missing}")
    extra = sorted(s for s in defined if not s.startswith("nullarc_native_integration_"))
    if extra:
        failures.append(f"ABI audit: non-integration globals defined: {extra}")
    for s in defined_global_symbols(integ_obj):
        if FORBIDDEN_SYMBOL_RE.match(s):
            failures.append(f"object audit: forbidden defined symbol {s}")

    # Source-level string literals in new objects must not reference runtimes.
    new_objects = ["integration.o", "nvmtl_n3d_runtime.o", "nullarc_native_resources.o",
                   "nullarc_native_resources_device.o", "nvmtl_native_plan.o",
                   "nvmtl_native_plan_capture.o", "nullarc_native_sync.o",
                   "test_item337_native_integration.o"]
    new_string_hits: list[str] = []
    for name in new_objects:
        obj = release_dir / name
        out = must_lossy(["strings", "-a", str(obj)], label=f"strings {name}")
        for line in out.splitlines():
            low = line.lower()
            if any(tok.lower() in low for tok in FORBIDDEN_DEP_SUBSTRINGS):
                new_string_hits.append(f"{name}: {line}")
    if new_string_hits:
        failures.append("string audit: forbidden runtime strings in new/prereq objects: "
                        + "; ".join(new_string_hits[:5]))

    # Known pre-existing main capture-module narrative strings (not symbols/loads).
    preexisting_hits: list[str] = []
    for name in ("nvmtl_air_nir_loader.o", "nvmtl_native_render_g1_plan.o",
                 "nvmtl_native_render_g1_exec.o"):
        obj = release_dir / name
        out = must_lossy(["strings", "-a", str(obj)], label=f"strings {name}")
        for line in out.splitlines():
            low = line.lower()
            if any(tok.lower() in low for tok in FORBIDDEN_DEP_SUBSTRINGS):
                preexisting_hits.append(f"{name}: {line.strip()}")

    # Final symbol/dependency audit.
    rel_deps: list[str] = []
    for label, binary in (("release", release_bin), ("sanitize", san_bin)):
        if binary is None:
            continue
        undef_bin = nm_symbols(binary, ["-u"])
        for sym in undef_bin:
            if FORBIDDEN_SYMBOL_RE.match(sym):
                failures.append(f"binary audit ({label}): forbidden import {sym}")
        otool = must(nice_cmd("otool", "-L", str(binary)), label=f"otool -L {label}")
        deps = []
        for line in otool.splitlines()[1:]:
            line = line.strip()
            if not line:
                continue
            deps.append(line.split()[0])
        allowed_dep = re.compile(r"^/usr/lib/libSystem\.B\.dylib$")
        for dep in deps:
            if label == "release":
                if not allowed_dep.match(dep):
                    failures.append(f"binary audit (release): unexpected dylib dependency {dep}")
            else:
                if not (allowed_dep.match(dep) or "libclang_rt.asan" in dep or "libclang_rt.ubsan" in dep):
                    failures.append(f"binary audit (sanitize): unexpected dylib dependency {dep}")
            for tok in FORBIDDEN_DEP_SUBSTRINGS:
                if tok in dep:
                    failures.append(f"binary audit ({label}): forbidden dependency {dep}")
        weak = run(nice_cmd("otool", "-l", str(binary)))
        for weak_load in ("LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB", "LC_LOAD_UPWARD_DYLIB"):
            if weak.returncode == 0 and weak_load in weak.stdout:
                failures.append(f"binary audit ({label}): unexpected {weak_load} load command")
        if label == "release":
            rel_deps = deps

    defs = {s for s in defined_global_symbols(release_bin)}
    missing_req = [s for s in REQUIRED_DEFINED_SYMBOLS if s not in defs]
    if missing_req:
        failures.append(f"link audit: required real-module symbols absent: {missing_req}")

    return {
        "undefined_integration": len(undefined),
        "declared_api": len(declared),
        "defined_api": len(defined),
        "release_deps": rel_deps,
        "required_present": len(REQUIRED_DEFINED_SYMBOLS) - len(missing_req),
        "required_total": len(REQUIRED_DEFINED_SYMBOLS),
        "preexisting_string_hits": sorted(set(preexisting_hits)),
    }


def audit_privacy(failures: list[str]) -> int:
    patterns = [
        "/" + "Users/", "/" + "home/", r"[A-Za-z]:\\\\" + "Users",
        r"ghp_[A-Za-z0-9]{20,}", r"github_pat_[A-Za-z0-9_]+", r"AKIA[0-9A-Z]{16}",
        r"-----BEGIN [A-Z ]*PRIVATE KEY-----", r"xox[baprs]-[A-Za-z0-9-]+",
        r"[A-Za-z0-9._%+-]+@" + r"[A-Za-z0-9.-]+\.[A-Za-z]{2,}",
    ]
    scanned = 0
    for rel in ITEM337_FILES:
        path = ROOT / rel
        if not path.exists():
            failures.append(f"privacy audit: expected item337 file missing: {rel}")
            continue
        scanned += 1
        text = path.read_text(errors="replace")
        for pat in patterns:
            m = re.search(pat, text)
            if m:
                failures.append(f"privacy audit: pattern {pat!r} matched in {rel}: {m.group(0)!r}")
    return scanned


def audit_paths(failures: list[str]) -> list[str]:
    out = must(["git", "status", "--porcelain", "--untracked-files=all"], label="git status")
    paths = []
    for line in out.splitlines():
        if not line.strip():
            continue
        p = line[3:].strip()
        if " -> " in p:
            p = p.split(" -> ", 1)[1]
        paths.append(p)
        if not any(p == a or p.startswith(a) for a in ALLOWED_PRIVATE_PATHS):
            failures.append(f"path audit: unexpected worktree change {p}")
    return paths


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["all", "release", "sanitize", "audit"], default="all")
    args = ap.parse_args()
    print("Item 337 native integration offline suite")
    failures: list[str] = []
    components, include_dirs = resolve_prerequisites(failures)
    if failures:
        for f in failures:
            print(f"ERROR {f}")
        print("Item 337 offline suite: MISSING/INVALID PREREQUISITES (not a pass)")
        return 2

    cc = os.environ.get("CC", "cc")
    try:
        audit_sources(failures)
        release_bin = release_dir = archive = None
        san_bin = san_dir = None
        release_summary = release_evidence = ""
        san_summary = san_evidence = ""
        if args.mode in ("all", "release", "audit"):
            release_bin, release_dir, archive = build_variant(
                "release", False, components, include_dirs, cc)
        if args.mode in ("all", "sanitize", "audit"):
            san_bin, san_dir, _ = build_variant("sanitize", True, components, include_dirs, cc)
        if args.mode in ("all", "release"):
            release_summary, release_evidence = run_binary(release_bin, "release")
        if args.mode in ("all", "sanitize"):
            san_summary, san_evidence = run_binary(san_bin, "sanitize")
        if args.mode == "all":
            if san_evidence != release_evidence or san_summary != release_summary:
                failures.append("release/sanitize evidence mismatch")
        audit = audit_objects_and_binary(release_dir, release_bin, san_bin, failures)
        privacy_n = audit_privacy(failures)
        changed = audit_paths(failures)
        if failures:
            for f in failures:
                print(f"FAIL {f}")
            print("Item 337 offline suite: FAIL")
            return 1
        print(f"  source/include/fallback audit: OK ({audit['declared_api']} integration ABI functions, "
              f"{len(components)} pinned components)")
        if release_summary:
            print(f"  {release_summary}")
            print(f"  {release_evidence}")
        if san_summary:
            print(f"  {san_summary}")
            print(f"  {san_evidence}")
        print(f"  object symbol audit: OK ({audit['undefined_integration']} allowlisted imports in integration.o; "
              f"defined API {audit['defined_api']}/{audit['declared_api']})")
        print(f"  link/dependency audit: OK ({audit['required_present']}/{audit['required_total']} required real "
              f"symbols; release otool -L: {', '.join(audit['release_deps'])}; sanitizer allowed system runtime only)")
        if audit["preexisting_string_hits"]:
            print(f"  informative: {len(audit['preexisting_string_hits'])} pre-existing narrative strings in main "
                  f"capture objects (no imports/dylibs/dlopen symbols); integration/prereq objects: 0")
        print(f"  privacy audit: OK ({privacy_n} item337 files)")
        print(f"  path audit: OK ({len(changed)} item337 worktree path(s), no public CI/Makefile/other paths)")
        print("Item 337 offline suite: PASS (offline CPU only; not production frontend or GPU acceptance)")
        return 0
    except Exception as exc:  # noqa: BLE001
        for f in failures:
            print(f"FAIL {f}")
        print(f"ERROR {exc}")
        print("Item 337 offline suite: FAIL")
        return 1


if __name__ == "__main__":
    sys.exit(main())
