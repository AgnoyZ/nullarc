#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 334 offline runner and dependency/source audit for 3G native sync.

Strictly CPU-only and hermetic:
  * audits src/native/sync C ABI purity (standard headers + existing pure
    compatible contract headers only, no driver/Vulkan/Turnip/RADV/LLVM/IOKit
    calls or includes, no environment/subprocess/dynamic-loader usage);
  * confirms no public file/Makefile/CI/other task path was modified and only
    Item 334 paths were added;
  * compiles and runs tests/test_item334_native_sync.c with ASan + UBSan using
    injected completion/timeout/fault/device-loss events (no ioctl/GPU/Metal);
  * builds the real shared module and separate ABI link consumer through
    tools/item334_native_sync_build_audit.sh, and independently audits otool -L,
    nm exports/imports and raw strings for forbidden dependencies.

Injected-event tests are not production capability or full driver compliance.

Run with: nice -n 15 python3 -B tests/test_item334_native_sync.py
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
SYNC_DIR = ROOT / "src" / "native" / "sync"
CORE_H = SYNC_DIR / "nullarc_native_sync.h"
CORE_C = SYNC_DIR / "nullarc_native_sync.c"
G2_H = SYNC_DIR / "nullarc_native_sync_g2.h"
G2_C = SYNC_DIR / "nullarc_native_sync_g2.c"
TEST_C = ROOT / "tests" / "test_item334_native_sync.c"
LINK_C = ROOT / "tests" / "test_item334_native_sync_link.c"
DOC = ROOT / "docs" / "item334-native-sync.md"
BUILD_AUDIT = ROOT / "tools" / "item334_native_sync_build_audit.sh"
RUNNER = ROOT / "tests" / "run_item334_native_sync.sh"
BASELINE = "b8d39dee768e75bb45f7cc825fde494e5d96be64"

ALLOWED_INCLUDES = {
    "nullarc_native_sync.h": {"<stddef.h>", "<stdint.h>"},
    "nullarc_native_sync.c": {
        '"nullarc_native_sync.h"', "<sched.h>", "<stdatomic.h>",
        "<stdlib.h>", "<string.h>",
    },
    "nullarc_native_sync_g2.h": {
        "<stdint.h>", '"nullarc_native_sync.h"',
        '"../../nmplugin/nvmtl_completion.h"',
        '"../../nmplugin/nvmtl_native_driver.h"',
    },
    "nullarc_native_sync_g2.c": {
        '"nullarc_native_sync_g2.h"', "<sched.h>", "<stdatomic.h>",
        "<stdlib.h>", "<string.h>",
    },
}

ALLOWED_PATHS = (
    "src/native/sync/",
    "tests/test_item334_native_sync",
    "tests/run_item334_native_sync.sh",
    "tools/item334_native_sync_build_audit.sh",
    "docs/item334-native-sync.md",
)

