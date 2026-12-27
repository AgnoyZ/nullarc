#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 331 native 3D runtime core: reproducible build, tests and dependency audit.

CPU-only and hermetic. Builds (single-threaded, temp dir):
  * the runtime core C object, strict warnings;
  * the core state-machine / concurrency / negative test with injected submit callbacks;
  * the Metal frontend adapter test linked with production stage 3A backend-ops + shape modules;
  * the 2N standalone adapter test linked with the real production pure-C
    nvmtl_native_device.c + nvmtl_native_cmdsched.c modules and the mock transport;
  * sanitizer builds (ASan + UBSan) of the same test binaries;
  * C11 / C++17 / Objective-C header smoke compilations.

Audits:
  * source token/include/license boundaries (no Vulkan/Turnip/RADV/metal2vulkan/LLVM/IOKit/dlopen/Rust);
  * nm exported/undefined symbol allowlists for our production objects;
  * otool -L of non-sanitized test binaries confined to /usr/lib system runtime;
  * real-module link evidence (production symbols resolved in the test binaries).

This suite verifies the runtime core boundary only; it does not prove a full
driver, GPU execution, Metal framework operation or hardware acceptance.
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
RUNTIME = ROOT / "src" / "native" / "runtime"
RUNTIME_FILES = (
    "nvmtl_n3d_runtime.h",
    "nvmtl_n3d_runtime.c",
    "nvmtl_n3d_metal_adapter.h",
    "nvmtl_n3d_metal_adapter.c",
    "nvmtl_n3d_standalone_adapter.h",
    "nvmtl_n3d_standalone_adapter.c",
)
TEST_FILES = (
    "tests/test_item331_native_runtime.c",
    "tests/test_item331_standalone_link.c",
    "tests/test_item331_metal_adapter.c",
    "tests/test_item331_native_runtime.py",
    "tests/run_item331_native_runtime.sh",
    "docs/item331-native-runtime-core.md",
)

FORBIDDEN_INCLUDE_RE = re.compile(
    r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE
)
FORBIDDEN_INCLUDES = (
    "vulkan", "llvm", "iokit", "metal/", "dlfcn.h", "spawn.h", "libkern",
    "radeon", "turnip", "nvk", "translate",
)
FORBIDDEN_CALL_RE = re.compile(
    r"\b(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|vfork|"
    r"LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"xlate_[A-Za-z0-9_]*|nvmtl_translate[A-Za-z0-9_]*|metal2vulkan)\s*\("
)
FORBIDDEN_TOKENS = (
    "metal2vulkan", "libLLVM", "libvulkan", "vulkan", "libnvmtl_translate",
    "RADV", "radv", "Turnip", "turnip", "radeon", "Radeon", "VkDevice",
    "VkInstance", "vkCreate", "dlopen", "dlsym", "IOKit",
)
RUNTIME_UNDEF_ALLOW = {
    "___stack_chk_fail", "___stack_chk_guard", "___bzero",
    "calloc", "free", "memcpy", "memset", "memmove", "strlen",
    "vsnprintf", "snprintf",
    "pthread_mutex_init", "pthread_mutex_lock", "pthread_mutex_unlock",
    "pthread_mutexattr_init", "pthread_mutexattr_destroy",
    "pthread_mutexattr_settype", "pthread_once",
}
METAL_UNDEF_ALLOW = {
    "___stack_chk_fail", "___stack_chk_guard", "___bzero",
    "calloc", "free", "memcpy", "memset", "snprintf",
    "nvmtl_n3d_cmdbuf_fail", "nvmtl_n3d_cmdbuf_record",
    "nvmtl_n3d_device_create", "nvmtl_n3d_device_destroy",
}
STANDALONE_UNDEF_ALLOW = {
    "___stack_chk_fail", "___stack_chk_guard", "___bzero",
    "calloc", "free", "memcpy", "memset", "snprintf",
    "nvmtl_n3d_device_create", "nvmtl_n3d_device_destroy",
    "nvmtl_n3d_device_latch_lost", "nvmtl_n3d_queue_complete",
    "nvmtl_native_cmdsched_submit", "nvmtl_native_cmdsched_poll_completions",
}
FORBIDDEN_UNDEF_RE = re.compile(
    r"^(?:_?)(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|LLVM[A-Za-z0-9_]*|"
    r"dlopen|dlsym|popen|system|posix_spawn[A-Za-z0-9_]*|xlate_[A-Za-z0-9_]*|"
    r"nvmtl_translate[A-Za-z0-9_]*|air_opt[A-Za-z0-9_]*|metal2vulkan[A-Za-z0-9_]*)$"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate",
    "translate", "radeon", "Radeon", "turnip", "Turnip", "metal2vulkan",
)

