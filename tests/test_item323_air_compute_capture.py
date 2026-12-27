#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 323 strict native Metal AIR compute pipeline + offline capture runner.

Strictly CPU-only and hermetic:
  * audits gateway v3 BUFFER_OPS usage, isolated air-cache-gateway-v3 cache,
    NVSC v2 layout, pure-C strict pipeline/capture module, Objective-C strict
    pipeline/encoder/commit wiring order and unchanged default compatibility;
  * builds the ASan/UBSan C harness with forbidden-call instrumentation and
    instrumented native frontend dlopen boundary, runs cold/warm/cache
    corruption/unsupported tests and synthetic NVSC pipeline/capture negative
    tests without any GPU/Metal/IOKit access;
  * optionally builds the real libnullarc_air_nir.dylib from an external Mesa
    tree (release and debug when both build/build-dbg exist) and compiles the
    real BUFFER_OPS fixture through gateway v3 -> NIR/ACO -> NVSC v2 ->
    pipeline -> native dispatch preparation/PM4 packet walk capture, comparing
    independent evaluator results and release/debug evidence lines.

Run with `nice -n 15 python3 -B tests/test_item323_air_compute_capture.py`.
"""
from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_C = ROOT / "tests" / "test_item323_air_compute_capture.c"
FORBIDDEN_H = ROOT / "tests" / "test_item318_forbidden_calls.h"
BUILD_DYLIB = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"

FRONTEND_SOURCES = (
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_native_render_g2_runtime.c",
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
    "src/nmplugin/nvmtl_g2_runtime_adapter.c",
    "src/nmplugin/nvmtl_g2_shape_fb_map.c",
)

FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"xlate_[A-Za-z0-9_]*|nvmtl_xlate_ready|nvmtl_translate[A-Za-z0-9_]*)$"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate", "translate",
    "radeon", "Radeon", "turnip", "Turnip", "Metal", "IOKit",
)
ALLOWED_GATEWAY_DECODER_IMPORTS = {
    "_nvmtl_air_decode_semantic",
    "_nvmtl_air_decode_semantic_ex",
    "_nvmtl_air_decode_to_text",
}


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
    print(f"test_item323_air_compute_capture: FAIL: {msg}", file=sys.stderr)


def audit_sources(failures: list[str]) -> None:
    gate_h = read("src/nmplugin/nvmtl_air_gateway.h")
    gate_c = read("src/nmplugin/nvmtl_air_gateway.c")
    strict_c = read("src/nmplugin/nvmtl_air_loader_strict.c")
    strict_h = read("src/nmplugin/nvmtl_air_loader_strict.h")
    compile_c = read("src/nmplugin/nvmtl_air_strict_compile.c")
    compile_h = read("src/nmplugin/nvmtl_air_strict_compile.h")
    cap_h = read("src/nmplugin/nvmtl_air_compute_capture.h")
    cap_c = read("src/nmplugin/nvmtl_air_compute_capture.c")
    nvsc_h = read("src/nmplugin/nvmtl_air_nvsc.h")
    device_m = read("src/nmplugin/NVMTLDevice.m")
    main_m = read("src/nmplugin/NVMTLObjects.m")
    objects_h = read("src/nmplugin/NVMTLObjects.h")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    gl_m = read("src/nmplugin/NVMTLGL.m")
    build_sh = read("src/nmplugin/build.sh")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")

    for tok in (
        "#define NVMTL_AIR_GATEWAY_ABI_VERSION      3u",
        "#define NVMTL_AIR_GATEWAY_DECODER_REVISION 4u",
        "#define NVMTL_AIR_GATEWAY_DECODER_ID_V3    0x00010004u",
        "#define NVMTL_AIR_GATEWAY_DECODER_ID_V2    0x00010003u",
        "#define NVMTL_AIR_GATEWAY_DECODER_ID_V1    0x00010002u",
        "#define NVMTL_AIR_GATEWAY_CACHE_NAMESPACE  \"air-cache-gateway-v3\"",
        "#define NVMTL_AIR_GATEWAY_RECORD_KIND      0x4759u",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC    \"AGW3\"",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_VERSION  3u",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES 512u",
        "NVMTL_AIR_GATEWAY_COMPUTE_SUMMARY_OFFSET",
        "nvmtl_air_gateway_compute_t",
        "NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS",
        "NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION",
        "nullarc_air_gateway_bytes_to_text_auto(",
    ):
        if tok not in gate_h:
            failures.append(f"gateway v3 header missing token: {tok!r}")
    for tok in (
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        "gw_buffer_ops_retry_needed(",
        "gw_guard_threadpos_desc(",
        "gw_guard_buffer_ops_summary(",
        "gw_compute_summary_valid(",
        "gw_validate_compute_inst_line(",
        "gw_compute_param_signature(",
        "GW_COMPUTE_OFFSET",
        "air.thread_position_in_grid",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "nvmtl_air_decode_semantic(air, air_size",
        "nvmtl_air_decode_semantic_ex(air, air_size",
        "nvmtl_air_decode_to_text(mod, text",
        "size != 4",
        "align != 4",
        "nullarc_air_gateway_bytes_to_text_auto",
    ):
        if tok not in gate_c:
            failures.append(f"gateway v3 source missing token: {tok!r}")
    for tok in (
        "NVMTL_AIR_NVSC_MAGIC",
        "NVMTL_AIR_NVSC_VERSION        2u",
        "NVMTL_AIR_NVSC_HEADER_BYTES   640u",
        "NVMTL_AIR_NVSC_OFF_COMPUTE_MODE",
        "NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS",
        "NVMTL_AIR_NVSC_OFF_ARG_SLOTS",
        "NVMTL_AIR_NVSC_OFF_RESERVED_END",
    ):
        if tok not in nvsc_h:
            failures.append(f"NVSC v2 header missing token: {tok!r}")
    for tok in (
        "NVMTL_AIR_STRICT_COMPILE_MAGIC",
        "NVMTL_AIR_STRICT_COMPILE_VERSION",
        "NVMTL_AIR_STRICT_COMPILE_HEADER_BYTES",
        "NVMTL_AIR_STRICT_NATIVE_COMPUTE",
        "NVMTL_AIR_STRICT_NATIVE_GRAPHICS",
        "nvmtl_air_strict_compile_expected(",
        "nvmtl_air_strict_compile_serialize(",
        "nvmtl_air_strict_compile_result_free(",
    ):
        if tok not in compile_h:
            failures.append(f"strict compile header missing token: {tok!r}")
    for tok in (
        "sc_validate_compute_layout(",
        "NVMTL_AIR_NVSC_OFF_COMPUTE_MODE",
        "NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS",
        "NVMTL_AIR_NVSC_OFF_ARG_SLOTS",
        "nvmtl_air_nir_compile_ex(",
        "nvmtl_air_nir_compile_graphics_ex(",
        "NVMTL_AIR_NIR_ERR_LAYOUT",
    ):
        if tok not in compile_c:
            failures.append(f"strict compile source missing token: {tok!r}")

    # Pure-C strict compute capture module / forbidden calls / no fake submit.
    for tok in (
        "nvmtl_air_compute_pipeline_create(",
        "nvmtl_air_compute_capture_validate(",
        "nvmtl_air_nir_prepare_dispatch(",
        "nvmtl_native_air_emit_ib(",
        "NVMTL_AIR_COMPUTE_CAPTURE_ISA_VA",
        "NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS",
        "NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME",
        "NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME",
        "NVMTL_AIR_COMPUTE_ERR_NVSC_ISA",
        "NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG",
        "never submitted",
    ):
        if tok not in cap_c and tok not in cap_h:
            failures.append(f"compute capture module missing token: {tok!r}")
    for bad in ("nvmtl_air_decode", "nvmtl_air_gateway", "nullarc_air_gateway",
                "NVMTL_AIR_GATEWAY", "nvmtl_air_loader_strict", "nvmtl_air_strict_"):
        for label, text in (("capture.c", cap_c), ("capture.h", cap_h),
                            ("nvsc.h", nvsc_h)):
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
        for label, text in (("gateway", gate_c + gate_h), ("strict loader", strict_c + strict_h),
                            ("strict compile", compile_c + compile_h),
                            ("compute capture", cap_c + cap_h),
                            ("nvsc header", nvsc_h)):
            if re.search(pat, text):
                failures.append(f"{label} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
                       "NVMTL_CACHE_KIND_AIR_TEXT"):
            for label, text in (("gateway", gate_c + gate_h), ("strict loader", strict_c + strict_h),
                                ("strict compile", compile_c + compile_h),
                                ("compute capture", cap_c + cap_h)):
                if needle in text:
                    failures.append(f"{label} must not reference {needle!r}")

    # Strict production Objective-C wiring and ordering.
    for tok in (
        "nvmtl_air_compute_pipeline_t *_strictPipeline; BOOL _strictOnly;",
        "void *_strictMem;",
        "nvmtl_air_compute_capture_t *_strictCapture;",
        "BOOL _strict;",
        "nvmtl_air_compute_capture.h",
    ):
        if tok not in objects_h:
            failures.append(f"NVMTLObjects.h missing strict compute token: {tok!r}")
    q_fn = device_m.find("- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:")
    q_guard = device_m.find("if (nvmtl_air_native_only())", q_fn)
    q_vk = device_m.find("nvmtl_vk_init()", q_fn)
    if not (q_fn >= 0 and q_guard > q_fn and q_vk > q_guard and "q->_strict = YES" in device_m[q_guard:q_vk]):
        failures.append("strict newCommandQueue must return a capture queue before nvmtl_vk_init")
    b_fn = device_m.find("- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opt {")
    b_guard = device_m.find("if (nvmtl_air_native_only())", b_fn)
    b_vk = device_m.find("nvmtl_vk_init()", b_fn)
    if not (b_fn >= 0 and b_guard > b_fn and b_vk > b_guard and
            "_strictMem" in device_m[b_guard:b_vk]):
        failures.append("strict newBufferWithLength must use host backing before nvmtl_vk_init")
    cf_fn = device_m.find("- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {")
    cf_guard = device_m.find("if (nvmtl_air_native_only())", cf_fn)
    cf_create = device_m.find("nvmtl_air_compute_pipeline_create(", cf_guard)
    cf_vk = device_m.find("nvmtl_vk_init()", cf_fn)
    if not (cf_fn >= 0 and cf_guard > cf_fn and cf_create > cf_guard and cf_vk > cf_create):
        failures.append("strict compute pipeline function entry must create NVSC pipeline before nvmtl_vk_init")
    if "_strictPipeline = strictPipe" not in device_m[cf_guard:cf_vk] or \
       "nvmtl_air_is_nvsc_blob(sf->_spirv)" not in device_m[cf_guard:cf_vk]:
        failures.append("strict compute pipeline function entry missing NVSC/strict-only creation")
    cd_fn = device_m.find("- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o")
    cd_guard = device_m.find("if (nvmtl_air_native_only())", cd_fn)
    cd_log = device_m.find("nvmtl_log_compute_descriptor(d)", cd_fn)
    cd_link = device_m.find("nvmtl_link_kernel(", cd_fn)
    cd_body = device_m[cd_guard:cd_log] if cd_guard >= 0 and cd_log > cd_guard else ""
    if not (cd_fn >= 0 and cd_guard > cd_fn and cd_log > cd_guard and cd_link > cd_guard):
        failures.append("strict compute descriptor entry must handle strict descriptors before legacy log/link")
    for tok in ("binary archives are not supported", "linked/private/binary functions are not supported",
                "indirect command buffers are not supported",
                "newComputePipelineStateWithFunction:d.computeFunction"):
        if tok not in cd_body:
            failures.append(f"strict compute descriptor entry missing token: {tok!r}")
    if "nvmtl_strict_compute_pipeline_why" not in device_m or \
       "strict AIR mode: compute pipeline refused" not in device_m:
        failures.append("strict compute pipeline refusal helper missing")
    if device_m.count("nvmtl_air_is_nvsc_blob") < 3:
        failures.append("NVMTLDevice.m must fail closed on non-NVSC results across compute/render helpers")

    # Encoder strict branches.
    commit_fn = main_m.find("- (void)commit {")
    commit_strict = main_m.find("if (_strictCapture) {", commit_fn)
    commit_submit = main_m.find("nvmtlSubmitWithEvents", commit_fn)
    if not (commit_fn >= 0 and commit_strict > commit_fn and commit_submit > commit_strict):
        failures.append("strict command buffer commit branch must run before nvmtlSubmitWithEvents")
    commit_end = main_m.find("if (__builtin_expect(nvmtl_native_bus_objc_is_enabled", commit_strict)
    if commit_end < 0:
        commit_end = commit_strict + 5000
    commit_body = main_m[commit_strict:commit_end]
    for tok in ("nvmtl_air_compute_capture_validate(_strictCapture",
                "strict AIR offline capture validated",
                "endEncoding is required before commit",
                "GPU submission disabled in strict mode",
                "nvmtlRecordEncodingError", "nvmtlFinishCallbacks"):
        if tok not in commit_body:
            failures.append(f"strict commit branch missing token: {tok!r}")
    if "nvmtl_vk_" in commit_body or "nvmtlFinishNative" in commit_body:
        failures.append("strict commit branch must not call Vulkan/native submission")
    qcb_fn = main_m.find("- (id<MTLCommandBuffer>)commandBuffer {")
    qcb_guard = main_m.find("if (nvmtl_air_native_only() || _strict)", qcb_fn)
    qcb_begin = main_m.find("nvmtl_vk_cmd_begin(", qcb_fn)
    if not (qcb_fn >= 0 and qcb_guard > qcb_fn and qcb_begin > qcb_guard and
            "nvmtl_air_compute_capture_create(&cb->_strictCapture" in main_m[qcb_guard:qcb_begin]):
        failures.append("strict commandBuffer must create capture before nvmtl_vk_cmd_begin")
    cce_fn = main_m.find("- (id<MTLComputeCommandEncoder>)computeCommandEncoder {")
    cce_strict = main_m.find("if (_strictCapture) {", cce_fn)
    cce_bus = main_m.find("nvmtl_native_bus_objc_is_enabled", cce_fn)
    if not (cce_fn >= 0 and cce_strict > cce_fn and cce_bus > cce_strict):
        failures.append("strict computeCommandEncoder branch must precede native/Vulkan notes")
    def before_in_method(fn_marker: str, guard_marker: str, legacy_marker: str, label: str) -> None:
        fn = main_m.find(fn_marker)
        gd = main_m.find(guard_marker, fn)
        lg = main_m.find(legacy_marker, fn)
        if not (fn >= 0 and gd > fn and lg > gd):
            failures.append(f"{label} strict branch must precede {legacy_marker}")
    before_in_method("- (void)setComputePipelineState:(id<MTLComputePipelineState>)ps {",
                     "if (_cb && _cb->_strictCapture)", "_ps = (NVMTLComputePipelineState *)ps; nvmtl_retain_resource",
                     "compute setComputePipelineState")
    before_in_method("- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {",
                     "if (_cb && _cb->_strictCapture)", "nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX",
                     "compute setBuffer")
    before_in_method("- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)i {",
                     "if (_cb && _cb->_strictCapture)", "nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX",
                     "compute setBytes")
    before_in_method("- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {",
                     "if (_cb && _cb->_strictCapture)", "nvmtl_vk_cmd_dispatch_threads",
                     "compute dispatchThreadgroups")
    before_in_method("- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {",
                     "if (_cb && _cb->_strictCapture)", "nvmtl_vk_cmd_dispatch_threads",
                     "compute dispatchThreads")
    before_in_method("- (void)endEncoding {\n    if (_cb && _cb->_strictCapture)",
                     "if (_cb && _cb->_strictCapture)", "nvmtl_g79_on(NVMTL_G79_ENC)",
                     "compute endEncoding")
    for tok in ("nvmtl_air_compute_capture_bind_buffer(_cb->_strictCapture",
                "nvmtl_air_compute_capture_set_bytes(_cb->_strictCapture",
                "nvmtl_air_compute_capture_dispatch(_cb->_strictCapture",
                "nvmtl_air_compute_capture_dispatch_threads(_cb->_strictCapture",
                "nvmtl_air_compute_capture_destroy(_strictCapture)",
                "nvmtl_air_compute_pipeline_destroy(_strictPipeline)",
                "strict AIR mode: blit encoder is not supported",
                "strict compute setBuffer refused",
                "_strictEnded = YES;",
                "operation after endEncoding is refused",
                "strict AIR compute: dynamic threadgroup memory is not supported",
                "strict AIR compute: texture bindings are not supported",
                "strict AIR compute: sampler bindings are not supported"):
        if tok not in main_m:
            failures.append(f"strict ObjC encoder/dealloc missing token: {tok!r}")
    if "if (_strictMem) return _strictMem;" not in main_m or "_strictMem" not in main_m:
        failures.append("strict buffer contents/dealloc backing missing")
    if "free(_strictMem);" not in main_m:
        failures.append("strict buffer dealloc must free host backing")

    # Default compatibility and legacy cache isolation anchors.
    for tok in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if tok not in library_load:
            failures.append(f"legacy default cold-decode anchor missing: {tok!r}")
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        failures.append("NVMTL_CACHE_CONTRACT_VERSION must remain a1")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        failures.append("NVMTL_CACHE_KIND_AIR_TEXT must remain kind 3")
    defaults = library_load.split(
        "static const struct { const char *key; const char *val; int use_progname; } defaults[] = {", 1
    )
    if len(defaults) != 2 or "NVMTL_AIR_STRICT" in defaults[1].split("};", 1)[0]:
        failures.append("NVMTL_AIR_STRICT must not be auto-enabled by native opt-in defaults")
    if "nvmtl_air_strict_gate_selected(getenv(NVMTL_AIR_STRICT_ENV))" not in library_load:
        failures.append("strict exact-1 gate anchor missing in NVMTLLibraryLoad.m")
    if "if (nvmtl_air_strict_enabled()) {\n        static _Atomic int said;" not in library_load:
        failures.append("legacy translator dlopen strict guard missing")
    if "if (nvmtl_air_strict_enabled())" not in gl_m or "GL lowering disabled in strict AIR mode" not in gl_m:
        failures.append("NVMTLGL.m strict libLLVM guard missing")
    if "nvmtl_air_strict_" in device_m or "nvmtl_air_strict_" in main_m or "nvmtl_air_strict_" in objects_h:
        failures.append("production ObjC must use nvmtl_air_compute_* (not direct strict loader/compile symbols)")

    # Build wiring, audit core list, Makefile and CI.
    for tok in ("nvmtl_air_compute_capture", '"$OUT/nvmtl_air_compute_capture.o"'):
        if tok not in build_sh:
            failures.append(f"build.sh missing Item 323 token: {tok!r}")
    for rel in ("src/nmplugin/nvmtl_air_compute_capture.c",
                "src/nmplugin/nvmtl_air_compute_capture.h",
                "src/nmplugin/nvmtl_air_nvsc.h"):
        if f'"{rel}"' not in audit_tool:
            failures.append(f"dependency audit core list missing {rel}")
    for tok in ("test-item323-air-compute-capture", "tests/test_item323_air_compute_capture.py"):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 323 token: {tok!r}")
    if not re.search(r"(?m)^check-wave18c:\s*test-item323-air-compute-capture\s*$", makefile):
        failures.append("check-wave18c missing separate Item 323 prerequisite line")
    if "item323-air-compute-capture" not in ci:
        failures.append("offline CI catalog missing item323-air-compute-capture")
    if '"NVMTL_AIR_STRICT"' not in ci:
        failures.append("offline CI STRIPPED_ENV_VARS must keep NVMTL_AIR_STRICT")
    doc = read("docs/item323-air-compute-capture.md")
    for tok in (
        "Item 323", "BUFFER_OPS", "gateway v3", "air-cache-gateway-v3", "NVSC",
        "buffer", "read", "add", "write", "ABI", "ISA", "binding", "lifetime",
        "bounds", "offline capture", "pre-submission", "hand-authored", "Apple",
        "xcrun", "Mesa", "release", "debug", "ASan/UBSan", "privacy",
        "no GPU", "no submission", "strict", "fallback", "LLVM", "air-opt",
        "translator", "Vulkan", "RADV", "limitation", "not claimed",
    ):
        if tok.lower() not in doc.lower():
            failures.append(f"Item 323 doc missing token: {tok!r}")

    # Public-repository privacy on new/changed files.
    for rel in ("src/nmplugin/nvmtl_air_gateway.h", "src/nmplugin/nvmtl_air_gateway.c",
                "src/nmplugin/nvmtl_air_nvsc.h",
                "src/nmplugin/nvmtl_air_strict_compile.h", "src/nmplugin/nvmtl_air_strict_compile.c",
                "src/nmplugin/nvmtl_air_compute_capture.h", "src/nmplugin/nvmtl_air_compute_capture.c",
                "tests/test_item323_air_compute_capture.c", "tests/test_item323_air_compute_capture.py",
                "docs/item323-air-compute-capture.md"):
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


def audit_object(path: pathlib.Path, label: str, failures: list[str]) -> None:
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-u", str(path)])
    if proc.returncode != 0:
        failures.append(f"nm -u {label} failed: {proc.stdout.strip()}")
        return
    syms = parse_nm_undefined(proc.stdout)
    for sym in sorted(syms):
        if FORBIDDEN_IMPORT_RE.match(sym):
            failures.append(f"{label} has forbidden undefined symbol: {sym}")
    if label == "gateway":
        dec = {s for s in syms if s.startswith("_nvmtl_air_decode")}
        if dec != ALLOWED_GATEWAY_DECODER_IMPORTS:
            failures.append(f"gateway decoder imports mismatch: {sorted(dec)}")
    if label == "strict compile":
        for need in ("_nvmtl_air_strict_air_to_text_expected",
                     "_nvmtl_air_nir_compile_ex", "_nvmtl_air_nir_compile_graphics_ex"):
            if need not in syms:
                failures.append(f"strict compile object missing expected boundary import {need}")
        if any(s.startswith("_nvmtl_air_decode") for s in syms):
            failures.append("strict compile object must not import decoder directly")
    if label == "compute capture":
        for need in ("_nvmtl_air_nir_prepare_dispatch", "_nvmtl_native_air_emit_ib"):
            if need not in syms:
                failures.append(f"compute capture object missing expected ABI/PM4 boundary import {need}")
        for sym in sorted(syms):
            if re.search(r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|xlate|"
                         r"nvmtl_translate|nvmtl_air_decode|nvmtl_air_gateway|"
                         r"posix_spawn|popen|system|execv|fork|nvmtl_vk_init|"
                         r"nvmtl_native_submit", sym, re.I):
                failures.append(f"compute capture object has forbidden import: {sym}")
    print(f"  nm -u {label}: {len(syms)} symbols, dependency boundary clean")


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
        if dep == "@rpath/libnullarc_air_nir.dylib":
            continue
        if dep.startswith("@rpath/libclang_rt."):
            continue
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            failures.append(f"unexpected {label} dependency: {dep!r}")
        for needle in FORBIDDEN_DEP_SUBSTRINGS:
            if needle in dep:
                failures.append(f"forbidden {label} dependency {dep!r} matches {needle!r}")
    print(f"  otool -L {label}: {', '.join(deps)}")


def audit_artifact_dependency_tool(path: pathlib.Path, kind: str, label: str,
                                   failures: list[str]) -> None:
    proc = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                "--format", "json", "--artifact", f"{kind}={path}"])
    if proc.returncode != 0:
        failures.append(f"dependency artifact audit failed for {label}: {proc.stdout.strip()}")
        return
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        failures.append(f"dependency artifact audit JSON malformed for {label}: {exc}")
        return
    entry = data.get("artifacts", {}).get(str(path), {})
    if data.get("ok") is not True or entry.get("ok") is not True:
        failures.append(f"dependency artifact audit not clean for {label}: {entry.get('errors') or data.get('violations')}")
        return
    print(f"  dependency artifact audit {label}: clean ({kind})")


def mesa_variants() -> list[tuple[str, pathlib.Path]]:
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    mesa_build = os.environ.get("MESA_BUILD", "").strip()
    if not mesa_dir:
        return []
    base = pathlib.Path(mesa_dir)
    if mesa_build:
        return [("custom", pathlib.Path(mesa_build))]
    variants: list[tuple[str, pathlib.Path]] = []
    rel = base / "build"
    dbg = base / "build-dbg"
    if rel.is_dir():
        variants.append(("release", rel))
    if dbg.is_dir():
        variants.append(("debug", dbg))
    if not variants and rel.is_dir():
        variants.append(("release", rel))
    return variants


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)
    if failures:
        for msg in failures:
            fail(msg)
        print(f"test_item323_air_compute_capture: {len(failures)} audit violation(s)", file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item323-air-compute-", dir=str(build_root)))
    try:
        cc = os.environ.get("CC", "cc")
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        inc = ["-Isrc/nmplugin"]
        san = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        warn = ["-Wall", "-Wextra", "-Werror"]

        # Non-sanitized audit objects (dependency boundary).
        audit_objs = {}
        for label, src in (
            ("gateway", "src/nmplugin/nvmtl_air_gateway.c"),
            ("strict compile", "src/nmplugin/nvmtl_air_strict_compile.c"),
            ("compute capture", "src/nmplugin/nvmtl_air_compute_capture.c"),
        ):
            obj = tmp / f"audit_{label.replace(' ', '_')}.o"
            proc = run([cc, "-std=c11", *warn, "-O2", *inc, "-c", src, "-o", str(obj)])
            if proc.returncode != 0:
                fail(f"audit {label} object build failed:\n{proc.stdout}")
                return 1
            audit_objs[label] = obj
            audit_object(obj, label, failures)

        # Sanitized production objects for the real harness.
        def compile_obj(label: str, src: str, extra: list[str]) -> pathlib.Path:
            obj = tmp / f"{label}.o"
            proc = run([cc, "-std=c11", *warn, *san, *inc, *extra, "-c", src, "-o", str(obj)])
            if proc.returncode != 0:
                fail(f"{label} build failed:\n{proc.stdout}")
                raise SystemExit(1)
            return obj

        gw_obj = compile_obj(
            "gateway_test", "src/nmplugin/nvmtl_air_gateway.c",
            ["-include", str(FORBIDDEN_H),
             "-Dnvmtl_air_decode_semantic=gw_test_decode_semantic",
             "-Dnvmtl_air_decode_semantic_ex=gw_test_decode_semantic_ex",
             "-Dnvmtl_air_decode_to_text=gw_test_decode_to_text"],
        )
        strict_obj = compile_obj(
            "strict_test", "src/nmplugin/nvmtl_air_loader_strict.c",
            ["-include", str(FORBIDDEN_H)],
        )
        compile_test_obj = compile_obj(
            "compile_test", "src/nmplugin/nvmtl_air_strict_compile.c",
            ["-include", str(FORBIDDEN_H)],
        )
        cap_obj = compile_obj(
            "capture_test", "src/nmplugin/nvmtl_air_compute_capture.c",
            ["-include", str(FORBIDDEN_H)],
        )
        nload_obj = compile_obj(
            "nload_test", "src/nmplugin/nvmtl_air_nir_loader.c",
            ["-Ddlopen=test_dlopen", "-Ddlsym=test_dlsym"],
        )
        frontend_objs = []
        for src in FRONTEND_SOURCES:
            if src == "src/nmplugin/nvmtl_air_nir_loader.c":
                continue
            frontend_objs.append(compile_obj("fe_" + pathlib.Path(src).stem, src, []))
        test_obj = compile_obj("test_item323", "tests/test_item323_air_compute_capture.c", [])

        binary = tmp / "test_item323_air_compute_capture"
        link_cmd = [
            cc, "-std=c11", *san, *inc,
            str(test_obj), str(gw_obj), str(strict_obj), str(compile_test_obj),
            str(cap_obj), str(nload_obj), *[str(o) for o in frontend_objs],
            "-Wl,-dead_strip", "-o", str(binary),
        ]
        proc = run(link_cmd)
        if proc.returncode != 0:
            fail(f"C harness link failed:\n{proc.stdout}")
            return 1
        audit_deps(binary, "Item 323 strict compute CPU harness", failures)

        audit = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                     "--format", "json"])
        if audit.returncode != 0:
            failures.append(f"dependency source audit failed: {audit.stdout.strip()}")
        else:
            try:
                data = json.loads(audit.stdout)
                if not data.get("ok"):
                    failures.append("dependency source audit not ok")
                core = data.get("standalone_core", {})
                for rel in ("src/nmplugin/nvmtl_air_gateway.c", "src/nmplugin/nvmtl_air_gateway.h",
                            "src/nmplugin/nvmtl_air_strict_compile.c",
                            "src/nmplugin/nvmtl_air_strict_compile.h",
                            "src/nmplugin/nvmtl_air_compute_capture.c",
                            "src/nmplugin/nvmtl_air_compute_capture.h",
                            "src/nmplugin/nvmtl_air_nvsc.h"):
                    if rel not in core or not core[rel].get("ok"):
                        failures.append(f"dependency source audit missing/not clean: {rel}")
            except json.JSONDecodeError as exc:
                failures.append(f"dependency source audit JSON malformed: {exc}")

        variants = mesa_variants()
        if not variants:
            test_root = tmp / "hermetic-root"
            test_root.mkdir()
            benv = dict(env)
            benv["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
            benv["HOME"] = str(tmp)
            benv["TMPDIR"] = str(tmp)
            proc = run([str(binary), str(test_root)], env=benv)
            if proc.returncode != 0:
                fail(f"hermetic C harness failed:\n{proc.stdout}")
                return 1
            print(proc.stdout.strip())
            if "SKIP real Mesa frontend compile" not in proc.stdout:
                fail("hermetic run unexpectedly did not skip frontend")
            if failures:
                for f in failures:
                    fail(f)
                return 1
            print("test_item323_air_compute_capture: OK (gateway v3 BUFFER_OPS + isolated "
                  "air-cache-gateway-v3 cache, NVSC v2 pipeline/capture ABI/ISA/bindings/"
                  "lifetime/bounds + PM4 packet walk, forbidden-call probes, ObjC strict "
                  "wiring/order audit; frontend compile skipped: set MESA_DIR/MESA_BUILD "
                  "to enable real Mesa release/debug parity; strictly offline)")
            return 0

        evidence_by_variant: dict[str, list[str]] = {}
        counts: dict[str, int] = {}
        for label, mesa_build in variants:
            vdir = tmp / f"dylib-{label}"
            vdir.mkdir(parents=True, exist_ok=True)
            dylib = vdir / "libnullarc_air_nir.dylib"
            genv = dict(env)
            genv["MESA_DIR"] = os.environ.get("MESA_DIR", "").strip()
            genv["MESA_BUILD"] = str(mesa_build)
            genv["TMPDIR"] = str(tmp)
            proc = run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
            if proc.returncode != 0 or not dylib.is_file():
                fail(f"could not build libnullarc_air_nir.dylib for {label} ({mesa_build}):\n{proc.stdout}")
                return 1
            audit_deps(dylib, f"native frontend dylib ({label})", failures)
            audit_artifact_dependency_tool(dylib, "dylib", f"native frontend dylib ({label})", failures)
            test_root = tmp / f"run-{label}"
            test_root.mkdir()
            benv = dict(env)
            benv["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
            benv["HOME"] = str(tmp)
            benv["TMPDIR"] = str(tmp)
            proc = run([str(binary), str(test_root), str(dylib)], env=benv)
            if proc.returncode != 0:
                fail(f"C harness failed with Mesa {label}:\n{proc.stdout}")
                return 1
            if "SKIP real Mesa frontend compile" in proc.stdout:
                fail(f"frontend compile skipped despite Mesa {label}")
                return 1
            ev = [ln for ln in proc.stdout.splitlines() if ln.startswith("EVIDENCE item323_")]
            if not ev:
                fail(f"Mesa {label} produced no evidence lines:\n{proc.stdout}")
                return 1
            evidence_by_variant[label] = ev
            m = re.search(r"item323 checks=(\d+) failures=(\d+)", proc.stdout)
            if not m or int(m.group(2)) != 0:
                fail(f"Mesa {label} checks failed:\n{proc.stdout}")
                return 1
            counts[label] = int(m.group(1))
            print(f"  Mesa {label}: {counts[label]} checks; {len(ev)} evidence lines")
            for ln in ev:
                print("  " + ln)

        if len(evidence_by_variant) > 1:
            keys = list(evidence_by_variant)
            base = evidence_by_variant[keys[0]]
            for k in keys[1:]:
                if evidence_by_variant[k] != base:
                    failures.append(f"Mesa release/debug evidence mismatch: {keys[0]} vs {k}")
            if not failures:
                print(f"test_item323_air_compute_capture: release/debug evidence identical ({len(keys)} builds)")
        if failures:
            for f in failures:
                fail(f)
            return 1
        print("test_item323_air_compute_capture: OK (gateway v3 BUFFER_OPS + isolated "
              "air-cache-gateway-v3 cache, NVSC v2 strict compile, pure-C pipeline/capture "
              "ABI/ISA/bindings/lifetime/bounds + real native dispatch preparation/PM4 packet "
              "walk offline capture, forbidden-call probes, ObjC strict wiring audit, real "
              "Mesa release/debug parity, hand-authored bitcode; strictly offline, no GPU submission)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
