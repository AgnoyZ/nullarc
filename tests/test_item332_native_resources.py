#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 332 (3E) offline suite: native independent resource management.

Runs strictly offline on CPU in a temporary build directory:
  1. source/include/wiring audit of the new module only under src/native/resources/;
  2. clean-object nm dependency audit (undefined-symbol allowlist, exported ABI
     symbol presence, forbidden Vulkan/RADV/Turnip/LLVM/metal2vulkan/dloader/
     IOKit/Metal symbols absent);
  3. real-module link + run: production nullarc_native_resources.c +
     nullarc_native_resources_device.c linked against the existing real
     src/nmplugin/nvmtl_native_device.c (offline mock transport) and
     src/nmplugin/nvmtl_native_heap.c, ASan + UBSan;
  4. injected-provider link + run: production core + real nvmtl_native_heap.c
     with a stateful fault-injecting BO/GPUVA double (no device module);
  5. otool -L dependency audit on both binaries and linked-symbol proof.

Scope: offline CPU validation only. No IOKit, GPU submission, Metal, Vulkan,
RADV, Turnip, LLVM or metal2vulkan runtime is loaded or claimed. The mock
transport/injected double are test doubles, not production hardware paths.
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent

PROD_HDR = "src/native/resources/nullarc_native_resources.h"
PROD_CORE = "src/native/resources/nullarc_native_resources.c"
PROD_ADAPTER = "src/native/resources/nullarc_native_resources_device.c"
PROD_FILES = (PROD_HDR, PROD_CORE, PROD_ADAPTER)
EXISTING_DEVICE_C = "src/nmplugin/nvmtl_native_device.c"
EXISTING_HEAP_C = "src/nmplugin/nvmtl_native_heap.c"
TEST_REAL_C = "tests/test_item332_native_resources.c"
TEST_INJECT_C = "tests/test_item332_native_resources_inject.c"

INCLUDE_DIRS = ("-Isrc/native/resources", "-Isrc/nmplugin")

ALLOWED_INCLUDES = {
    PROD_HDR: {
        "<stddef.h>",
        "<stdint.h>",
        '"../../nmplugin/nvmtl_native_device.h"',
        '"../../nmplugin/nvmtl_native_heap.h"',
    },
    PROD_CORE: {
        '"nullarc_native_resources.h"',
        "<limits.h>",
        "<stdlib.h>",
        "<string.h>",
    },
    PROD_ADAPTER: {
        '"nullarc_native_resources.h"',
    },
}

CORE_LIBC_UNDEF = {"___stack_chk_fail", "___stack_chk_guard", "___bzero"}
CORE_UNDEF_ALLOW = CORE_LIBC_UNDEF | {
    "_calloc",
    "_free",
    "_memcpy",
    "_memset",
    "_nvmtl_heap_alloc",
    "_nvmtl_heap_alloc_placement",
    "_nvmtl_heap_complete_fence",
    "_nvmtl_heap_free",
    "_nvmtl_heap_get_stats",
    "_nvmtl_heap_init",
    "_nvmtl_heap_lookup",
    "_nvmtl_heap_make_aliasable",
    "_nvmtl_heap_use",
    "_nvmtl_heap_validate",
}
ADAPTER_UNDEF_ALLOW = CORE_LIBC_UNDEF | {
    "_nvmtl_native_device_bo_alloc",
    "_nvmtl_native_device_bo_import_iosurface",
    "_nvmtl_native_device_bo_pin",
    "_nvmtl_native_device_bo_unpin",
    "_nvmtl_native_device_bo_unref",
    "_nvmtl_native_va_validate_range",
}

REQUIRED_EXPORTS = {
    "_nullarc_native_res_abi_version",
    "_nullarc_native_res_handle_make",
    "_nullarc_native_res_handle_index",
    "_nullarc_native_res_handle_generation",
    "_nullarc_native_res_handle_is_valid",
    "_nullarc_native_res_config_init",
    "_nullarc_native_res_manager_create",
    "_nullarc_native_res_manager_destroy",
    "_nullarc_native_res_buffer_create",
    "_nullarc_native_res_buffer_import_iosurface",
    "_nullarc_native_res_texture_create",
    "_nullarc_native_res_texture_import_iosurface",
    "_nullarc_native_res_heap_create",
    "_nullarc_native_res_heap_alloc_buffer",
    "_nullarc_native_res_heap_place_buffer",
    "_nullarc_native_res_heap_alloc_texture",
    "_nullarc_native_res_heap_place_texture",
    "_nullarc_native_res_heap_make_aliasable",
    "_nullarc_native_res_retain",
    "_nullarc_native_res_release",
    "_nullarc_native_res_validate",
    "_nullarc_native_res_lease_acquire",
    "_nullarc_native_res_lease_release",
    "_nullarc_native_res_lease_describe",
    "_nullarc_native_res_query",
    "_nullarc_native_res_heap_query",
    "_nullarc_native_res_buffer_validate_range",
    "_nullarc_native_res_heap_validate_range",
    "_nullarc_native_res_texture_subresource",
    "_nullarc_native_res_texture_validate_region",
    "_nullarc_native_res_submission_acquire",
    "_nullarc_native_res_notify_completion",
    "_nullarc_native_res_retire_submission_resource",
    "_nullarc_native_res_sync_validate_resource",
    "_nullarc_native_res_get_stats",
    "_nullarc_native_res_device_ops_native_device",
}

