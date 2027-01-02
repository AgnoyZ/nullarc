#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 326 macOS CPU-only production Objective-C vertex-buffer render integration runner.

Builds the real NVMTLDevice.m umbrella translation unit and links
tests/test_item326_objc_strict_render.m against it, then executes the actual
production Objective-C methods in strict NVMTL_AIR_STRICT=1 mode:
newLibraryWithData:error:, newFunctionWithName:, render PSO creation (descriptor
and options/reflection entries), newTextureWithDescriptor: (strict host-backed
single-sample 2D color target), newBufferWithLength: (strict host vertex
buffer), newCommandQueue, commandBuffer, renderCommandEncoderWithDescriptor:,
setRenderPipelineState, setVertexBuffer (Metal binding 1), setViewport/
setScissorRect, drawPrimitives:..., endEncoding,
addScheduledHandler/addCompletedHandler and commit. The CPU reference verifies
the decoded VS triangle homogeneous/winding/coverage math only; it can never
prove GPU pixels.

Isolation is limited to hardware and external dependency boundaries: no device
init, no Metal GPU/IOKit, no Vulkan/RADV, no GPU submission. The external native
compiler dylib is either the real Mesa-built libnullarc_air_nir.dylib (when
MESA_DIR/MESA_BUILD or ITEM326_NIR_DYLIB is supplied) or a clearly labelled
deterministic Graphics ABI v2 test double. Dynamic loader / subprocess edges
are instrumented to prove strict mode never loads LLVM, air-opt, the legacy
translator or Vulkan/RADV and never submits GPU work.

Run with `nice -n 15 python3 -B tests/test_item326_objc_integration.py`.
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
TEST_M = ROOT / "tests" / "test_item326_objc_strict_render.m"
FORBIDDEN_H = ROOT / "tests" / "test_item323_objc_forbidden.h"
STUB_C = ROOT / "tests" / "item326_air_nir_frontend_stub.c"
BUILD_DYLIB = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"
SRC = ROOT / "src" / "nmplugin"

FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|air-opt"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate",
    "radeon", "Radeon", "turnip", "Turnip",
)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, *, env=None, cwd=ROOT, timeout=1800):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )


def fail(msg: str) -> None:
    print(f"test_item326_objc_integration: FAIL: {msg}", file=sys.stderr)


def vulkan_headers_dir():
    cands = [os.environ.get("VULKAN_HEADERS"), os.environ.get("VULKAN_HEADERS_INCLUDE")]
    try:
        cands.append(str(pathlib.Path.home() / "gpu" / "Vulkan-Headers" / "include"))
    except RuntimeError:
        pass
    for c in cands:
        if c and (pathlib.Path(c) / "vulkan" / "vulkan_core.h").is_file():
            return pathlib.Path(c)
    return None


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("NVMTL_") and not k.startswith("NULLARC_AIR_")
           and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "AIR_PERFTEST",
                         "RADV_PERFTEST", "ASAN_OPTIONS")}
    if extra:
        env.update(extra)
    return env