CC = "clang"
CXX = "clang++"
STRICT_FLAGS = [
    "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pedantic", "-pthread",
    f"-I{ROOT / 'src' / 'nmplugin'}", f"-I{RUNTIME}",
]
PROD_FLAGS = ["-std=c11", "-O2", f"-I{ROOT / 'src' / 'nmplugin'}"]


def run(cmd, *, env=None, timeout=600):
    proc = subprocess.run(
        [str(c) for c in cmd],
        cwd=str(ROOT),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )
    return proc


def strip_c_comments_and_strings(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", " ", text)
    text = re.sub(r'"(?:\\.|[^"\\])*"', '""', text)
    text = re.sub(r"'(?:\\.|[^'\\])*'", "''", text)
    return text


def audit_sources(failures: list[str]) -> None:
    for rel in TEST_FILES[:-1]:
        p = ROOT / rel
        if not p.exists():
            failures.append(f"missing expected file: {rel}")
    for name in RUNTIME_FILES:
        p = RUNTIME / name
        if not p.exists():
            failures.append(f"missing runtime file: {name}")
            continue
        raw = p.read_text(encoding="utf-8")
        if "SPDX-License-Identifier" not in raw:
            failures.append(f"{name}: missing SPDX header")
        for line in raw.splitlines():
            m = FORBIDDEN_INCLUDE_RE.match(line)
            if m:
                inc = m.group(1).lower()
                if any(bad in inc for bad in FORBIDDEN_INCLUDES):
                    failures.append(f"{name}: forbidden include {m.group(1)!r}")
        code = strip_c_comments_and_strings(raw)
        m = FORBIDDEN_CALL_RE.search(code)
        if m:
            failures.append(f"{name}: forbidden call token {m.group(0)!r}")
        for tok in FORBIDDEN_TOKENS:
            if tok in code:
                failures.append(f"{name}: forbidden token {tok!r}")
    # Explicit contract tokens in the unified C ABI header.
    hdr = (RUNTIME / "nvmtl_n3d_runtime.h").read_text(encoding="utf-8")
    for tok in (
        "typedef uint64_t nvmtl_n3d_queue_id_t;",
        "typedef uint64_t nvmtl_n3d_submit_seq_t;",
        "nvmtl_n3d_resource_handle_t",
        "nvmtl_n3d_plan_handle_t",
        "nvmtl_n3d_submit_ops_t",
        "nvmtl_n3d_plan_ops_t",
        "nvmtl_n3d_resource_ops_t",
        "nvmtl_n3d_notify_ops_t",
        "nvmtl_n3d_device_create(",
        "nvmtl_n3d_queue_create(",
        "nvmtl_n3d_cmdbuf_create(",
        "nvmtl_n3d_cmdbuf_commit(",
        "nvmtl_n3d_queue_complete(",
        "nvmtl_n3d_device_latch_lost(",
        "NVMTL_N3D_CMDBUF_STATE_COMMITTED",
        "NVMTL_N3D_ERR_STATE",
        "NVMTL_N3D_HANDLE_NONE",
    ):
        if tok not in hdr:
            failures.append(f"runtime header missing contract token {tok!r}")
    # The header type name is nvmtl_n3d_resource_handle_t; ensure generation check helper exists.
    if "nvmtl_n3d_resource_handle_make" not in hdr or "nvmtl_n3d_handle_is_valid" not in hdr:
        failures.append("runtime header missing generation handle helpers")
    # Check adapters exist and include expected production contracts.
    metal_h = (RUNTIME / "nvmtl_n3d_metal_adapter.h").read_text(encoding="utf-8")
    for tok in ("nvmtl_air_compute_capture.h", "nvmtl_air_render_capture.h", "nvmtl_g2_backend_ops.h"):
        if tok not in metal_h:
            failures.append(f"metal adapter missing production contract include {tok}")
    sa_h = (RUNTIME / "nvmtl_n3d_standalone_adapter.h").read_text(encoding="utf-8")
    for tok in ("nvmtl_native_device.h", "nvmtl_native_cmdsched.h", "nvmtl_native_cmdsched_submit"):
        if tok not in sa_h:
            failures.append(f"standalone adapter missing production contract token {tok}")
    # No Rust source files in the new tree.
    for p in sorted(RUNTIME.rglob("*")):
        if p.is_file() and p.suffix.lower() in (".rs", ".toml"):
            failures.append(f"unexpected Rust file: {p.relative_to(ROOT)}")


def check_undef(obj: pathlib.Path, allow: set[str], failures: list[str], label: str) -> None:
    proc = run(["nm", "-u", obj])
    if proc.returncode != 0:
        failures.append(f"nm -u failed for {label}: {proc.stdout.strip()}")
        return
    syms = []
    for line in proc.stdout.splitlines():
        parts = line.split()
        if parts:
            syms.append(parts[-1])
    for sym in syms:
        norm = sym[1:] if sym.startswith("_") else sym
        # Mach-O C symbols carry one leading underscore.
        if sym.startswith("__"):
            norm = sym[2:]
        if norm not in allow and sym not in allow:
            failures.append(f"{label}: unexpected undefined symbol {sym}")
        if FORBIDDEN_UNDEF_RE.match(sym) or FORBIDDEN_UNDEF_RE.match(norm):
            failures.append(f"{label}: forbidden undefined symbol {sym}")
    if not syms:
        failures.append(f"{label}: empty undefined symbol table")


def check_exports(obj: pathlib.Path, prefix: str, failures: list[str], label: str) -> None:
    proc = run(["nm", "-g", obj])
    if proc.returncode != 0:
        failures.append(f"nm -g failed for {label}")
        return
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] in ("T", "D", "S", "B", "C"):
            sym = parts[-1]
            if not sym.startswith(prefix):
                failures.append(f"{label}: unexpected exported symbol {sym}")
        elif len(parts) == 2 and parts[0] in ("T", "D", "S", "B", "C"):
            sym = parts[1]
            if not sym.startswith(prefix):
                failures.append(f"{label}: unexpected exported symbol {sym}")