REAL_LINKED_SYMBOLS = (
    "_nullarc_native_res_manager_create",
    "_nullarc_native_res_device_ops_native_device",
    "_nvmtl_native_device_bo_alloc",
    "_nvmtl_native_device_bo_import_iosurface",
    "_nvmtl_native_va_validate_range",
    "_nvmtl_heap_init",
    "_nvmtl_heap_alloc_placement",
)

FORBIDDEN_SOURCE_PATTERNS = (
    ("dlopen/dlsym call", r"\b(?:dlopen|dlsym)\s*\("),
    ("process spawn call", r"\b(?:posix_spawn[A-Za-z0-9_]*|popen|system|execv[A-Za-z0-9_]*|execl[A-Za-z0-9_]*|fork|vfork)\s*\("),
    ("Vulkan call/token", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\b"),
    ("LLVM token", r"\bLLVM[A-Za-z0-9_]*\b"),
    ("metal2vulkan token", r"metal2vulkan"),
    ("RADV/Turnip/Mesa token", r"\b(?:RADV|radv|Turnip|turnip|Mesa)\b"),
    ("Vulkan token", r"\b(?:Vulkan|vulkan|VULKAN)\b"),
    ("Objective-C/Metal framework token", r"\b(?:objc_msgSend|MTLDevice|MTLTexture|MTLBuffer|IOSurfaceRef|IOSurfaceCreate|Metal\b)"),
    ("IOKit include", r'#\s*include\s*[<"]IOKit'),
    ("Metal include", r'#\s*include\s*[<"](?:Metal|Foundation|IOSurface)'),
    ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
)

OTOOL_ALLOWED_LINE = re.compile(
    r"^\s*(/usr/lib/|/System/Library/|@rpath/libclang_rt\.|"
    r"/Library/Developer/CommandLineTools/usr/lib/clang/|@loader_path/|@executable_path/)"
)
OTOOL_FORBIDDEN = (
    "vulkan", "Vulkan", "llvm", "LLVM", "radv", "RADV", "turnip", "Turnip",
    "metal2vulkan", "translator", "libnvmtl_translate", "Metal", "IOKit",
    "IOSurface", "objc",
)

ALLOWED_PATH_PREFIXES = (
    "src/native/resources/",
    "tests/test_item332_",
    "tests/run_item332_",
    "docs/item332-",
)


def run(cmd, *, env=None, cwd=ROOT, timeout=900):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )


def strip_c_comments_and_strings(text: str) -> str:
    out = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line_comment"
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block_comment"
                i += 2
                continue
            if c == '"':
                state = "string"
                out.append(" ")
                i += 1
                continue
            if c == "'":
                state = "char"
                out.append(" ")
                i += 1
                continue
            out.append(c)
            i += 1
        elif state == "line_comment":
            if c == "\n":
                state = "code"
                out.append("\n")
            i += 1
        elif state == "block_comment":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
                continue
            if c == "\n":
                out.append("\n")
            i += 1
        elif state == "string":
            if c == "\\":
                i += 2
                continue
            if c == '"':
                state = "code"
            i += 1
        elif state == "char":
            if c == "\\":
                i += 2
                continue
            if c == "'":
                state = "code"
            i += 1
    return "".join(out)