def audit_sources(failures: list[str]) -> None:
    test_m = read("tests/test_item326_objc_strict_render.m")
    for tok in (
        "newLibraryWithData:",
        "newFunctionWithName:",
        "newRenderPipelineStateWithDescriptor:",
        "options:MTLPipelineOptionNone",
        "newTextureWithDescriptor:",
        "newCommandQueue",
        "commandBuffer",
        "renderCommandEncoderWithDescriptor:",
        "setRenderPipelineState:",
        "setFragmentBuffer:",
        "setViewport:",
        "setScissorRect:",
        "drawPrimitives:",
        "drawIndexedPrimitives:",
        "endEncoding",
        "commit",
        "addCompletedHandler:",
        "addScheduledHandler:",
        "waitUntilCompleted",
        "strict AIR offline capture validated",
        "GPU submission disabled in strict mode",
        "vertex-buffer triangle geometry verified by CPU reference over decoded VS semantics only",
        "GPU pixels not claimed",
        "vertex-buffer/constant VS subset",
        "operation after endEncoding is refused",
        "required buffer unbound",
        "binding offset misaligned",
        "binding range invalid",
        "endEncoding is required before commit",
        "has an active encoder",
        "switching render pipeline after a recorded draw",
        "render pipeline refused",
        "strict native NVSC render pipeline state",
        "item326_vs_vbo",
        "item326_ps_const",
        "setVertexBuffer:",
        "cpu_reference_only=1",
        "gpu_pixels_not_proven=1",
        "check_no_forbidden_runtime",
        "libnullarc_air_nir.dylib",
    ):
        if tok not in test_m:
            failures.append(f"ObjC render integration test missing token: {tok!r}")
    fh = read("tests/test_item323_objc_forbidden.h")
    for tok in ("item323_dlopen", "item323_dlsym", "item323_posix_spawn",
                "#define dlopen item323_dlopen", "#define dlsym item323_dlsym",
                "#define posix_spawn item323_posix_spawn"):
        if tok not in fh:
            failures.append(f"ObjC forbidden header missing token: {tok!r}")

    cap_h = read("src/nmplugin/nvmtl_air_render_capture.h")
    cap_c = read("src/nmplugin/nvmtl_air_render_capture.c")
    nvsc_h = read("src/nmplugin/nvmtl_air_nvsc.h")
    compile_c = read("src/nmplugin/nvmtl_air_strict_compile.c")
    objects_h = read("src/nmplugin/NVMTLObjects.h")
    device_m = read("src/nmplugin/NVMTLDevice.m")
    main_m = read("src/nmplugin/NVMTLObjects.m")
    build_sh = read("src/nmplugin/build.sh")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    doc = read("docs/item326-air-triangle.md")

    for tok in (
        "NVMTL_AIR_RENDER_MAX_DRAW_DWORDS" if False else "NVMTL_AIR_RENDER_MAX_PM4_DWORDS",
        "nvmtl_air_render_pipeline_create(",
        "nvmtl_air_render_capture_begin_pass(",
        "nvmtl_air_render_capture_set_pipeline(",
        "nvmtl_air_render_capture_bind_buffer(",
        "nvmtl_air_render_capture_draw(",
        "nvmtl_air_render_capture_end(",
        "nvmtl_air_render_capture_validate(",
        "NVMTL_AIR_RENDER_FMT_BGRA8_UNORM",
        "has_vertex_buffer",
        "vertex_buffer_binding",
        "vertex_buffer_count",
        "vertex_required",
        "degenerate",
        "pipeline preparation only",
        "never submitted",
    ):
        if tok not in cap_c and tok not in cap_h:
            failures.append(f"render capture module missing token: {tok!r}")
    for tok in (
        "nvmtl_g1_exec_encode_pass(",
        "nvmtl_g1_exec_validate_ib(",
        "nvmtl_air_nir_gfx_layout_validate(",
        "NVMTL_AIR_RENDER_CAPTURE_ISA_VA_VS",
        "NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_VA",
        "NVMTL_AIR_RENDER_ERR_DRAW_PREP",
        "NVMTL_AIR_RENDER_ERR_BIND_LIFETIME",
        "NVMTL_AIR_RENDER_ERR_BIND_UNBOUND",
        "NVMTL_AIR_RENDER_ERR_BIND_ALIGN",
        "NVMTL_AIR_RENDER_ERR_BIND_BOUNDS",
        "aux.vs_ubo_va",
        "NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID",
    ):
        if tok not in cap_c:
            failures.append(f"render capture source missing token: {tok!r}")
    for bad in ("nvmtl_air_decode", "nvmtl_air_gateway", "nullarc_air_gateway",
                "NVMTL_AIR_GATEWAY", "nvmtl_air_loader_strict", "nvmtl_air_strict_",
                "nvmtl_native_render_g1_runtime", "nvmtl_vk_init", "nvmtl_native_submit"):
        for label, text in (("render capture.c", cap_c), ("render capture.h", cap_h)):
            if bad in text:
                failures.append(f"{label} must not reference {bad!r}")
    for bad, pat in (
        ("dlopen", r"\bdlopen\s*\("), ("dlsym", r"\bdlsym\s*\("),
        ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system", r"\b(?:popen|system)\s*\("),
        ("getenv", r"\b(?:getenv|setenv|unsetenv)\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("Vulkan call", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\("),
        ("submit call", r"\b(?:nvmtl_native_submit|nvmtl_pm4_batch_submit|nvmtl_vk_cmd_dispatch_threads)\s*\("),
        ("LLVM include", r'#\s*include\s*[<"]llvm'),
        ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
        ("IOKit include", r'#\s*include\s*[<"]IOKit'),
        ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
        ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
    ):
        for label, text in (("render capture", cap_c + cap_h),):
            if re.search(pat, text):
                failures.append(f"{label} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate"):
            if needle in cap_c + cap_h:
                failures.append(f"render capture must not reference {needle!r}")

    for tok in (
        "NVMTL_AIR_NVSC_OFF_GRAPHICS_FIELDS",
        "NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA",
        "NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS",
        "NVMTL_AIR_NVSC_OFF_GFX_RESERVED_END",
        "NVMTL_AIR_NVSC_GFX_FEATURE_HAS_DISCARD",
    ):
        if tok not in nvsc_h:
            failures.append(f"NVSC graphics header missing token: {tok!r}")
    for tok in (
        "sc_validate_graphics_layout(",
        "nvmtl_air_nir_parse_graphics_bindings(",
        "nvmtl_air_nir_gfx_layout_validate(",
        "NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA",
        "NVMTL_AIR_NVSC_OFF_BUFFER_BINDING",
        "NVMTL_AIR_NIR_ERR_LAYOUT",
        "vertex buffer ABI is not the direct 2-word slot",
    ):
        if tok not in compile_c:
            failures.append(f"strict compile graphics source missing token: {tok!r}")

    for tok in (
        "nvmtl_air_render_capture_t *_strictRenderCapture;",
        "nvmtl_air_render_pipeline_t *_strictPipeline; BOOL _strictOnly;",
        "void *_strictMem; size_t _strictMemLen; uint32_t _strictPitch;",
        "nvmtl_air_render_capture.h",
        "BOOL _strictEnded;",
    ):
        if tok not in objects_h:
            failures.append(f"NVMTLObjects.h missing strict render token: {tok!r}")

    # Production strict render pipeline/texture branches must precede Vulkan.
    rp_fn = device_m.find("- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {")
    rp_guard = device_m.find("if (nvmtl_air_native_only())", rp_fn)
    rp_build = device_m.find("nvmtl_strict_new_render_pipeline(d, err)", rp_guard)
    rp_vk = device_m.find("nvmtl_vk_init()", rp_fn)
    if not (rp_fn >= 0 and rp_guard > rp_fn and rp_build > rp_guard and rp_vk > rp_build):
        failures.append("strict render pipeline must be created before nvmtl_vk_init")
    if "nvmtl_air_render_pipeline_create_with_color(" not in device_m:
        failures.append("production render pipeline helper missing nvmtl_air_render_pipeline_create_with_color")
    tx_fn = device_m.find("- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {")
    tx_guard = device_m.find("if (nvmtl_air_native_only())", tx_fn)
    tx_vk = device_m.find("nvmtl_vk_init()", tx_fn)
    if not (tx_fn >= 0 and tx_guard > tx_fn and tx_vk > tx_guard and
            "nvmtl_strict_new_texture(self, d)" in device_m[tx_guard:tx_vk]):
        failures.append("strict newTextureWithDescriptor must create a host target before nvmtl_vk_init")
    if "_strictMem" not in device_m or "posix_memalign(&mem, 256u, len)" not in device_m:
        failures.append("strict texture host backing allocation missing in NVMTLDevice.m")
    if "nvmtl_air_strict_" in device_m or "nvmtl_air_strict_" in main_m or "nvmtl_air_strict_" in objects_h:
        failures.append("production ObjC must use nvmtl_air_render_* (not direct strict loader/compile symbols)")

    # Encoder/factory/commit ordering and strict-only paths.
    rec_fn = main_m.find("- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {")
    rec_strict = main_m.find("if (_strictCapture) {", rec_fn)
    rec_legacy = main_m.find("NVMTL_CMD_CB_READY(&_c)", rec_fn)
    if not (rec_fn >= 0 and rec_strict > rec_fn and rec_legacy > rec_strict and
            "nvmtl_air_render_capture_begin_pass(" in main_m[rec_strict:rec_legacy]):
        failures.append("strict renderCommandEncoderWithDescriptor must run capture setup before RADV/Vulkan readiness")
    par_fn = main_m.find("- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:")
    par_strict = main_m.find("if (_strictCapture) {", par_fn)
    if not (par_fn >= 0 and par_strict > par_fn):
        failures.append("strict parallel render encoder must fail closed")
    commit_fn = main_m.find("- (void)commit {")
    commit_render = main_m.find("if (_strictRenderCapture) {", commit_fn)
    commit_compute = main_m.find("if (_strictCapture) {", commit_fn)
    commit_submit = main_m.find("nvmtlSubmitWithEvents", commit_fn)
    if not (commit_fn >= 0 and commit_render > commit_fn and commit_submit > commit_render and
            commit_compute > commit_render):
        failures.append("strict render commit branch must run before compute branch and nvmtlSubmitWithEvents")
    render_commit_body = main_m[commit_render:commit_compute]
    for tok in ("nvmtl_air_render_capture_validate(_strictRenderCapture",
                "strict AIR offline capture validated",
                "endEncoding is required before commit",
                "GPU submission disabled in strict mode",
                "vertex-buffer triangle geometry verified by CPU reference over decoded VS semantics only",
                "GPU pixels not claimed",
                "pipeline preparation only",
                "degenerate triangle",
                "no valid pixels claimed",
                "nvmtlRecordEncodingError", "nvmtlFinishCallbacks"):
        if tok not in render_commit_body:
            failures.append(f"strict render commit branch missing token: {tok!r}")
    if "nvmtl_vk_" in render_commit_body or "nvmtlFinishNative" in render_commit_body:
        failures.append("strict render commit branch must not call Vulkan/native submission")

    def before_in_method(fn_marker: str, guard_marker: str, legacy_marker: str, label: str) -> None:
        fn = main_m.find(fn_marker)
        gd = main_m.find(guard_marker, fn)
        lg = main_m.find(legacy_marker, fn)
        if not (fn >= 0 and gd > fn and lg > gd):
            failures.append(f"{label} strict branch must precede {legacy_marker}")

    before_in_method("- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)ps {",
                     "if (_cb && _cb->_strictRenderCapture)", "// NVMTL_DUMP_PSO",
                     "render setRenderPipelineState")
    before_in_method("- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {",
                     "if (_cb && _cb->_strictRenderCapture)", "NVMTLBuffer *nb",
                     "render setVertexBuffer")
    before_in_method("- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {",
                     "if (_cb && _cb->_strictRenderCapture)", "NVMTLBuffer *nb",
                     "render setFragmentBuffer")
    before_in_method("- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count\n         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance {",
                     "if (_cb && _cb->_strictRenderCapture)", "nvmtl_vk_cmd_draw",
                     "render drawPrimitives")
    before_in_method("- (void)setViewport:(MTLViewport)v {",
                     "if (_cb && _cb->_strictRenderCapture)", "nvtrace(\"VP",
                     "render setViewport")
    before_in_method("- (void)setScissorRect:(MTLScissorRect)r {",
                     "if (_cb && _cb->_strictRenderCapture)", "nvtrace(\"SC",
                     "render setScissorRect")
    before_in_method("- (void)endEncoding {\n    if (_cb && _cb->_strictRenderCapture)",
                     "if (_cb && _cb->_strictRenderCapture)", "if (_g1Shadow)",
                     "render endEncoding")
    for tok in ("nvmtl_air_render_capture_set_pipeline(_cb->_strictRenderCapture",
                "nvmtl_air_render_capture_bind_buffer(_cb->_strictRenderCapture",
                "nvmtl_air_render_capture_draw(_cb->_strictRenderCapture",
                "nvmtl_air_render_capture_end(_cb->_strictRenderCapture",
                "nvmtl_air_render_capture_destroy(_strictRenderCapture)",
                "nvmtl_air_render_pipeline_destroy(_strictPipeline)",
                "strict AIR render: indexed draw range or offset alignment is invalid",
                "[self nvmtlBindStrictInlineBytes:b length:l atIndex:i fragment:NO]",
                "strict AIR render: invalid T0 texture binding",
                "strict AIR render: invalid S0 sampler binding",
                "strict AIR render encoder: operation after endEncoding is refused",
                "strict AIR render: invalid blend color",
                "strict AIR render: invalid setCullMode state",
                "operation after endEncoding is refused"):
        if tok not in main_m:
            failures.append(f"strict ObjC render wiring missing token: {tok!r}")
    if "if (_strictMemOwned && _strictMem) free(_strictMem);" not in main_m:
        failures.append("strict texture dealloc must free host backing")
    texture_copy = main_m.partition("- (void)strictCopyRegion:")[2].partition("- (void)getBytes:")[0]
    texture_offset = "(region.origin.y + yy) * _strictPitch + planeOffset + x"
    if (f"memcpy((uint8_t *)base + {texture_offset}," not in texture_copy or
            f"(const uint8_t *)base + {texture_offset}, rowBytes" not in texture_copy):
        failures.append("texture strict accessors must copy host backing through the canonical pitch")
    for tok in ("nvmtl_vk_cmd_draw(&_cb->_c, (uint32_t)start, (uint32_t)count, (uint32_t)instances",
                "nvmtl_vk_pipeline_create_rt(vf->_spirv.bytes",
                "nvmtl_vk_cmd_dispatch_threads(&_cb->_c, &selected->_p, t, l)",
                "nvmtl_submit"):
        if tok in main_m and tok == "nvmtl_submit":
            continue
    for tok in ("nvmtl_vk_cmd_draw(&_cb->_c, (uint32_t)start, (uint32_t)count, (uint32_t)instances",
                "nvmtl_vk_pipeline_create_rt(vf->_spirv.bytes"):
        if tok not in main_m and tok not in device_m:
            failures.append(f"default legacy render path anchor missing: {tok!r}")

    for tok in ("nvmtl_air_render_capture", '"$OUT/nvmtl_air_render_capture.o"'):
        if tok not in build_sh:
            failures.append(f"build.sh missing render capture token: {tok!r}")
    for rel in ("src/nmplugin/nvmtl_air_render_capture.c",
                "src/nmplugin/nvmtl_air_render_capture.h"):
        if f'"{rel}"' not in audit_tool:
            failures.append(f"dependency audit core list missing {rel}")
    for tok in ("test-item326-air-render-capture", "tests/test_item326_air_render_capture.py",
                "test-item326-objc-integration", "tests/test_item326_objc_integration.py"):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 326 token: {tok!r}")
    if "item326-air-render-capture" not in ci or "item326-air-objc-integration" not in ci:
        failures.append("offline CI catalog missing Item 326 suites")
    if '"NVMTL_AIR_STRICT"' not in ci:
        failures.append("offline CI STRIPPED_ENV_VARS must keep NVMTL_AIR_STRICT")
    for tok in (
        "Item 326", "vertex buffer", "vertex_id", "float4", "homogeneous",
        "clip-space", "winding", "coverage", "CPU reference", "cannot prove GPU pixels",
        "NVSC", "single color attachment", "single-sample", "non-indexed", "ABI",
        "ISA", "binding", "lifetime", "bounds", "offline capture", "pre-submission",
        "hand-authored", "Apple AIR", "xcrun", "Mesa", "release", "debug",
        "ASan/UBSan", "privacy", "no GPU", "no submission", "strict", "fallback",
        "LLVM", "air-opt", "translator", "Vulkan", "RADV", "limitation",
        "not claimed", "handwritten", "bitcode",
    ):
        if tok.lower() not in doc.lower():
            failures.append(f"Item 326 doc missing token: {tok!r}")

    for rel in ("src/nmplugin/nvmtl_air_decode.h", "src/nmplugin/nvmtl_air_decode.c",
                "src/nmplugin/nvmtl_air_gateway.h", "src/nmplugin/nvmtl_air_gateway.c",
                "src/nmplugin/nvmtl_air_render_capture.h", "src/nmplugin/nvmtl_air_render_capture.c",
                "src/nmplugin/nvmtl_air_nvsc.h", "src/nmplugin/nvmtl_air_strict_compile.c",
                "tests/item326_air_fixture.h", "tests/item326_vertex_ref.h",
                "tests/item326_air_nir_frontend_stub.c",
                "tests/test_item326_air_render_capture.c", "tests/test_item326_air_render_capture.py",
                "tests/test_item326_objc_strict_render.m", "tests/test_item326_objc_integration.py",
                "docs/item326-air-triangle.md"):
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing required file: {rel}")
            continue
        text = path.read_text(encoding="utf-8")
        for pref in ("/" + "Users" + "/", "/" + "Volumes" + "/"):
            if pref in text:
                failures.append(f"private absolute path in {rel}")


def parse_nm_undefined(text: str) -> set[str]:
    syms: set[str] = set()
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        m = re.match(r"^\s*U\s+(\S+)\s*$", line)
        if m:
            syms.add(m.group(1))
            continue
        tok = s.split()[-1]
        if tok.startswith("_") and len(s.split()) == 1:
            syms.add(tok)
    return syms


def audit_production_object(path: pathlib.Path, label: str, failures: list[str],
                            require_spawn: bool = True) -> None:
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-u", str(path)])
    if proc.returncode != 0:
        failures.append(f"nm -u {label} failed: {proc.stdout.strip()}")
        return
    syms = parse_nm_undefined(proc.stdout)
    needs = ["_item323_dlopen", "_item323_dlsym"]
    if require_spawn:
        needs.append("_item323_posix_spawn")
    for need in needs:
        if need not in syms:
            failures.append(f"{label} not instrumented: missing {need}")
    for direct in ("_dlopen", "_dlsym", "_posix_spawn", "_posix_spawnp"):
        if direct in syms:
            failures.append(f"{label} still imports direct dynamic/subprocess symbol {direct}")
    for sym in sorted(syms):
        if FORBIDDEN_SYMBOL_RE.search(sym):
            failures.append(f"{label} imports forbidden symbol: {sym}")
    print(f"  nm -u {label}: {len(syms)} symbols; instrumented dlopen/dlsym/spawn only, no fallback imports")


def audit_deps(binary: pathlib.Path, label: str, failures: list[str]) -> None:
    ot = run(["otool", "-L", str(binary)])
    if ot.returncode != 0:
        failures.append(f"otool -L {label} failed: {ot.stdout.strip()}")
        return
    deps = []
    for line in ot.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    if not deps:
        failures.append(f"otool -L {label} produced no dependencies")
    for dep in deps:
        if dep.startswith("@rpath/libclang_rt."):
            continue
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            failures.append(f"unexpected {label} dependency: {dep!r}")
        for needle in FORBIDDEN_DEP_SUBSTRINGS:
            if needle in dep:
                failures.append(f"forbidden {label} dependency {dep!r} matches {needle!r}")
    print(f"  otool -L {label}: {', '.join(deps)}")


def build_plugin_objects(objdir: pathlib.Path, vk: pathlib.Path, cc: str) -> list[pathlib.Path]:
    env = clean_env({"OUT": str(objdir), "DRIVER_OUT": str(objdir / "NVMTLDriver.test.new")})
    proc = run(["sh", str(SRC / "build.sh"), str(vk)], env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"build.sh failed:\n{proc.stdout}")
    objs = sorted(objdir.glob("*.o"))
    return [p for p in objs if p.name != "nvmtl_air_nir_loader.o"]


def build_frontend_double(tmp: pathlib.Path, cc: str) -> tuple[pathlib.Path, str]:
    d = tmp / "dylib-double"
    d.mkdir(parents=True, exist_ok=True)
    out = d / "libnullarc_air_nir.dylib"
    proc = run([cc, "-std=c11", "-O1", "-fvisibility=hidden", "-Isrc/nmplugin",
                "-dynamiclib", str(STUB_C), "-o", str(out)])
    if proc.returncode != 0:
        raise RuntimeError(f"could not build frontend test double:\n{proc.stdout}")
    return out, "double"


def build_real_frontends(tmp: pathlib.Path, env: dict[str, str]) -> list[tuple[str, pathlib.Path]]:
    explicit = os.environ.get("ITEM326_NIR_DYLIB", "").strip()
    if explicit:
        src = pathlib.Path(explicit)
        if not src.is_file():
            raise RuntimeError(f"ITEM326_NIR_DYLIB does not exist: {explicit}")
        d = tmp / "dylib-explicit"
        d.mkdir(parents=True, exist_ok=True)
        out = d / "libnullarc_air_nir.dylib"
        shutil.copy2(src, out)
        return [("real", out)]
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    if not mesa_dir:
        return []
    mesa_build = os.environ.get("MESA_BUILD", "").strip()
    variants: list[tuple[str, pathlib.Path]] = []
    if mesa_build:
        variants.append(("real", pathlib.Path(mesa_build)))
    else:
        base = pathlib.Path(mesa_dir)
        if (base / "build").is_dir():
            variants.append(("real-release", base / "build"))
        if (base / "build-dbg").is_dir():
            variants.append(("real-debug", base / "build-dbg"))
        if not variants and (base / "build").is_dir():
            variants.append(("real", base / "build"))
    out_list: list[tuple[str, pathlib.Path]] = []
    for label, build in variants:
        d = tmp / f"dylib-{label}"
        d.mkdir(parents=True, exist_ok=True)
        out = d / "libnullarc_air_nir.dylib"
        genv = dict(env)
        genv["MESA_DIR"] = mesa_dir
        genv["MESA_BUILD"] = str(build)
        proc = run(["sh", str(BUILD_DYLIB), str(out)], env=genv)
        if proc.returncode != 0 or not out.is_file():
            raise RuntimeError(f"could not build real libnullarc_air_nir.dylib ({label}):\n{proc.stdout}")
        out_list.append((label, out))
    return out_list


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)
    if failures:
        for m in failures:
            fail(m)
        print(f"test_item326_objc_integration: {len(failures)} audit violation(s)", file=sys.stderr)
        return 1
    vk = vulkan_headers_dir()
    if vk is None:
        print("test_item326_objc_integration: SKIP (Vulkan headers not found; set VULKAN_HEADERS)")
        return 0
    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item326-objc-", dir=str(build_root)))
    try:
        cc = os.environ.get("CC", "clang")
        env = clean_env()
        objdir = tmp / "plugin_obj"
        objdir.mkdir()
        print("  building production NVMTLDevice.m umbrella objects (build.sh)...")
        objs = build_plugin_objects(objdir, vk, cc)

        loader_obj = tmp / "nvmtl_air_nir_loader_instrumented.o"
        proc = run([cc, "-std=c11", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-Isrc/nmplugin", "-include", str(FORBIDDEN_H),
                    "-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
                    "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL",
                    "-c", "src/nmplugin/nvmtl_air_nir_loader.c", "-o", str(loader_obj)])
        if proc.returncode != 0:
            fail(f"instrumented native loader build failed:\n{proc.stdout}")
            return 1

        dev_obj = tmp / "NVMTLDevice_instrumented.o"
        proc = run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                    "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                    "-include", str(FORBIDDEN_H), f"-I{vk}", "-Isrc/nmplugin",
                    "-c", "src/nmplugin/NVMTLDevice.m", "-o", str(dev_obj)])
        if proc.returncode != 0:
            fail(f"instrumented production NVMTLDevice.m build failed:\n{proc.stdout}")
            return 1
        audit_production_object(dev_obj, "production NVMTLDevice.m object", failures)
        audit_production_object(loader_obj, "instrumented native loader object", failures,
                                require_spawn=False)

        test_obj = tmp / "test_item326_objc_strict_render.o"
        proc = run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                    "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                    "-Wno-unused-function", f"-I{vk}", "-Isrc/nmplugin", "-Itests",
                    "-c", str(TEST_M), "-o", str(test_obj)])
        if proc.returncode != 0:
            fail(f"ObjC render integration test object build failed:\n{proc.stdout}")
            return 1

        binary = tmp / "test_item326_objc_strict_render"
        long_cmd = [cc, "-arch", "x86_64", str(test_obj), str(dev_obj), str(loader_obj)]
        long_cmd += [str(SRC / "nvmtl_native_objc_bridge.c"), str(SRC / "nvmtl_native_resource_bridge.c"), str(SRC / "nvmtl_native_submit_bridge.c")]
        long_cmd += [str(o) for o in objs]
        long_cmd += ["-framework", "CoreFoundation", "-framework", "Foundation",
                     "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal",
                     "-lc++", "-o", str(binary)]
        proc = run(long_cmd)
        if proc.returncode != 0:
            fail(f"ObjC render integration link failed:\n{proc.stdout}")
            return 1
        audit_deps(binary, "Item 326 ObjC production integration binary", failures)

        modes: list[tuple[str, pathlib.Path]] = []
        try:
            real_list = build_real_frontends(tmp, env)
        except RuntimeError as exc:
            fail(str(exc))
            return 1
        modes.extend(real_list)
        try:
            dd, dm = build_frontend_double(tmp, cc)
            modes.append((dm, dd))
        except RuntimeError as exc:
            fail(str(exc))
            return 1
        if not modes:
            fail("no frontend mode available")
            return 1

        evidence_by_real: dict[str, list[str]] = {}
        for mode, dylib in modes:
            run_root = tmp / f"run-{mode}"
            run_root.mkdir()
            benv = clean_env({
                "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
                "HOME": str(tmp),
                "TMPDIR": str(tmp),
                "NVMTL_LOG_PATH": str(run_root / "nvmtl.log"),
            })
            proc = run([str(binary), str(run_root), str(dylib), "real" if mode.startswith("real") else "double"], env=benv)
            if proc.returncode != 0:
                fail(f"ObjC render integration failed (mode={mode}):\n{proc.stdout}")
                return 1
            if "test_item326_objc_strict_render: PASS" not in proc.stdout:
                fail(f"ObjC render integration missing PASS line (mode={mode}):\n{proc.stdout}")
                return 1
            ev = [ln for ln in proc.stdout.splitlines() if ln.startswith("EVIDENCE_OBJC_RENDER ")]
            if not ev:
                fail(f"ObjC render integration produced no EVIDENCE_OBJC_RENDER line (mode={mode}):\n{proc.stdout}")
                return 1
            for ln in proc.stdout.splitlines():
                if ln.startswith("test_item326_objc_strict_render:") or ln.startswith("EVIDENCE_OBJC_RENDER"):
                    print("  " + ln)
            if mode.startswith("real"):
                evidence_by_real[mode] = ev
            log_text = ""
            logp = run_root / "nvmtl.log"
            if logp.is_file():
                log_text = logp.read_text(encoding="utf-8", errors="replace")
            for bad in ("dlopen(libnvmtl_translate", "libLLVM", "air-opt:",
                        "strict AIR mode active - legacy translator dlopen refused",
                        "dlopen(/Library/GPUBundles/nvmtl/libvulkan"):
                if bad in log_text and "refused" not in bad:
                    failures.append(f"mode={mode} production log shows forbidden fallback token {bad!r}")
            for need in (r"strict AIR decode item326_vs_vbo vertex",
                         r"strict AIR decode item326_ps_const fragment"):
                if not re.search(need, log_text):
                    failures.append(f"mode={mode} production log missing strict gateway decode line {need!r}")
            if "strict AIR render encoder refused:" not in log_text:
                failures.append(f"mode={mode} production log missing strict render encoder refusal line")
        if len(evidence_by_real) > 1:
            keys = list(evidence_by_real)
            base = evidence_by_real[keys[0]]
            for k in keys[1:]:
                if evidence_by_real[k] != base:
                    failures.append(f"Mesa release/debug ObjC render evidence mismatch: {keys[0]} vs {k}")
        if failures:
            for m in failures:
                fail(m)
            return 1
        print(f"test_item326_objc_integration: OK (production Objective-C library load/vertex-buffer VS+PS function/"
              f"render PSO/strict texture/vertex buffer/render pass encoder/bindings/draw/endEncoding/commit refused+callbacks "
              f"executed CPU-only; modes={','.join(m for m, _ in modes)}; strict refusals/callbacks/lifetime/order "
              f"verified; CPU reference only, cannot prove GPU pixels; no LLVM/air-opt/translator/Vulkan/RADV fallback or GPU submission)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