def check_otool(binary: pathlib.Path, failures: list[str], label: str, *, allow_sanitizer: bool = False) -> None:
    proc = run(["otool", "-L", binary])
    if proc.returncode != 0:
        failures.append(f"otool -L failed for {label}")
        return
    for line in proc.stdout.splitlines()[1:]:
        dep = line.strip().split(" ")[0]
        if not dep:
            continue
        low = dep.lower()
        if any(bad.lower() in low for bad in FORBIDDEN_DEP_SUBSTRINGS):
            failures.append(f"{label}: forbidden dependency {dep}")
        if dep.startswith("/usr/lib/") or dep.startswith("/System/Library/"):
            continue
        if allow_sanitizer and "libclang_rt." in dep:
            continue
        failures.append(f"{label}: non-system dependency {dep}")


def check_defined_symbol(binary: pathlib.Path, symbol: str, failures: list[str], label: str) -> None:
    proc = run(["nm", "-g", binary])
    found = False
    for line in proc.stdout.splitlines():
        if symbol in line:
            found = True
            break
    if not found:
        failures.append(f"{label}: expected linked production symbol {symbol} missing")


def compile_and_run(tmp: pathlib.Path, name: str, sources: list[pathlib.Path],
                    extra_flags: list[str] | None = None, *, env=None) -> tuple[int, str]:
    exe = tmp / name
    cmd = [CC] + STRICT_FLAGS + (extra_flags or []) + [str(s) for s in sources] + ["-o", str(exe)]
    proc = run(cmd)
    if proc.returncode != 0:
        print(proc.stdout)
        return proc.returncode, proc.stdout
    rproc = run([exe], env=env)
    return rproc.returncode, rproc.stdout


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)

    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item331-native-runtime-"))
    try:
        core_obj = tmp / "nvmtl_n3d_runtime.o"
        metal_obj = tmp / "nvmtl_n3d_metal_adapter.o"
        sa_obj = tmp / "nvmtl_n3d_standalone_adapter.o"
        prod_objs = {}
        for name, src in (
            ("native_device", ROOT / "src/nmplugin/nvmtl_native_device.c"),
            ("native_cmdsched", ROOT / "src/nmplugin/nvmtl_native_cmdsched.c"),
            ("g2_backend_ops", ROOT / "src/nmplugin/nvmtl_g2_backend_ops.c"),
            ("g2_pipeline_shape", ROOT / "src/nmplugin/nvmtl_g2_pipeline_shape.c"),
        ):
            obj = tmp / f"{name}.o"
            proc = run([CC] + PROD_FLAGS + ["-c", str(src), "-o", str(obj)])
            if proc.returncode != 0:
                failures.append(f"production object compile failed ({name}): {proc.stdout.strip()}")
            prod_objs[name] = obj

        for obj, src in (
            (core_obj, RUNTIME / "nvmtl_n3d_runtime.c"),
            (metal_obj, RUNTIME / "nvmtl_n3d_metal_adapter.c"),
            (sa_obj, RUNTIME / "nvmtl_n3d_standalone_adapter.c"),
        ):
            proc = run([CC] + STRICT_FLAGS + ["-c", str(src), "-o", str(obj)])
            if proc.returncode != 0:
                failures.append(f"object compile failed ({src.name}): {proc.stdout.strip()}")

        if core_obj.exists():
            check_exports(core_obj, "_nvmtl_n3d_", failures, "runtime core exports")
            check_undef(core_obj, RUNTIME_UNDEF_ALLOW, failures, "runtime core")
        if metal_obj.exists():
            check_exports(metal_obj, "_nvmtl_n3d_", failures, "metal adapter exports")
            check_undef(metal_obj, METAL_UNDEF_ALLOW, failures, "metal adapter")
        if sa_obj.exists():
            check_exports(sa_obj, "_nvmtl_n3d_", failures, "standalone adapter exports")
            check_undef(sa_obj, STANDALONE_UNDEF_ALLOW, failures, "standalone adapter")

        # Header C11 / C++17 / Objective-C compile smoke (no frameworks, ABI check only).
        smoke = tmp / "item331_header_smoke.c"
        smoke.write_text(
            "#include \"nvmtl_n3d_runtime.h\"\n"
            "#include \"nvmtl_n3d_metal_adapter.h\"\n"
            "#include \"nvmtl_n3d_standalone_adapter.h\"\n"
            "int item331_smoke_c(const nvmtl_n3d_device_config_t *cfg) {\n"
            "    nvmtl_n3d_device_handle_t dev = 0;\n"
            "    return (int)nvmtl_n3d_device_create(cfg, &dev, 0, 0) + (int)dev;\n"
            "}\n",
            encoding="utf-8",
        )
        for label, cmd in (
            ("C11 header smoke", [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic",
                                 f"-I{ROOT / 'src' / 'nmplugin'}", f"-I{RUNTIME}", "-fsyntax-only", smoke]),
            ("C++17 header smoke", [CXX, "-x", "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                                    f"-I{ROOT / 'src' / 'nmplugin'}", f"-I{RUNTIME}", "-fsyntax-only", smoke]),
            ("Objective-C header smoke", [CC, "-x", "objective-c", "-std=c11", "-Wall", "-Wextra",
                                          "-Werror", "-pedantic", f"-I{ROOT / 'src' / 'nmplugin'}",
                                          f"-I{RUNTIME}", "-fsyntax-only", smoke]),
        ):
            proc = run(cmd)
            if proc.returncode != 0:
                failures.append(f"{label} failed: {proc.stdout.strip()}")

        core_src = [ROOT / "tests/test_item331_native_runtime.c", RUNTIME / "nvmtl_n3d_runtime.c"]
        standalone_src = [
            ROOT / "tests/test_item331_standalone_link.c",
            RUNTIME / "nvmtl_n3d_runtime.c",
            RUNTIME / "nvmtl_n3d_standalone_adapter.c",
            ROOT / "src/nmplugin/nvmtl_native_device.c",
            ROOT / "src/nmplugin/nvmtl_native_cmdsched.c",
        ]
        metal_src = [
            ROOT / "tests/test_item331_metal_adapter.c",
            RUNTIME / "nvmtl_n3d_runtime.c",
            RUNTIME / "nvmtl_n3d_metal_adapter.c",
            ROOT / "src/nmplugin/nvmtl_g2_backend_ops.c",
            ROOT / "src/nmplugin/nvmtl_g2_pipeline_shape.c",
        ]
        expected = {
            "core": ("Item331 native runtime core:", "0 failures"),
            "standalone": ("Item331 standalone production link:", "0 failures"),
            "metal": ("Item331 metal adapter:", "0 failures"),
        }
        binaries = {}
        for key, srcs in (("core", core_src), ("standalone", standalone_src), ("metal", metal_src)):
            rc, out = compile_and_run(tmp, f"item331_{key}", srcs)
            print(out, end="")
            if rc != 0:
                failures.append(f"{key} test failed (exit {rc})")
            elif expected[key][0] not in out or expected[key][1] not in out:
                failures.append(f"{key} test summary missing or failing: {out.strip()}")
            exe = tmp / f"item331_{key}"
            if exe.exists():
                binaries[key] = exe

        # Real-module link evidence: production modules are resolved in the linked binaries.
        if "standalone" in binaries:
            for sym in (
                "nvmtl_native_cmdsched_submit",
                "nvmtl_native_cmdsched_poll_completions",
                "nvmtl_native_device_create",
                "nvmtl_native_device_quarantine",
            ):
                check_defined_symbol(binaries["standalone"], sym, failures, "standalone link")
            check_otool(binaries["standalone"], failures, "standalone non-sanitized binary")
        if "metal" in binaries:
            for sym in ("nvmtl_g2_backend_status_name",):
                check_defined_symbol(binaries["metal"], sym, failures, "metal link")
            check_otool(binaries["metal"], failures, "metal non-sanitized binary")
        if "core" in binaries:
            check_otool(binaries["core"], failures, "core non-sanitized binary")

        # Sanitizer builds + runs (ASan + UBSan).
        san_flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pedantic", "-pthread",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     f"-I{ROOT / 'src' / 'nmplugin'}", f"-I{RUNTIME}"]
        san_env = dict(os.environ)
        san_env.setdefault("ASAN_OPTIONS", "detect_leaks=0:abort_on_error=1")
        san_env.setdefault("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1")
        for key, srcs in (("core", core_src), ("standalone", standalone_src), ("metal", metal_src)):
            exe = tmp / f"item331_{key}_san"
            proc = run([CC] + san_flags + [str(s) for s in srcs] + ["-o", str(exe)])
            if proc.returncode != 0:
                failures.append(f"sanitizer build failed ({key}): {proc.stdout.strip()}")
                continue
            rproc = run([exe], env=san_env)
            print(f"[sanitizer {key}] {rproc.stdout.strip()}")
            if rproc.returncode != 0:
                failures.append(f"sanitizer run failed ({key}, exit {rproc.returncode})")
            elif expected[key][0] not in rproc.stdout or expected[key][1] not in rproc.stdout:
                failures.append(f"sanitizer {key} summary invalid")
            check_otool(exe, failures, f"{key} sanitizer binary", allow_sanitizer=True)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # Ensure the expected new-file list only contains item331-prefixed additions outside src/native/runtime.
    for rel in TEST_FILES:
        if not (ROOT / rel).exists():
            failures.append(f"missing item331 file: {rel}")

    if failures:
        print("\nItem331 native runtime audit: FAIL")
        for f in failures:
            print(f"  - {f}")
        return 1
    print("Item331 native runtime audit: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