FORBIDDEN_CALL_RE = re.compile(
    r"\b(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|fork|vfork|execve|"
    r"execl|execv|getenv|setenv|unsetenv|ioctl|syscall|IOConnect[A-Za-z0-9_]*|"
    r"IOService[A-Za-z0-9_]*|IOMainPort[A-Za-z0-9_]*|objc_msgSend|"
    r"vk[A-Z][A-Za-z0-9_]*|LLVM[A-Za-z0-9_]*|xlate_[A-Za-z0-9_]*|"
    r"nvmtl_vk_[A-Za-z0-9_]*)\s*\("
)
FORBIDDEN_CODE_TOKENS = (
    "metal2vulkan", "libvulkan", "libLLVM", "libnvmtl_translate", "air-opt",
    "Turnip", "turnip", "RADV", "radeon", "Radeon", "IOKit", "dlopen", "dlsym",
    "posix_spawn", "getenv", "IOConnect", "IOService", "IOMainPort",
)
FORBIDDEN_STRING_SUBSTRINGS = (
    "libvulkan", "libLLVM", "libnvmtl_translate", "air-opt", "metal2vulkan",
    "/" + "Volumes/", "/" + "Users/", "/" + "home/",
)
FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|"
    r"execv|fork|vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|IOConnect[A-Za-z0-9_]*|"
    r"IOService[A-Za-z0-9_]*|IOMainPort[A-Za-z0-9_]*|metal2vulkan[A-Za-z0-9_]*)$"
)
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|"
    r"xlate_|air_nir|dlopen|dlsym|IOKit|IOConnect|IOService|getenv|ioctl|"
    r"metal2vulkan"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libvulkan", "libLLVM", "libturnip", "metal2vulkan", "libnvmtl_translate",
    "air-opt", "vulkan", "Vulkan", "llvm", "LLVM", "radeon", "Radeon", "RADV",
    "turnip", "Turnip", "Metal", "IOKit",
)
REQUIRED_EXPORTS = {
    "_nullarc_native_sync_abi_version",
    "_nullarc_native_sync_create",
    "_nullarc_native_sync_destroy",
    "_nullarc_native_sync_submit_begin",
    "_nullarc_native_sync_submit_commit",
    "_nullarc_native_sync_submit_refuse",
    "_nullarc_native_sync_event_success",
    "_nullarc_native_sync_event_failure",
    "_nullarc_native_sync_event_timeout",
    "_nullarc_native_sync_event_device_lost",
    "_nullarc_native_sync_terminate_submission",
    "_nullarc_native_sync_terminate_queue",
    "_nullarc_native_sync_terminate_all",
    "_nullarc_native_sync_submission_query",
    "_nullarc_native_sync_fence_query",
    "_nullarc_native_sync_queue_query",
    "_nullarc_native_sync_get_stats",
    "_nullarc_native_resource_handle_make",
    "_nullarc_native_g2_adapter_create",
    "_nullarc_native_g2_adapter_destroy",
    "_nullarc_native_g2_adapter_submit",
    "_nullarc_native_g2_adapter_note_fault",
    "_nullarc_native_g2_adapter_note_metal_error",
    "_nullarc_native_g2_adapter_note_device_lost",
}
ALLOWED_DYLIB_IMPORTS = {
    "___bzero", "___stack_chk_fail", "___stack_chk_guard", "_bzero",
    "_calloc", "_free", "_memcpy", "_memset", "_sched_yield",
}
DOC_TOKENS = (
    BASELINE, "src/native/sync/", "nullarc_native_sync", "nullarc_native_sync_g2",
    "IN_FLIGHT_UNKNOWN", "UNSUBMITTED", "TERMINATED", "SUCCESS", "PENDING",
    "3D", "3E", "3F", "3G", "queue_progress", "resource_retire", "plan_retire",
    "fence", "G2", "commit_ex2", "nvmtl_drv_complete_fn", "nvmtl_cb_fault",
    "timeout", "duplicate", "device loss", "out-of-order", "queue watermark",
    "injected", "not production capability", "not full driver compliance",
    "no real ioctl", "no gpu command", "makefile", "offline",
)