def audit_sources(failures: list[str]) -> None:
    for rel in PROD_FILES:
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing production file: {rel}")
            continue
        text = path.read_text(encoding="utf-8")
        if "SPDX-License-Identifier: MIT" not in text:
            failures.append(f"{rel}: missing MIT SPDX header")
        # Include allowlist.
        includes = re.findall(r'^\s*#\s*include\s*([<"][^>"]+[>"])', text, re.M)
        for inc in includes:
            if inc not in ALLOWED_INCLUDES[rel]:
                failures.append(f"{rel}: disallowed include {inc}")
        for needed in ALLOWED_INCLUDES[rel]:
            if needed not in includes:
                failures.append(f"{rel}: expected include missing {needed}")
        stripped = strip_c_comments_and_strings(text)
        for label, pat in FORBIDDEN_SOURCE_PATTERNS:
            if re.search(pat, stripped):
                failures.append(f"{rel}: forbidden {label} in code")

    # Header ABI invariants.
    header = (ROOT / PROD_HDR).read_text(encoding="utf-8")
    for tok in (
        "#define NULLARC_NATIVE_RES_ABI_VERSION              1u",
        "nullarc_native_res_handle_make(uint32_t index, uint32_t generation)",
        "nullarc_native_res_device_ops_native_device",
        "NULLARC_NATIVE_RES_RECLAIM_DEFERRED",
        "NULLARC_NATIVE_RES_TERMINAL_SUCCESS     = 3",
        "nullarc_native_res_sync_validate_resource",
        "nullarc_native_res_submission_acquire",
        "nullarc_native_res_notify_completion",
        "nullarc_native_res_retire_submission_resource",
    ):
        if tok not in header:
            failures.append(f"header missing ABI token: {tok!r}")

    core = (ROOT / PROD_CORE).read_text(encoding="utf-8")
    adapter = (ROOT / PROD_ADAPTER).read_text(encoding="utf-8")
    for tok in (
        "nvmtl_heap_alloc_placement(",
        "nvmtl_heap_alloc(",
        "nvmtl_heap_free(",
        "nvmtl_heap_complete_fence(",
        "nvmtl_heap_use(",
        "nvmtl_heap_make_aliasable(",
        "device.bo_pin(",
        "device.bo_unpin(",
        "device.va_validate(",
        "iosurface.release(",
    ):
        if tok not in core:
            failures.append(f"core missing expected contract call: {tok!r}")
    for tok in (
        "nvmtl_native_device_bo_alloc(",
        "nvmtl_native_device_bo_import_iosurface(",
        "nvmtl_native_device_bo_unref(",
        "nvmtl_native_device_bo_pin(",
        "nvmtl_native_device_bo_unpin(",
        "nvmtl_native_va_validate_range(",
    ):
        if tok not in adapter:
            failures.append(f"device adapter missing real-module call: {tok!r}")

    # No production/default wiring was added by 3E.
    wiring_candidates = [ROOT / "Makefile", ROOT / "tools" / "nullarc_offline_ci.py",
                         ROOT / "src" / "nmplugin" / "build.sh"]
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.is_file() and p.suffix in (".c", ".h", ".m", ".mm"):
            wiring_candidates.append(p)
    for p in wiring_candidates:
        if not p.is_file():
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if "nullarc_native_resources" in text or "src/native/resources" in text:
            failures.append(f"unexpected public/default-path wiring: {p.relative_to(ROOT)}")

    # Only target worktree paths may be added/modified.
    proc = run(["git", "status", "--porcelain", "--untracked-files=all"])
    if proc.returncode == 0:
        for line in proc.stdout.splitlines():
            if not line.strip():
                continue
            path = line[3:].strip()
            if " -> " in path:
                path = path.split(" -> ", 1)[1]
            if not path.startswith(ALLOWED_PATH_PREFIXES):
                failures.append(f"out-of-scope worktree change: {path}")


def nm_undefined(obj: pathlib.Path) -> list[str]:
    proc = run(["nm", "-u", str(obj)])
    if proc.returncode != 0:
        return ["<nm failed>"]
    symbols = []
    for line in proc.stdout.splitlines():
        parts = line.split()
        if not parts:
            continue
        if len(parts) >= 2 and parts[-2] in ("U", "w", "v"):
            symbols.append(parts[-1])
        elif parts[0].startswith("_"):
            symbols.append(parts[0])
    return sorted(set(symbols))


def nm_defined_global(binary: pathlib.Path) -> set[str]:
    proc = run(["nm", "-g", str(binary)])
    if proc.returncode != 0:
        return set()
    out = set()
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] in ("T", "D", "B", "S", "R"):
            out.add(parts[-1])
        elif len(parts) == 2 and parts[-2] in ("T", "D", "B", "S", "R"):
            out.add(parts[-1])
    return out


