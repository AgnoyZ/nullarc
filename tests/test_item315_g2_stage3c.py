#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 315 stage 3C offline CPU-only production runtime wiring suite.

Builds and runs tests/test_item315_g2_stage3c_runtime.c under ASan/UBSan and audits:
  - the production G2 runtime consumes the checked stage 3A/3B contracts only through
    nvmtl_g2_runtime_adapter_build_and_commit() per draw, consumes fresh committed shape values
    in pass/draw construction, and maps shape rejections through nvmtl_g2_shape_reject_to_fb()
    with explicit actual legacy context;
  - emitter/classifier reject masks stay in their own domain (no legacy mapper call on shape masks);
  - plugin build (build.sh) and Makefile test recipes link the four new pure-C TUs;
  - pure shape/adapter/mapper objects import only libc/stack and checked backend symbols, and
    the test binary links only system/sanitizer runtimes;
  - scoped dependency audits name the runtime consumer explicitly instead of a broad bypass.

Strictly CPU-only: no GPU, Metal, IOKit, Vulkan, LLVM, RADV, translator or live-state calls.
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
TEST_C = "tests/test_item315_g2_stage3c_runtime.c"
RUNTIME_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
PURE_UNITS = (
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
    "src/nmplugin/nvmtl_g2_runtime_adapter.c",
    "src/nmplugin/nvmtl_g2_shape_fb_map.c",
)
RUNTIME_SOURCES = (
    RUNTIME_C,
    *PURE_UNITS,
    "src/nmplugin/nvmtl_native_render_g2.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render_ext.c",
    "src/nmplugin/nvmtl_native_render_g1_runtime.c",
    "src/nmplugin/nvmtl_native_iosurface_vmidb.c",
    "src/nmplugin/nvmtl_native_render_g1_plan.c",
    "src/nmplugin/nvmtl_native_render_g1_exec.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_async.c",
    "src/nmplugin/nvmtl_native_runtime.c",
)
FORBIDDEN_PURE_PATTERNS = (
    ("dlopen", re.compile(r"\bdlopen\s*\(")),
    ("dlsym", re.compile(r"\bdlsym\s*\(")),
    ("getenv", re.compile(r"\b(?:getenv|setenv|unsetenv)\s*\(")),
    ("vulkan", re.compile(r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\(")),
    ("llvm", re.compile(r"\bLLVM[A-Za-z0-9_]*\s*\(")),
    ("air_nir", re.compile(r"\b(?:nvmtl_|nullarc_)?air_nir[A-Za-z0-9_]*\s*\(")),
    ("metal", re.compile(r"\b(?:objc_msgSend|MTL[A-Z][A-Za-z0-9_]*)\b")),
    ("iokit", re.compile(r"\b(?:IOConnect|IOService|IOMainPort)[A-Za-z0-9_]*\s*\(")),
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "vulkan", "Vulkan", "LLVM", "llvm", "translate", "air_nir", "radeon", "Radeon",
    "turnip", "Turnip", "Metal", "MTL", "IOKit",
)
PURE_ALLOWED_UNDEFINED = {
    "___bzero", "___stack_chk_fail", "___stack_chk_guard", "_memcpy", "_memset",
    "_memmove", "_strlen", "_strcmp", "_memcmp", "_snprintf", "_vsnprintf",
    "_nvmtl_g2_backend_build_and_commit",
    "_nvmtl_g2_shape_reject_to_fb", "_nvmtl_g2_shape_fb_map_status_name",
}


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    out: list[str] = []
    i, n = 0, len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                out.append("  "); i += 2; state = "line"; continue
            if c == "/" and nxt == "*":
                out.append("  "); i += 2; state = "block"; continue
            out.append(c)
            if c == '"': state = "string"
            elif c == "'": state = "char"
            i += 1; continue
        if state == "line":
            out.append("\n" if c == "\n" else " ")
            if c == "\n": state = "code"
            i += 1; continue
        if state == "block":
            if c == "*" and nxt == "/":
                out.append("  "); i += 2; state = "code"
            else:
                out.append("\n" if c == "\n" else " "); i += 1
            continue
        out.append(c if c != "\\" else " ")
        if c == "\\" and i + 1 < n:
            out.append(" "); i += 2; continue
        if (state == "string" and c == '"') or (state == "char" and c == "'"):
            state = "code"
        i += 1
    return "".join(out)


def run(cmd: list[str], *, env: dict[str, str] | None = None, timeout: int = 240) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, text=True, timeout=timeout)


def audit_sources(failures: list[str]) -> None:
    rt = read(RUNTIME_C)
    rt_code = strip_c_comments(rt)
    for tok in (
        '#include "nvmtl_g2_runtime_adapter.h"',
        '#include "nvmtl_g2_shape_fb_map.h"',
        "nvmtl_g2_committed_shape_init(",
        "g2_rt_commit_shape_for_draw(",
        "nvmtl_g2_runtime_adapter_build_and_commit(",
        "nvmtl_g2_shape_reject_to_fb(",
        "g2_rt_fill_shape_fb_context(",
        "NVMTL_G2_SHAPE_FB_CTX_REQUIRED",
        "g2_rt_committed_shape_usable(",
        "g2_rt_shape_depth_state(",
        "g2_rt_shape_raster_state(",
        "g2_rt_shape_blend_state(",
        "g2_rt_emitter_reject_bits_to_fb(",
        "free(committed_shapes);",
    ):
        if tok not in rt_code:
            failures.append(f"runtime stage 3C wiring missing token: {tok!r}")
    for tok in ("nvmtl_g2_pipeline_shape_build(", "nvmtl_g2_backend_build_and_commit(",
                "nvmtl_g2_backend_ops_init_store(", "g2_rt_reject_bits_to_fb("):
        if tok in rt_code:
            failures.append(f"runtime must not bypass/scramble checked boundaries via {tok!r}")
    if rt_code.count("free(committed_shapes);") < 2:
        failures.append("committed shape array must be freed on both success and fail paths")
    # Source proof that the actual draw construction after the fresh commit consumes committed shape fields
    # instead of the legacy raw pipeline/fixed-state mapping duplicates.
    draw_start = rt.find("/* Per-draw dynamic state. Shape-covered")
    draw_end = rt.find("/* ---- Register compiled ISA", draw_start)
    if draw_start < 0 or draw_end < 0:
        failures.append("runtime shape-driven draw construction block not found")
    else:
        draw_code = strip_c_comments(rt[draw_start:draw_end])
        for tok in ("g2_rt_shape_raster_state(shape,", "g2_rt_shape_depth_state(&shape->depth,",
                    "g2_rt_shape_blend_state(sc,", "shape->vs.buffer_binding[b]",
                    "shape->ps.buffer_binding[b]", "shape->vertex_attrs[a]",
                    "shape->vertex_layouts[l]", "shape->vs.rsrc1", "shape->ps.rsrc1"):
            if tok not in draw_code:
                failures.append(f"draw construction does not consume committed shape token: {tok!r}")
        for forbidden in ("g2_rt_map_blend(pdi", "g2_rt_map_blend_state(pdi", "pdi->color_write_mask",
                          "g2_rt_convert_ds(&cap->draw_fixed[i]", "g2_rt_cull_from_raw(cap->draw_fixed[i]",
                          "vsc->rsrc1", "vsc->wave_size", "psc->spi_ps_input_ena",
                          "psc->spi_shader_col_format"):
            if forbidden in draw_code:
                failures.append(f"draw construction still reads legacy raw mapping: {forbidden!r}")
    # Fresh commit must precede Set-0 table construction and the draw loop.
    commit_pos = rt.find("g2_rt_commit_shape_for_draw(cap, i,")
    set0_pos = rt.find("per-draw fragment texture/sampler Set-0", commit_pos)
    if commit_pos < 0 or set0_pos < 0 or commit_pos > set0_pos:
        failures.append("fresh per-draw shape commit does not precede Set-0/draw construction")
    if rt_code.count("nvmtl_g2_committed_shape_init(&committed_shapes[i])") != 1:
        failures.append("fresh committed shape must be initialized once per draw")

    # Scoped dependency audits: runtime is the explicit sole stage 3A/3B production consumer.
    t309 = read("tests/test_item309_g2_stage3b.py")
    if "runtime_wired = \"nvmtl_native_render_g2_runtime.c\"" not in t309:
        failures.append("stage 3B audit lost explicit scoped runtime consumer")
    if "g2_rt_emitter_reject_bits_to_fb(" not in t309:
        failures.append("stage 3B audit does not pin emitter-domain reject mapper")
    t304 = read("tests/test_item304_g2_backend_stage3a.py")
    if '"nvmtl_native_render_g2_runtime.c"' not in t304:
        failures.append("stage 3A audit lost explicit scoped runtime consumer")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    for rel in PURE_UNITS + ("nvmtl_g2_pipeline_shape.h", "nvmtl_g2_backend_ops.h",
                             "nvmtl_g2_runtime_adapter.h", "nvmtl_g2_shape_fb_map.h"):
        if rel not in audit_tool:
            failures.append(f"dependency audit tool missing pure source {rel}")

    # Plugin build + Makefile/CI wiring for the new TUs and suite.
    build_sh = read("src/nmplugin/build.sh")
    makefile = read("Makefile")
    for unit in ("nvmtl_g2_pipeline_shape", "nvmtl_g2_backend_ops",
                 "nvmtl_g2_runtime_adapter", "nvmtl_g2_shape_fb_map"):
        if f"{unit}.c" not in makefile:
            failures.append(f"Makefile missing {unit}.c in G2 shape build wiring")
        if f"{unit}.o" not in build_sh:
            failures.append(f"build.sh missing {unit}.o in plugin link wiring")
    if "G2_SHAPE_SRCS" not in makefile or "test-item315-g2-stage3c" not in makefile:
        failures.append("Makefile missing Item 315 stage 3C target/variable")
    check_target = makefile.split("check-wave18c:", 1)
    if len(check_target) != 2 or "test-item315-g2-stage3c" not in check_target[1].split("\n", 1)[0]:
        failures.append("check-wave18c does not include test-item315-g2-stage3c")
    ci = read("tools/nullarc_offline_ci.py")
    if "item315-g2-stage3c" not in ci:
        failures.append("offline CI catalog missing item315-g2-stage3c suite")

    # Pure modules stay isolated and free of translator/runtime/loader dependencies.
    for rel in PURE_UNITS:
        code = strip_c_comments(read(rel))
        for label, pat in FORBIDDEN_PURE_PATTERNS:
            m = pat.search(code)
            if m:
                failures.append(f"{rel}: forbidden pure-module token {label}: {m.group(0)!r}")
    # The test source must exercise the production chain and not include a GPU/runtime device path.
    test_code = strip_c_comments(read(TEST_C))
    for tok in ("nvmtl_g2_runtime_adapter_build_and_commit(", "nvmtl_g2_runtime_encode_and_submit(",
                "nvmtl_g2_runtime_encode_pass_ib(", "nvmtl_g2_emit_pass(", "mock_compile",
                "NVMTL_G2_FB_UNSUPPORTED_RESOLVE", "NVMTL_G2_FB_UNSUPPORTED_MSAA",
                "NVMTL_G2_FB_SHADER_COMPILE_REJECT"):
        if tok not in test_code:
            failures.append(f"stage 3C C test missing production-chain coverage token: {tok!r}")
    for bad in ("IOConnect", "dlopen(", "vkCreate", "MTLCreateSystemDefaultDevice"):
        if bad in test_code:
            failures.append(f"stage 3C C test must stay CPU-only; found {bad!r}")

    # Documentation record.
    doc_path = ROOT / "docs" / "item315-g2-runtime-draw-stage3c.md"
    if not doc_path.is_file():
        failures.append("missing docs/item315-g2-runtime-draw-stage3c.md")
    else:
        doc = doc_path.read_text(encoding="utf-8")
        for tok in ("Item 315", "stage 3C", "nvmtl_g2_runtime_adapter_build_and_commit",
                    "nvmtl_g2_shape_reject_to_fb", "committed shape", "fallback",
                    "multipass", "MSAA", "Files changed", "Verification", "Gaps"):
            if tok not in doc:
                failures.append(f"stage 3C doc missing token: {tok!r}")
        for forbidden in ("runtime independence achieved", "GPU-verified", "hardware-verified"):
            if forbidden in doc:
                failures.append(f"stage 3C doc must not claim: {forbidden!r}")


def audit_pure_objects(compiler: str, tmp: pathlib.Path, failures: list[str]) -> None:
    allowed_defined = {
        "nvmtl_g2_pipeline_shape.c": {"_nvmtl_g2_pipeline_shape_build", "_nvmtl_g2_shape_reason_name"},
        "nvmtl_g2_backend_ops.c": {"_nvmtl_g2_backend_status_name", "_nvmtl_g2_backend_ops_check",
                                   "_nvmtl_g2_backend_build_and_commit"},
        "nvmtl_g2_runtime_adapter.c": {
            "_nvmtl_g2_adapter_status_name", "_nvmtl_g2_backend_ops_init_store",
            "_nvmtl_g2_commit_shape_copy", "_nvmtl_g2_committed_shape_init",
            "_nvmtl_g2_runtime_adapter_build_and_commit", "_nvmtl_g2_runtime_adapter_normalize"},
        "nvmtl_g2_shape_fb_map.c": {"_nvmtl_g2_shape_fb_map_status_name",
                                    "_nvmtl_g2_shape_fb_known_reject_mask", "_nvmtl_g2_shape_reject_to_fb"},
    }
    inter_tu = {
        "_nvmtl_g2_pipeline_shape_build", "_nvmtl_g2_shape_reason_name",
        "_nvmtl_g2_backend_ops_check", "_nvmtl_g2_backend_build_and_commit",
        "_nvmtl_g2_runtime_adapter_normalize", "_nvmtl_g2_shape_fb_map_status_name",
        "_nvmtl_g2_shape_reject_to_fb", "_nvmtl_g2_backend_status_name",
    }
    for rel in PURE_UNITS:
        stem = pathlib.Path(rel).stem
        obj = tmp / f"{stem}.o"
        r = run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                 "-Isrc/nmplugin", "-c", rel, "-o", str(obj)])
        if r.returncode != 0:
            failures.append(f"pure object compile failed for {rel}: {r.stderr.strip()}")
            continue
        r = run(["nm", "-u", str(obj)])
        undef = {tok for line in r.stdout.splitlines() for tok in line.split() if tok.startswith("_")}
        for sym in sorted(undef):
            if sym in inter_tu:
                continue
            if sym not in PURE_ALLOWED_UNDEFINED:
                failures.append(f"{rel}: unexpected undefined symbol {sym}")
            if re.search(r"vulkan|LLVM|nvmtl_vk|radeon|turnip|nvmtl_translate|xlate_|air_nir|dlopen|dlsym|"
                         r"getenv|nvmtl_g2_runtime_|nvmtl_g1_runtime_|IOKit|Metal|objc_msgSend", sym):
                failures.append(f"{rel}: forbidden undefined symbol {sym}")
        r = run(["nm", "-g", str(obj)])
        defined = {tok for line in r.stdout.splitlines() for tok in line.split()
                   if tok.startswith("_") and not line.strip().startswith("U ")}
        extra = defined - allowed_defined[pathlib.Path(rel).name]
        if extra:
            failures.append(f"{rel}: unexpected global symbols {sorted(extra)}")
        r = run(["otool", "-L", str(obj)])
        if r.returncode == 0:
            for line in r.stdout.splitlines()[1:]:
                for sub in FORBIDDEN_DEP_SUBSTRINGS:
                    if sub in line:
                        failures.append(f"{rel}: forbidden dependency {line.strip()!r}")


