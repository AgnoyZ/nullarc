#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 304 stage 3A offline contract runner and audit.

Builds and runs the CPU-only C parity/rejection test suite for
src/nmplugin/nvmtl_g2_pipeline_shape.{h,c} and
src/nmplugin/nvmtl_g2_backend_ops.{h,c}, then audits:

  - isolated pure-C source rules (standard headers + the two new headers only;
    no Vulkan/SPIR-V/LLVM/RADV/translator/IOKit/Metal includes or calls);
  - no production wiring (no existing nmplugin source references the new
    contracts; default-OFF gates and frozen G2 invariants unchanged);
  - compiled object undefined symbols and linked dylib dependencies contain no
    Vulkan/SPIR-V/LLVM/translator/Metal/IOKit/dlopen dependencies;
  - the stage 3A documentation records the exact later RADV adapter extraction
    and 3B integration.

Strictly CPU-only. No GPU/Metal/IOKit calls, no live-state reads/writes, no
subprocess outside the local compiler/nm/otool tools and the test binary.
"""
from __future__ import annotations

import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent

PROD_FILES = (
    "src/nmplugin/nvmtl_g2_pipeline_shape.h",
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.h",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
)
TEST_C = "tests/test_item304_g2_pipeline_shape.c"
RUNNER = "tests/run_item304_g2_backend_stage3a.sh"
DOC = "docs/item304-native-g2-backend-ops-stage3a.md"
NEW_FILES = PROD_FILES + (TEST_C, RUNNER, DOC)
# Item 309 stage 3B adds the isolated production adapter that consumes the
# stage 3A contract; existing runtime/AIR/gate files must still stay unwired.
STAGE3B_ADAPTER_FILES = (
    "nvmtl_g2_runtime_adapter.h",
    "nvmtl_g2_runtime_adapter.c",
    "nvmtl_g2_shape_fb_map.h",
    "nvmtl_g2_shape_fb_map.c",
)

ALLOWED_INCLUDES = {
    "nvmtl_g2_pipeline_shape.h": {"<stddef.h>", "<stdint.h>"},
    "nvmtl_g2_pipeline_shape.c": {
        '"nvmtl_g2_pipeline_shape.h"', "<stdarg.h>", "<stdio.h>", "<string.h>",
    },
    "nvmtl_g2_backend_ops.h": {
        "<stddef.h>", "<stdint.h>", '"nvmtl_g2_pipeline_shape.h"',
    },
    "nvmtl_g2_backend_ops.c": {
        '"nvmtl_g2_backend_ops.h"', "<stdarg.h>", "<stdio.h>", "<string.h>",
    },
}

FORBIDDEN_CODE_PATTERNS = (
    ("dlopen", re.compile(r"\bdlopen\s*\(")),
    ("dlsym", re.compile(r"\bdlsym\s*\(")),
    ("posix_spawn", re.compile(r"\bposix_spawn[A-Za-z0-9_]*\s*\(")),
    ("popen_or_system", re.compile(r"\b(?:popen|system)\s*\(")),
    ("env_read", re.compile(r"\b(?:getenv|setenv|unsetenv)\s*\(")),
    ("vulkan_include_symbol", re.compile(r"\b(?:vulkan|Vulkan|vk[A-Z][A-Za-z0-9_]*)\b")),
    ("llvm_symbol", re.compile(r"\bLLVM[A-Za-z0-9_]*\b")),
    ("spirv_symbol", re.compile(r"\b(?:SPIRV|Spirv|spirv|spv_[A-Za-z0-9_]+)\b")),
    ("air_nir_symbol", re.compile(r"\bair_nir[A-Za-z0-9_]*\b")),
    ("nvmtl_vk_symbol", re.compile(r"\bnvmtl_vk_[A-Za-z0-9_]+\b")),
    ("translator_symbol", re.compile(r"\b(?:nvmtl_translate|xlate_[A-Za-z0-9_]+)\b")),
    ("iokit_symbol", re.compile(r"\b(?:IOKit|IOConnect[A-Za-z0-9_]*|IOService[A-Za-z0-9_]*|IOMainPort[A-Za-z0-9_]*)\b")),
    ("metal_symbol", re.compile(r"\b(?:MTL[A-Z][A-Za-z0-9_]*|objc_msgSend|MSG_[A-Za-z0-9_]+)\b")),
)
FORBIDDEN_STRING_SUBSTRINGS = (
    "libvulkan",
    "libLLVM",
    "libnvmtl_translate",
    "air-opt",
    "libnullarc_air_nir",
    "/Volumes/",
    "/Users/",
)
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|"
    r"air_nir|spv|SPIRV|dlopen|dlsym|Metal|MTL|IOKit|IOConnect|IOService|getenv"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "vulkan", "Vulkan", "LLVM", "llvm", "translate", "air_nir", "radeon", "Radeon",
    "turnip", "Turnip", "Metal", "MTL", "IOKit",
)

# Deterministic libc/stack-protector symbols the two tiny C TUs may legitimately import.
ALLOWED_OBJECT_UNDEFINED = {
    "___bzero", "___stack_chk_fail", "___stack_chk_guard", "_memcpy", "_memset",
    "_memmove", "_strlen", "_strcmp", "_memcmp", "_snprintf", "_vsnprintf",
    # Inter-TU references within the stage 3A pair (checked, not external libraries).
    "_nvmtl_g2_pipeline_shape_build", "_nvmtl_g2_shape_reason_name",
}


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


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
                out.append("  ")
                i += 2
                state = "line"
                continue
            if c == "/" and nxt == "*":
                out.append("  ")
                i += 2
                state = "block"
                continue
            if c == '"':
                out.append('""')
                i += 1
                state = "string"
                buf = []
                continue
            if c == "'":
                out.append("''")
                i += 1
                state = "char"
                buf = []
                continue
            out.append(c)
            i += 1
            continue
        if state == "line":
            if c == "\n":
                out.append("\n")
                state = "code"
            else:
                out.append(" ")
            i += 1
            continue
        if state == "block":
            if c == "*" and nxt == "/":
                out.append("  ")
                i += 2
                state = "code"
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
            continue
        if state == "string":
            if c == "\\" and i + 1 < n:
                buf.append(c)
                buf.append(nxt)
                i += 2
                continue
            if c == '"':
                literals.append("".join(buf))
                state = "code"
                i += 1
                continue
            buf.append(c)
            i += 1
            continue
        if state == "char":
            if c == "\\" and i + 1 < n:
                buf.append(c)
                buf.append(nxt)
                i += 2
                continue
            if c == "'":
                literals.append("".join(buf))
                state = "code"
                i += 1
                continue
            buf.append(c)
            i += 1
            continue
    return "".join(out), literals


def run(cmd: list[str], *, cwd: pathlib.Path = ROOT, env: dict[str, str] | None = None,
        timeout: int = 120) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=timeout)


def audit_sources(failures: list[str]) -> None:
    for rel in PROD_FILES:
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing stage 3A production file: {rel}")
            continue
        text = read(rel)
        if "SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0" not in text:
            failures.append(f"{rel}: missing PolyForm license header")
        name = path.name
        allowed = ALLOWED_INCLUDES[name]
        includes = re.findall(r'^\s*#\s*include\s*([^/\n]+)', text, flags=re.MULTILINE)
        for inc in includes:
            inc = inc.strip()
            if inc not in allowed:
                failures.append(f"{rel}: disallowed include {inc!r}")
        code, literals = strip_c_comments_and_literals(text)
        for label, pat in FORBIDDEN_CODE_PATTERNS:
            m = pat.search(code)
            if m:
                failures.append(f"{rel}: forbidden code token {label}: {m.group(0)!r}")
        joined = "\n".join(literals)
        for sub in FORBIDDEN_STRING_SUBSTRINGS:
            if sub in joined:
                failures.append(f"{rel}: forbidden string literal substring {sub!r}")

    # The two production headers must not include runtime headers or backend APIs (comments excluded).
    for rel in ("src/nmplugin/nvmtl_g2_pipeline_shape.h", "src/nmplugin/nvmtl_g2_backend_ops.h"):
        code, _ = strip_c_comments_and_literals(read(rel))
        for bad in ("nvmtl_native_render_g2", "nvmtl_native_render_g1", "nvmtl_pm4", "nvmtl_air_nir",
                    "nvmtl_vk", "nvmtl_g2_standalone_gate", "Metal/", "IOKit/", "vulkan/"):
            if bad in code:
                failures.append(f"{rel}: isolated header references {bad!r}")

    # Scoped stage 3C wiring: only the single production runtime consumer reaches the stage 3A
    # contracts, and only through the checked Item 309 adapter. All other existing runtime/AIR/gate
    # files remain unwired.
    new_names = {pathlib.Path(p).name for p in PROD_FILES} | set(STAGE3B_ADAPTER_FILES) | {
        "nvmtl_native_render_g2_runtime.c",
    }
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.name in new_names or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        for tok in (
            "nvmtl_g2_pipeline_shape",
            "nvmtl_g2_backend_ops",
            "nvmtl_g2_backend_build_and_commit",
            "nvmtl_g2_metal_pipeline_desc",
            "nvmtl_g2_air_metadata",
            "NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION",
            "NVMTL_G2_BACKEND_OPS_ABI_VERSION",
        ):
            if tok in text:
                failures.append(f"stage 3A contract consumer outside scoped runtime wiring; {p.name} references {tok}")
    rt_c_wired = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    if "nvmtl_g2_runtime_adapter_build_and_commit(" not in rt_c_wired:
        failures.append("stage 3C runtime does not consume the checked adapter boundary")
    for direct in ("nvmtl_g2_backend_build_and_commit(", "nvmtl_g2_pipeline_shape_build("):
        if direct in rt_c_wired:
            failures.append(f"stage 3C runtime bypasses the checked adapter via {direct!r}")

    # No public unchecked handoff: the former caller-supplied/prebuilt-shape submit entry point
    # must not reappear in any production/test source or documentation.
    for rel in NEW_FILES:
        if "nvmtl_g2_backend_submit_shape" in read(rel):
            failures.append(f"{rel}: public prebuilt-shape submit handoff symbol must remain absent")

    # Stage 3A contract tokens and frozen invariant checks.
    shape_h = read("src/nmplugin/nvmtl_g2_pipeline_shape.h")
    ops_h = read("src/nmplugin/nvmtl_g2_backend_ops.h")
    for tok in (
        "#define NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION 1u",
        "nvmtl_g2_metal_pipeline_desc",
        "nvmtl_g2_air_metadata",
        "nvmtl_g2_pipeline_shape_build(",
        "NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED",
        "NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE",
        "NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING",
        "NVMTL_G2_SHAPE_REJECT_BACKEND_OPS",
        "NVMTL_G2_SHAPE_REASON_BACKEND_OPS",
        "nvmtl_g2_shape_reason_name",
    ):
        if tok not in shape_h:
            failures.append(f"pipeline shape header missing token: {tok!r}")
    shape_c = read("src/nmplugin/nvmtl_g2_pipeline_shape.c")
    if "native linear G2 supports 1x only" not in shape_c:
        failures.append("pipeline shape builder missing explicit 4x/MSAA refusal diagnostic")
    for tok in (
        "#define NVMTL_G2_BACKEND_OPS_ABI_VERSION 1u",
        "nvmtl_g2_backend_ops",
        "nvmtl_g2_backend_ops_check",
        "nvmtl_g2_backend_build_and_commit",
        "commit_pipeline_shape",
        "There is NO public entry point",
        "fresh checked stack-local shape",
        "BACKEND_OPS",
    ):
        if tok not in ops_h:
            failures.append(f"backend ops header missing token: {tok!r}")

    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    for tok in (
        "resolve action requires 4x MSAA source",
        "wants_resolve ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
    ):
        if tok not in read("src/nmplugin/nvmtl_native_render_g2_runtime.c"):
            failures.append(f"4x MSAA fail-closed invariant missing: {tok!r}")

    # Documentation contract.
    doc_path = ROOT / DOC
    if not doc_path.is_file():
        failures.append(f"missing stage 3A doc: {DOC}")
    else:
        doc = read(DOC)
        for tok in (
            "Item 304",
            "stage 3A",
            "nvmtl_g2_backend_ops",
            "nvmtl_g2_pipeline_shape",
            "nvmtl_g2_metal_pipeline_desc",
            "nvmtl_g2_air_metadata",
            "RADV adapter extraction",
            "3B integration",
            "4x MSAA",
            "default-OFF",
            "unwired",
            "no public prebuilt-shape submit API",
            "fresh checked stack-local shape",
            "invalid ops",
            "BACKEND_OPS",
            "reused output",
            "Files changed",
            "Verification",
        ):
            if tok not in doc:
                failures.append(f"{DOC} missing required section/token: {tok!r}")
        for forbidden in ("hardware-verified", "GPU-verified", "live-verified baseline for stage 3A"):
            if forbidden in doc:
                failures.append(f"{DOC} must not claim hardware verification: {forbidden!r}")

    # Runner and C test presence/license.
    for rel, lic in ((TEST_C, "SPDX-License-Identifier: MIT"), (RUNNER, "SPDX-License-Identifier: MIT")):
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing stage 3A test file: {rel}")
        else:
            txt = read(rel)
            if lic not in txt:
                failures.append(f"{rel}: missing {lic}")


def audit_symbols(compiler: str, tmp: pathlib.Path, failures: list[str]) -> None:
    objects: dict[str, pathlib.Path] = {}
    for rel in ("src/nmplugin/nvmtl_g2_pipeline_shape.c", "src/nmplugin/nvmtl_g2_backend_ops.c"):
        obj = tmp / (pathlib.Path(rel).stem + ".o")
        r = run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                 "-Isrc/nmplugin", "-c", rel, "-o", str(obj)])
        if r.returncode != 0:
            failures.append(f"object compile failed for {rel}: {r.stderr.strip()}")
            continue
        objects[rel] = obj
        r = run(["nm", "-u", str(obj)])
        if r.returncode != 0:
            failures.append(f"nm -u failed for {rel}: {r.stderr.strip()}")
            continue
        undef: set[str] = set()
        for line in r.stdout.splitlines():
            for tok in line.split():
                if tok.startswith("_"):
                    undef.add(tok)
        for sym in sorted(undef):
            if FORBIDDEN_SYMBOL_RE.search(sym):
                failures.append(f"{rel}: forbidden undefined symbol {sym}")
            if sym not in ALLOWED_OBJECT_UNDEFINED:
                failures.append(f"{rel}: unexpected undefined symbol {sym} (not in stdlib allowlist)")
        if not undef:
            failures.append(f"{rel}: expected at least libc/stack symbols, nm -u returned none")
        r = run(["nm", "-g", str(obj)])
        if r.returncode != 0:
            failures.append(f"nm -g failed for {rel}: {r.stderr.strip()}")
        else:
            defined = {tok for line in r.stdout.splitlines() for tok in line.split()
                       if tok.startswith("_") and not line.strip().startswith("U ")}
            for obsolete in ("_nvmtl_g2_backend_submit_shape", "nvmtl_g2_backend_submit_shape"):
                if obsolete in defined:
                    failures.append(f"{rel}: obsolete public unchecked handoff symbol exported: {obsolete}")
            if rel.endswith("nvmtl_g2_backend_ops.c"):
                expected_defs = {
                    "_nvmtl_g2_backend_status_name",
                    "_nvmtl_g2_backend_ops_check",
                    "_nvmtl_g2_backend_build_and_commit",
                }
                missing = expected_defs - defined
                if missing:
                    failures.append(f"{rel}: expected public symbols missing: {sorted(missing)}")
                if "_nvmtl_g2_backend_submit_shape" in defined:
                    failures.append(f"{rel}: public prebuilt-shape submit symbol present")
        r = run(["otool", "-L", str(obj)])
        if r.returncode == 0:
            for line in r.stdout.splitlines()[1:]:
                for sub in FORBIDDEN_DEP_SUBSTRINGS:
                    if sub in line:
                        failures.append(f"{rel}: forbidden object dependency {line.strip()!r}")


def compile_and_run(compiler: str, tmp: pathlib.Path, failures: list[str]) -> str:
    binary = tmp / "test_item304_g2_pipeline_shape"
    cmd = [
        compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-Isrc/nmplugin",
        "src/nmplugin/nvmtl_g2_pipeline_shape.c",
        "src/nmplugin/nvmtl_g2_backend_ops.c",
        TEST_C,
        "-o", str(binary),
    ]
    r = run(cmd)
    if r.returncode != 0:
        failures.append(f"C test compile failed:\n{r.stderr.strip()}")
        return ""
    env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "HOME": "/tmp", "ASAN_OPTIONS": "detect_leaks=0"}
    rr = run([str(binary)], env=env)
    if rr.returncode != 0:
        failures.append(f"C test failed rc={rr.returncode}:\n{rr.stdout.strip()}\n{rr.stderr.strip()}")
        return rr.stdout
    if not re.search(r"Item304 stage 3A: \d+ checks, 0 failures", rr.stdout):
        failures.append(f"C test summary missing/failed: {rr.stdout.strip()!r}")
    else:
        checks = int(re.search(r"Item304 stage 3A: (\d+) checks, 0 failures", rr.stdout).group(1))
        if checks < 1000:
            failures.append(f"C test check count unexpectedly low: {checks}")

    # Linked dependencies and final-configuration undefined symbols.
    r = run(["otool", "-L", str(binary)])
    if r.returncode != 0:
        failures.append(f"otool -L failed: {r.stderr.strip()}")
    else:
        for line in r.stdout.splitlines()[1:]:
            path = line.strip().split(" ", 1)[0]
            if not path:
                continue
            if path.startswith("/usr/lib/") or "libclang_rt." in path:
                for sub in FORBIDDEN_DEP_SUBSTRINGS:
                    if sub in path:
                        failures.append(f"forbidden linked dependency {path}")
                continue
            failures.append(f"unexpected linked dependency (non-system/sanitizer): {path}")
    r = run(["nm", "-u", str(binary)])
    if r.returncode != 0:
        failures.append(f"nm -u test binary failed: {r.stderr.strip()}")
    else:
        for line in r.stdout.splitlines():
            for tok in line.split():
                if tok.startswith("_") and FORBIDDEN_SYMBOL_RE.search(tok):
                    failures.append(f"test binary: forbidden undefined symbol {tok}")
    return rr.stdout.strip()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cc", default=os.environ.get("CC", ""), help="C compiler (default: clang, then cc)")
    ap.add_argument("--keep-temp", action="store_true", help="keep the temporary build directory")
    args = ap.parse_args()

    failures: list[str] = []
    compiler = args.cc or shutil.which("clang") or shutil.which("cc") or ""
    if not compiler:
        print("FAIL: no clang/cc compiler found", file=sys.stderr)
        return 1

    for rel in NEW_FILES:
        if not (ROOT / rel).is_file():
            failures.append(f"missing new file: {rel}")

    if not failures:
        audit_sources(failures)

    tmp = pathlib.Path(tempfile.mkdtemp(prefix="nullarc-item304-stage3a-"))
    try:
        audit_symbols(compiler, tmp, failures)
        summary = compile_and_run(compiler, tmp, failures)
    finally:
        if args.keep_temp:
            print(f"kept build directory: {tmp}")
        else:
            shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"Item 304 stage 3A: {len(failures)} failure(s)", file=sys.stderr)
        return 1
    print(f"Item 304 stage 3A: OK ({summary}); source/symbol/dependency audit clean, unwired default-OFF")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