def audit_clean_objects(tmp: pathlib.Path, cc: str) -> None:
    obj_core = tmp / "nullarc_native_resources_clean.o"
    obj_adapter = tmp / "nullarc_native_resources_device_clean.o"
    for src, obj in ((PROD_CORE, obj_core), (PROD_ADAPTER, obj_adapter)):
        proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *INCLUDE_DIRS,
                    "-c", src, "-o", str(obj)])
        if proc.returncode != 0:
            raise SystemExit(f"clean object build failed for {src}:\n{proc.stdout}")
    core_u = nm_undefined(obj_core)
    adapter_u = nm_undefined(obj_adapter)
    failures = []
    for sym in core_u:
        if sym not in CORE_UNDEF_ALLOW:
            failures.append(f"core disallowed undefined symbol: {sym}")
    for sym in adapter_u:
        if sym not in ADAPTER_UNDEF_ALLOW:
            failures.append(f"adapter disallowed undefined symbol: {sym}")
    exported = nm_defined_global(obj_core) | nm_defined_global(obj_adapter)
    missing = sorted(REQUIRED_EXPORTS - exported)
    if missing:
        failures.append(f"missing exported ABI symbols: {missing}")
    extra_forbidden = [s for s in exported
                       if re.search(r"(vk|LLVM|RADV|Turnip|metal2vulkan|dlopen|dlsym)", s)]
    if extra_forbidden:
        failures.append(f"forbidden exported symbols: {extra_forbidden}")
    if failures:
        for f in failures:
            print(f"  AUDIT FAIL: {f}", file=sys.stderr)
        raise SystemExit(1)
    print(f"  clean-object dependency audit: OK (core undefined={len(core_u)}, "
          f"adapter undefined={len(adapter_u)}, exported={len(exported)}, "
          f"abi_required={len(REQUIRED_EXPORTS)})")


def check_otool(binary: pathlib.Path, label: str, failures: list[str]) -> None:
    proc = run(["otool", "-L", str(binary)])
    if proc.returncode != 0:
        failures.append(f"otool -L failed for {label}: {proc.stdout}")
        return
    lines = proc.stdout.splitlines()[1:]
    deps = []
    for first in [ln for ln in lines if ln.strip()]:
        deps.append(first.split(" (", 1)[0].strip())
    for dep in deps:
        if not OTOOL_ALLOWED_LINE.match(dep):
            failures.append(f"{label}: unexpected linked library {dep}")
        for bad in OTOOL_FORBIDDEN:
            if bad in dep:
                failures.append(f"{label}: forbidden linked dependency {dep}")
    print(f"  otool -L {label}: {len(deps)} system/runtime dependencies, zero forbidden")


def build_and_run(tmp: pathlib.Path, cc: str, env: dict[str, str], name: str,
                  sources: list[str], test_c: str, label: str, failures: list[str]) -> pathlib.Path | None:
    binary = tmp / name
    cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
           *INCLUDE_DIRS, test_c, *sources, "-o", str(binary)]
    proc = run(cmd, env=env)
    if proc.returncode != 0:
        failures.append(f"{label} build failed:\n{proc.stdout}")
        return None
    r = run([str(binary)], env=env)
    if r.returncode != 0:
        failures.append(f"{label} test failed rc={r.returncode}:\n{r.stdout}")
        return binary
    summary = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ""
    m = re.search(r"(\d+) checks, (\d+) failures", summary)
    if not m or int(m.group(2)) != 0 or int(m.group(1)) < 50:
        failures.append(f"{label} unexpected summary: {summary!r}\n{r.stdout}")
    else:
        print(f"  [{label}] {summary}")
    return binary


def main() -> int:
    failures: list[str] = []
    print("Item 332 (3E) native resources offline suite")
    audit_sources(failures)
    for f in failures:
        print(f"  SOURCE AUDIT FAIL: {f}", file=sys.stderr)
    if failures:
        print("Item 332 offline suite: FAIL")
        return 1
    print("  source/include/wiring audit: OK")

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item332-resources-", dir=str(build_root)))
    try:
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
        cc = os.environ.get("CC", "cc")

        audit_clean_objects(tmp, cc)

        print("  [real-module link] resources core + device adapter + existing "
              "nvmtl_native_device.c (offline mock transport) + nvmtl_native_heap.c")
        real_bin = build_and_run(
            tmp, cc, env, "test_item332_native_resources_real",
            [PROD_CORE, PROD_ADAPTER, EXISTING_DEVICE_C, EXISTING_HEAP_C],
            TEST_REAL_C, "real-module", failures)

        print("  [injected-provider link] resources core + existing nvmtl_native_heap.c "
              "+ fault-injecting BO/GPUVA double (no device module)")
        inject_bin = build_and_run(
            tmp, cc, env, "test_item332_native_resources_inject",
            [PROD_CORE, EXISTING_HEAP_C],
            TEST_INJECT_C, "injected-provider", failures)

        for binary, label in ((real_bin, "real-module binary"), (inject_bin, "injected-provider binary")):
            if binary is None:
                continue
            check_otool(binary, label, failures)
            defined = nm_defined_global(binary)
            if label == "real-module binary":
                missing = [s for s in REAL_LINKED_SYMBOLS if s not in defined]
                if missing:
                    failures.append(f"real-module binary missing linked real symbols: {missing}")
                else:
                    print(f"  real linked-symbol proof: {len(REAL_LINKED_SYMBOLS)} real symbols present")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        for f in failures:
            print(f"  FAIL: {f}", file=sys.stderr)
        print("Item 332 offline suite: FAIL")
        return 1
    print("Item 332 offline suite: PASS (offline CPU only; not a hardware/driver acceptance claim)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