def read(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8")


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


def strip_c_comments_and_literals(text: str) -> tuple[str, list[str]]:
    """Mask C comments and string/char literal contents for code-token scans."""
    out: list[str] = []
    literals: list[str] = []
    i = 0
    n = len(text)
    state = "code"
    buf: list[str] = []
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
                out.append('"')
                buf = []
                i += 1
                continue
            if c == "'":
                state = "char"
                out.append("'")
                buf = []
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
            else:
                if c == "\n":
                    out.append("\n")
                i += 1
        elif state == "string":
            if c == "\\":
                buf.append(c)
                if i + 1 < n:
                    buf.append(nxt)
                    i += 2
                else:
                    i += 1
            elif c == '"':
                literals.append("".join(buf))
                out.append('"')
                state = "code"
                i += 1
            else:
                buf.append(c)
                i += 1
        elif state == "char":
            if c == "\\":
                buf.append(c)
                if i + 1 < n:
                    buf.append(nxt)
                    i += 2
                else:
                    i += 1
            elif c == "'":
                literals.append("".join(buf))
                out.append("'")
                state = "code"
                i += 1
            else:
                buf.append(c)
                i += 1
    return "".join(out), literals


def audit_sources(failures: list[str]) -> None:
    expected_files = {CORE_H.name, CORE_C.name, G2_H.name, G2_C.name}
    if not SYNC_DIR.is_dir():
        failures.append("missing src/native/sync directory")
        return
    actual_files = {p.name for p in SYNC_DIR.iterdir() if p.is_file()}
    if actual_files != expected_files:
        failures.append(f"unexpected src/native/sync files: {sorted(actual_files)}")

    for path in (CORE_H, CORE_C, G2_H, G2_C):
        if not path.is_file():
            failures.append(f"missing source file {path.relative_to(ROOT)}")
            continue
        raw = read(path)
        code, literals = strip_c_comments_and_literals(raw)
        incs = set(re.findall(r'^\s*#\s*include\s*([<"][^>"]+[>"])', raw, re.MULTILINE))
        allowed = ALLOWED_INCLUDES.get(path.name, set())
        if incs != allowed:
            failures.append(
                f"{path.name} includes mismatch: got={sorted(incs)} expected={sorted(allowed)}"
            )
        for lit in literals:
            for bad in FORBIDDEN_STRING_SUBSTRINGS:
                if bad in lit:
                    failures.append(f"{path.name} forbidden string literal {lit!r} ({bad})")
        if FORBIDDEN_CALL_RE.search(code):
            failures.append(f"{path.name} contains forbidden call: {FORBIDDEN_CALL_RE.search(code).group(0)!r}")
        for tok in FORBIDDEN_CODE_TOKENS:
            if re.search(r"\b" + re.escape(tok) + r"\b", code):
                failures.append(f"{path.name} contains forbidden code token {tok!r}")

    core_h = read(CORE_H)
    core_c = read(CORE_C)
    g2_h = read(G2_H)
    g2_c = read(G2_C)
    for tok in (
        "NULLARC_NATIVE_SYNC_ABI_VERSION", "nullarc_native_resource_handle",
        "nullarc_native_queue_id", "nullarc_native_plan_handle",
        "nullarc_native_submission_id", "NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN",
        "NULLARC_NATIVE_SUBMISSION_UNSUBMITTED", "NULLARC_NATIVE_SUBMISSION_TERMINATED",
        "NULLARC_NATIVE_SYNC_DUPLICATE", "nullarc_native_sync_ops",
        "resource_retire", "plan_retire", "queue_progress",
        "nullarc_native_sync_event_timeout", "nullarc_native_sync_event_device_lost",
        "nullarc_native_sync_terminate_queue", "nullarc_native_sync_fence_query",
    ):
        if tok not in core_h and tok not in core_c:
            failures.append(f"core sync source missing token {tok!r}")
    for tok in (
        "nullarc_native_g2_commit_ex2_fn", "nvmtl_drv_complete_fn",
        "nvmtl_pm4_status", "nvmtl_cb_fault", "nvmtl_g2_runtime_capture",
        "nvmtl_g2_plane_usage_rec", "nullarc_native_g2_adapter_submit",
        "nullarc_native_g2_adapter_note_fault",
        "nullarc_native_g2_adapter_note_metal_error",
        "nullarc_native_g2_adapter_note_device_lost",
        "nvmtl_cb_fault_from_metal_error", "signal_completion_event",
        "commit_ex2", "unsubmitted", "IN_FLIGHT_UNKNOWN",
    ):
        if tok not in g2_h and tok not in g2_c:
            failures.append(f"G2 adapter source missing token {tok!r}")
    if "#include" in core_h and "nvmtl" in core_h:
        failures.append("core header must not include nmplugin headers")
    # Timeout must be non-terminal and must not retire resources early.
    if "NULLARC_NATIVE_REASON_TIMEOUT" not in core_h:
        failures.append("timeout reason missing from core header")
    if "repeated_timeouts" not in core_c or "timed_out_before_resolution" not in core_c:
        failures.append("timeout bookkeeping missing in core source")

    # Public files / Makefile / CI / other task directories must stay unwired.
    for rel in ("Makefile", "tools/nullarc_offline_ci.py"):
        text = read(ROOT / rel)
        if "item334" in text.lower() or "src/native/sync" in text:
            failures.append(f"{rel} must not reference Item 334 (no public/CI registration changes)")
    for path in (CORE_H, CORE_C, G2_H, G2_C, TEST_C, LINK_C, DOC, BUILD_AUDIT, RUNNER):
        if not path.is_file():
            failures.append(f"missing required Item 334 file {path.relative_to(ROOT)}")
    if not (TEST_C.is_file() and LINK_C.is_file()):
        return
    grep = run([
        "git", "grep", "-n", "-e", "nullarc_native_sync", "-e", "nullarc_native_g2_adapter",
        "-e", "item334", "--", "Makefile", "tools/nullarc_offline_ci.py", "src/nmplugin",
        "src/common", "src/winsys",
    ])
    if grep.returncode == 0 and grep.stdout.strip():
        failures.append(f"existing public files reference Item 334:\n{grep.stdout.strip()}")
    elif grep.returncode not in (0, 1):
        failures.append(f"git grep audit failed: {grep.stdout.strip()}")

    status = run(["git", "status", "--porcelain", "--untracked-files=all"])
    if status.returncode != 0:
        failures.append(f"git status failed: {status.stdout.strip()}")
    else:
        for line in status.stdout.splitlines():
            if not line.strip():
                continue
            path = line[3:].strip()
            if " -> " in path:
                path = path.split(" -> ", 1)[1].strip()
            if path.startswith(ALLOWED_PATHS):
                continue
            failures.append(f"unexpected modified/untracked path outside Item 334 scope: {line!r}")

    # New files must satisfy basic privacy/path hygiene.
    bad_tokens = ("/" + "Users/", "/" + "Volumes/", "-----BEGIN " + "PRIVATE KEY-----")
    for path in (CORE_H, CORE_C, G2_H, G2_C, TEST_C, LINK_C,
                 ROOT / "tests" / "test_item334_native_sync.py", RUNNER, BUILD_AUDIT, DOC):
        if not path.is_file():
            continue
        text = read(path)
        for bad in bad_tokens:
            if bad in text:
                failures.append(f"{path.relative_to(ROOT)} contains forbidden privacy/path token {bad!r}")

    doc_text = read(DOC)
    doc_low = doc_text.lower()
    for tok in DOC_TOKENS:
        if tok.lower() not in doc_low:
            failures.append(f"documentation missing required token {tok!r}")


def parse_nm_defined(text: str) -> set[str]:
    syms: set[str] = set()
    for line in text.splitlines():
        if not line.strip():
            continue
        tok = line.split()[-1]
        if tok.startswith("_"):
            syms.add(tok)
    return syms


def parse_nm_undefined(text: str) -> set[str]:
    syms: set[str] = set()
    for line in text.splitlines():
        if not line.strip():
            continue
        toks = line.split()
        tok = toks[-1]
        if tok.startswith("_") and (len(toks) == 1 or toks[-2] in ("U", "undefined")):
            syms.add(tok)
    return syms


def audit_binary_deps(binary: pathlib.Path, failures: list[str], *, is_dylib: bool) -> None:
    ot = run(["otool", "-L", str(binary)])
    if ot.returncode != 0:
        failures.append(f"otool -L failed for {binary.name}: {ot.stdout.strip()}")
    else:
        deps = []
        for line in ot.stdout.splitlines()[1:]:
            m = re.match(r"^\s+(\S+)\s+\(", line)
            if m:
                deps.append(m.group(1))
        if not deps:
            failures.append(f"otool -L produced no dependencies for {binary.name}")
        for dep in deps:
            if not (dep.startswith("/usr/lib/") or dep.startswith("/System/Library/") or
                    "libclang_rt." in dep or
                    dep == "@rpath/libnullarc_native_sync.dylib"):
                failures.append(f"{binary.name}: unexpected dependency {dep!r}")
            for bad in FORBIDDEN_DEP_SUBSTRINGS:
                if bad in dep:
                    failures.append(f"{binary.name}: forbidden dependency {dep!r} matches {bad!r}")


def audit_dylib(dylib: pathlib.Path, failures: list[str]) -> None:
    audit_binary_deps(dylib, failures, is_dylib=True)
    exp = run(["nm", "-gU", str(dylib)])
    if exp.returncode != 0:
        failures.append(f"nm -gU failed: {exp.stdout.strip()}")
    else:
        defined = parse_nm_defined(exp.stdout)
        for sym in sorted(defined):
            if not sym.startswith("_nullarc_native_"):
                failures.append(f"dylib unexpected export {sym}")
        missing = REQUIRED_EXPORTS - defined
        if missing:
            failures.append(f"dylib missing required exports: {sorted(missing)}")
        if FORBIDDEN_SYMBOL_RE.search(" ".join(sorted(defined))):
            failures.append("dylib exports contain forbidden symbol token")
        print(f"  dylib exports: {len(defined)} nullarc_native ABI symbols")
    undef = run(["nm", "-u", str(dylib)])
    if undef.returncode != 0:
        failures.append(f"nm -u failed: {undef.stdout.strip()}")
    else:
        imports = parse_nm_undefined(undef.stdout)
        if not imports:
            failures.append("dylib has no imported system symbols")
        for sym in sorted(imports):
            if sym not in ALLOWED_DYLIB_IMPORTS:
                failures.append(f"dylib unexpected imported symbol {sym}")
            if FORBIDDEN_IMPORT_RE.match(sym) or FORBIDDEN_SYMBOL_RE.search(sym):
                failures.append(f"dylib forbidden imported symbol {sym}")
        print(f"  dylib imports: {sorted(imports)}")
    raw = dylib.read_bytes()
    low = raw.lower()
    for bad in (b"libvulkan", b"libllvm", b"libturnip", b"metal2vulkan",
                b"libnvmtl_translate", b"air-opt", b"nvmtl_vk_", b"iokit",
                b"radeon", b"dlopen", b"dlsym"):
        if bad in low:
            failures.append(f"dylib raw bytes contain forbidden token {bad!r}")


def compile_and_run_c(cc: str, tmp: pathlib.Path, failures: list[str]) -> str:
    binary = tmp / "test_item334_native_sync"
    cmd = [
        cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-Isrc/native/sync",
        "src/native/sync/nullarc_native_sync.c",
        "src/native/sync/nullarc_native_sync_g2.c",
        "tests/test_item334_native_sync.c",
        "-pthread", "-o", str(binary),
    ]
    proc = run(cmd)
    if proc.returncode != 0:
        failures.append(f"C test compile failed:\n{proc.stdout.strip()}")
        return ""
    env = {
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(tmp),
        "ASAN_OPTIONS": "detect_leaks=0",
    }
    rr = run([str(binary)], env=env)
    if rr.returncode != 0:
        failures.append(f"C test failed rc={rr.returncode}:\n{rr.stdout.strip()}\n{rr.stderr.strip()}")
        return rr.stdout
    m = re.search(r"Item334 3G native sync: (\d+) checks, 0 failures", rr.stdout)
    if not m:
        failures.append(f"C test summary missing/failed: {rr.stdout.strip()!r}")
        return rr.stdout
    checks = int(m.group(1))
    if checks < 400:
        failures.append(f"C test check count unexpectedly low: {checks}")
    doc = read(DOC)
    if f"{checks} checks, 0 failures" not in doc:
        failures.append(f"documentation does not record current C check count {checks}")
    audit_binary_deps(binary, failures, is_dylib=False)
    undef = run(["nm", "-u", str(binary)])
    if undef.returncode == 0:
        for line in undef.stdout.splitlines():
            for tok in line.split():
                if tok.startswith("_") and FORBIDDEN_SYMBOL_RE.search(tok):
                    failures.append(f"test binary forbidden undefined symbol {tok}")
    else:
        failures.append(f"nm -u test binary failed: {undef.stdout.strip()}")
    print(f"  C tests: {checks} checks, 0 failures (ASan + UBSan, injected events)")
    return rr.stdout


def run_build_audit(cc: str, tmp: pathlib.Path, failures: list[str]) -> None:
    build_dir = tmp / "module_build"
    env = {
        "PATH": os.environ.get("PATH", "/usr/bin:/bin:/usr/sbin:/sbin"),
        "HOME": str(tmp),
        "CC": cc,
    }
    proc = run(["sh", "tools/item334_native_sync_build_audit.sh", str(build_dir)], env=env)
    if proc.returncode != 0:
        failures.append(f"build/audit script failed rc={proc.returncode}:\n{proc.stdout.strip()}")
        return
    if "Item334 native sync link consumer: OK" not in proc.stdout:
        failures.append(f"link consumer did not report OK:\n{proc.stdout.strip()}")
    if "Item334 native sync build/audit: OK" not in proc.stdout:
        failures.append(f"build/audit script missing OK summary:\n{proc.stdout.strip()}")
    dylib = build_dir / "libnullarc_native_sync.dylib"
    if not dylib.is_file():
        failures.append(f"built dylib missing at {dylib}")
        return
    audit_dylib(dylib, failures)
    for obj in ("nullarc_native_sync.o", "nullarc_native_sync_g2.o"):
        p = build_dir / obj
        if not p.is_file():
            failures.append(f"missing built object {obj}")
    if not (build_dir / "test_item334_native_sync_link").is_file():
        failures.append("link consumer binary missing")
    print("  real module build + link + nm/otool/strings audit: OK")


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)

    cc = shutil.which("clang") or shutil.which("cc") or os.environ.get("CC", "")
    if not cc:
        print("test_item334_native_sync: FAIL: no C compiler found", file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item334-native-sync-", dir=str(build_root)))
    try:
        c_out = compile_and_run_c(cc, tmp, failures)
        if not c_out:
            failures.append("C test suite did not produce output")
        run_build_audit(cc, tmp, failures)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        print(f"test_item334_native_sync: FAIL ({len(failures)} issue(s))", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print("test_item334_native_sync: PASS (offline injected events; not production/hardware claim)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