def compile_and_run(compiler: str, tmp: pathlib.Path, failures: list[str]) -> str:
    binary = tmp / "test_item315_g2_stage3c_runtime"
    base = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin"]
    cmd = base + [TEST_C] + list(RUNTIME_SOURCES) + ["-lm", "-o", str(binary)]
    r = run(cmd)
    if r.returncode != 0:
        failures.append(f"stage 3C C test compile failed:\n{r.stderr.strip()}")
        return ""
    env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "HOME": "/tmp", "ASAN_OPTIONS": "detect_leaks=0"}
    rr = run([str(binary)], env=env)
    if rr.returncode != 0:
        failures.append(f"stage 3C C test failed rc={rr.returncode}:\n{rr.stdout.strip()}\n{rr.stderr.strip()}")
        return ""
    m = re.search(r"Item315 stage 3C runtime: (\d+) checks, 0 failures", rr.stdout)
    if not m:
        failures.append(f"stage 3C C test summary missing/failed: {rr.stdout.strip()!r}")
        return ""
    if int(m.group(1)) < 80:
        failures.append(f"stage 3C C test check count unexpectedly low: {m.group(1)}")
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
                        failures.append(f"stage 3C binary forbidden dependency {path}")
                continue
            failures.append(f"stage 3C binary unexpected non-system dependency {path}")
    r = run(["nm", "-u", str(binary)])
    if r.returncode == 0:
        for line in r.stdout.splitlines():
            for tok in line.split():
                if tok.startswith("_") and re.search(
                        r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|"
                        r"spv|SPIRV|IOKit|IOConnect|IOService|Metal|MTL|objc_msgSend", tok):
                    failures.append(f"stage 3C test binary forbidden symbol {tok}")
    return rr.stdout.strip()


def main() -> int:
    failures: list[str] = []
    compiler = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc") or ""
    if not compiler:
        print("FAIL: no clang/cc compiler found", file=sys.stderr)
        return 1
    if not (ROOT / TEST_C).is_file():
        failures.append(f"missing {TEST_C}")
    else:
        audit_sources(failures)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="nullarc-item315-stage3c-"))
    summary = ""
    try:
        audit_pure_objects(compiler, tmp, failures)
        summary = compile_and_run(compiler, tmp, failures)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"Item 315 stage 3C: {len(failures)} failure(s)", file=sys.stderr)
        return 1
    print(f"Item 315 stage 3C: OK ({summary}); runtime wiring/audits/build deps clean, CPU-only")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
