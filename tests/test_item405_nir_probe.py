#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 405 standalone dual-vec4 NIR probe runner (CPU-only, offline).

Builds tests/item405_nir_probe.c against the existing Item 327 Mesa static
library recipe in both release and debug Mesa trees, drives a set of
hand-written dual-vec4 AIR IR fixtures through the strict test-side interface
gate and the existing AIR text -> NIR -> ACO front end, and independently
audits the pre-optimization and post-optimization NIR dataflow. The fixture
contains no real corpus sample, and the probe never modifies production source,
gateway, build wiring or backend.
"""
from __future__ import annotations

import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
WORK = ROOT / "build" / "item405_nir"
PROBE_SRC = ROOT / "tests" / "item405_nir_probe.c"
FRONTEND = ROOT / "tools" / "stage3_air_nir_poc"

PRODUCTION_PINS = {
    "src/nmplugin/nvmtl_air_decode.c": "dda7bf766725d7d59a2c0985ad25beb92b535fa05aa01acc79ec60e7b4295ec0",
    "src/nmplugin/nvmtl_air_decode.h": "625bd6a85b9e6c9ce088689d0b5d72017bc7aee5b175f9a27aa597282fd689fa",
    "src/nmplugin/nvmtl_air_gateway.c": "7d1ee4a9d28d38e72aceb1a0f969d021904689a9da1aec58ce73a050e79e1ab6",
    "src/nmplugin/nvmtl_air_gateway.h": "e0df5befebf3b48c7cdb19daba7751b61930893e62d6f30571f7d925c551f0dc",
    "src/nmplugin/nvmtl_air_constants.c": "f3832a6d4af2829a9abf005e0bbb58b1ceee0ed5f2c52a96b383f5bd5f8f246c",
    "src/nmplugin/nvmtl_air_constants.h": "b3fbbe51338238385b95620511e8e7f7fe759bcfc90124d4c8522e3c9f13daf8",
}


# Hand-written dual-vec4 fragment fixture. It is original test text and does
# not reproduce or reference any real corpus sample.
BASE_IR = """\
; Item 405 hand-written dual-vec4 fragment fixture (original test text)
target triple = "air64_v28-apple-macosx26.7.0"

define <4 x float> @item405_dualv4_ps(<4 x float> %pos, <4 x float> %color) {
entry:
  ret <4 x float> %color
}

!air.fragment = !{!0}
!0 = !{ptr @item405_dualv4_ps, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"generated(item405vary0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
"""

POS_DESC = '!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}'
POS_DESC_USED = '!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}'
FI_DESC = '!5 = !{i32 1, !"air.fragment_input", !"generated(item405vary0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}'
RT_DESC = '!3 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}'


def mutate(base: str, old: str, new: str) -> str:
    if old not in base:
        raise RuntimeError(f"fixture mutation anchor missing: {old[:60]!r}")
    return base.replace(old, new, 1)


def build_fixtures() -> tuple[dict[str, str], dict[str, str]]:
    strict_cases: dict[str, tuple[str, str]] = {}
    strict_cases["baseline"] = (BASE_IR, "ok")
    strict_cases["unsupported_centroid"] = (
        mutate(BASE_IR, '!"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"',
               '!"air.centroid", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"'),
        "unsupported_interpolation")
    strict_cases["unsupported_sample"] = (
        mutate(BASE_IR, '!"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"',
               '!"air.sample", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"'),
        "unsupported_interpolation")
    strict_cases["unsupported_pull_model"] = (
        mutate(BASE_IR, '!"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"',
               '!"air.pull_model", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"'),
        "unsupported_interpolation")
    strict_cases["unsupported_flat"] = (
        mutate(BASE_IR, '!"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"',
               '!"air.flat", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"'),
        "unsupported_interpolation")
    strict_cases["unsupported_no_perspective"] = (
        mutate(BASE_IR, '!"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"',
               '!"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"'),
        "unsupported_interpolation")
    strict_cases["wrong_order"] = (
        mutate(BASE_IR, "!2 = !{!4, !5}", "!2 = !{!5, !4}"),
        "input0_binding_order")
    strict_cases["wrong_param_order"] = (
        mutate(BASE_IR, "define <4 x float> @item405_dualv4_ps(<4 x float> %pos, <4 x float> %color)",
               "define <4 x float> @item405_dualv4_ps(<4 x float> %color, <4 x float> %pos)"),
        "position_parameter_order")
    strict_cases["wrong_type"] = (
        mutate(BASE_IR, '!"air.arg_type_name", !"float4", !"air.arg_name", !"color"',
               '!"air.arg_type_name", !"float3", !"air.arg_name", !"color"'),
        "wrong_varying_type")
    strict_cases["wrong_position_type"] = (
        mutate(BASE_IR, POS_DESC,
               '!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float3", !"air.arg_name", !"pos", !"air.arg_unused"}'),
        "wrong_position_type")
    strict_cases["duplicate_input_binding"] = (
        mutate(BASE_IR, FI_DESC, FI_DESC + '\n!6 = !{i32 1, !"air.fragment_input", !"generated(item405dup)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}'),
        "duplicate_input_binding")
    strict_cases["missing_input_binding"] = (
        mutate(BASE_IR, "!2 = !{!4, !5}", "!2 = !{!4}"),
        "missing_input_binding")
    strict_cases["duplicate_output_binding"] = (
        mutate(BASE_IR, RT_DESC, RT_DESC + '\n!6 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}'),
        "duplicate_output_binding")
    strict_cases["missing_output_binding"] = (
        mutate(BASE_IR, "!1 = !{!3}", "!1 = !{}"),
        "output_binding_count")
    strict_cases["wrong_output_binding"] = (
        mutate(BASE_IR, RT_DESC, '!3 = !{!"air.render_target", i32 1, !"air.arg_type_name", !"float4"}'),
        "bad_output_binding")
    strict_cases["unknown_output_secondary_i32"] = (
        mutate(BASE_IR, RT_DESC, '!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}'),
        "unknown_output_secondary_i32")
    strict_cases["missing_generated"] = (
        mutate(BASE_IR, FI_DESC, '!5 = !{i32 1, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}'),
        "bad_or_missing_generated")
    strict_cases["wrong_return_position"] = (
        mutate(mutate(BASE_IR, POS_DESC, POS_DESC_USED), "ret <4 x float> %color", "ret <4 x float> %pos"),
        "output_source_position")
    strict_cases["wrong_return_constant"] = (
        mutate(BASE_IR, "ret <4 x float> %color",
               "ret <4 x float> <float 0x3F800000, float 0x40000000, float 0x40400000, float 0x40800000>"),
        "output_source_constant")
    strict_cases["unused_position_referenced"] = (
        mutate(BASE_IR, "ret <4 x float> %color", "ret <4 x float> %pos"),
        "frontend_rc=-2")

    gap_cases = {
        "baseline": BASE_IR,
        "centroid": strict_cases["unsupported_centroid"][0],
        "sample": strict_cases["unsupported_sample"][0],
        "pull_model": strict_cases["unsupported_pull_model"][0],
        "unknown_output_secondary_i32": strict_cases["unknown_output_secondary_i32"][0],
        "wrong_order": strict_cases["wrong_order"][0],
        "duplicate_input_binding": strict_cases["duplicate_input_binding"][0],
        "duplicate_output_binding": strict_cases["duplicate_output_binding"][0],
        "missing_output_binding": strict_cases["missing_output_binding"][0],
        "wrong_position_type": strict_cases["wrong_position_type"][0],
        "missing_generated": strict_cases["missing_generated"][0],
        "wrong_return_position": strict_cases["wrong_return_position"][0],
        "wrong_return_constant": strict_cases["wrong_return_constant"][0],
        "unsupported_flat": strict_cases["unsupported_flat"][0],
        "unsupported_no_perspective": strict_cases["unsupported_no_perspective"][0],
        "missing_input_binding": strict_cases["missing_input_binding"][0],
        "wrong_output_binding": strict_cases["wrong_output_binding"][0],
        "wrong_type": strict_cases["wrong_type"][0],
    }
    return {k: v[0] for k, v in strict_cases.items()}, gap_cases


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, *, env=None, timeout=1800):
    return subprocess.run([str(c) for c in cmd], cwd=str(ROOT), env=env,
                          text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          timeout=timeout)


def mesa_build_args(mesa_dir: pathlib.Path, mesa_build: pathlib.Path, variant: str) -> list[str]:
    b = mesa_build
    includes = [
        f"-I{b}/src/amd/compiler", f"-I{b}/src/amd/common", f"-I{b}/src/compiler",
        f"-I{b}/src/compiler/nir", f"-I{b}/src/util", f"-I{b}/src/util/format",
        f"-I{b}/src", f"-I{b}", f"-I{mesa_dir}/include",
        f"-I{mesa_dir}/include/darwin", f"-I{mesa_dir}/src", f"-I{mesa_dir}/src/amd",
        f"-I{mesa_dir}/src/amd/compiler", f"-I{mesa_dir}/src/amd/common",
        f"-I{mesa_dir}/src/amd/common/nir", f"-I{mesa_dir}/src/compiler",
        f"-I{mesa_dir}/src/compiler/nir", f"-I{mesa_dir}/src/util",
        f"-I{mesa_dir}/src/util/format", f"-I{ROOT}/src/nmplugin",
        f"-I{FRONTEND}",
    ]
    defines = [
        "-DHAVE_OPENGL=0", "-DHAVE_OPENGL_ES_1=0", "-DHAVE_OPENGL_ES_2=0",
        "-DMESA_SYSTEM_HAS_KMS_DRM=0", "-DBUILDING_MESA",
        "-DAMD_LLVM_AVAILABLE=0", "-DDRAW_LLVM_AVAILABLE=0", "-DGALLIVM_USE_ORCJIT=0",
        "-DHAVE_PTHREAD", "-DHAVE_STRUCT_TIMESPEC", "-DHAVE_POSIX_MEMALIGN",
        "-DHAVE_FMEMOPEN", "-DHAVE_STRTOF", "-DHAVE_STRTOD_L", "-DHAVE_DLFCN_H",
        "-DHAVE_DLADDR", "-DHAVE_ZLIB", "-DHAVE_COMPRESSION", "-DHAVE_MKOSTEMP",
        "-DHAVE_FLOCK", "-DHAVE_SYS_SHM_H", "-DHAVE_SYS_SYSCTL_H",
        "-DHAVE_SYSCONF", "-DHAVE_POLL_H", "-DHAVE___BUILTIN_BSWAP32",
        "-DHAVE___BUILTIN_BSWAP64", "-DHAVE___BUILTIN_CLZ", "-DHAVE___BUILTIN_CLZLL",
        "-DHAVE___BUILTIN_CTZ", "-DHAVE___BUILTIN_EXPECT", "-DHAVE___BUILTIN_FFS",
        "-DHAVE___BUILTIN_FFSLL", "-DHAVE___BUILTIN_POPCOUNT",
        "-DHAVE___BUILTIN_POPCOUNTLL", "-DHAVE___BUILTIN_UNREACHABLE",
        "-DHAVE___BUILTIN_TYPES_COMPATIBLE_P", "-DHAVE___BUILTIN_ADD_OVERFLOW",
        "-DHAVE_UINT128", "-DHAVE_FUNC_ATTRIBUTE_CONST",
        "-DHAVE_FUNC_ATTRIBUTE_FLATTEN", "-DHAVE_FUNC_ATTRIBUTE_MALLOC",
        "-DHAVE_FUNC_ATTRIBUTE_PURE", "-DHAVE_FUNC_ATTRIBUTE_UNUSED",
        "-DHAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT", "-DHAVE_FUNC_ATTRIBUTE_WEAK",
        "-DHAVE_FUNC_ATTRIBUTE_FORMAT", "-DHAVE_FUNC_ATTRIBUTE_PACKED",
        "-DHAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL", "-DHAVE_FUNC_ATTRIBUTE_NORETURN",
        "-DHAVE_FUNC_ATTRIBUTE_COLD", "-DHAVE_FUNC_ATTRIBUTE_VISIBILITY",
        "-DUSE_GCC_ATOMIC_BUILTINS",
    ]
    # NDEBUG follows the existing build_dylib.sh recipe for the release tree;
    # the debug tree is compiled without NDEBUG so Mesa's real
    # nir_validate_shader symbol performs validation rather than the header stub.
    if variant == "release":
        defines.insert(0, "-DNDEBUG")
    libs = [
        "-Wl,-force_load," + str(b / "src/amd/compiler/libaco.a"),
        str(b / "src/amd/common/libamd_common.a"),
        str(b / "src/compiler/nir/libnir.a"),
        str(b / "src/compiler/libcompiler.a"),
        str(b / "src/util/libmesa_util.a"),
        str(b / "src/util/blake3/libblake3.a"),
        str(b / "src/c11/impl/libmesa_util_c11.a"),
        str(b / "src/amd/addrlib/libaddrlib.a"),
        "-lc++", "-lm", "-lpthread", "-lz",
    ]
    return [
        "cc", "-std=c11", "-O1", "-g", "-fvisibility=hidden",
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-Wno-missing-field-initializers", "-Wno-unused-variable",
        "-Wno-unused-but-set-variable", "-Wno-sign-compare",
        *includes, *defines, str(PROBE_SRC),
        str(FRONTEND / "air_nir_frontend.c"), str(FRONTEND / "air_nir_compiler.c"),
        "-o", *libs,
    ]


def strip_validator_impl(text: str) -> str:
    return "\n".join(ln for ln in text.splitlines() if not ln.startswith("VALIDATOR "))


def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    failures: list[str] = []
    source = PROBE_SRC.read_text(encoding="utf-8")
    if re.search(r"#\s*include\s*[<\"](?:dlfcn|spawn)\.h[>\"]", source):
        failures.append("probe C must not include dlfcn/spawn headers")
    for bad, pat in (
        ("dlopen", r"\bdlopen\s*\("), ("dlsym", r"\bdlsym\s*\("),
        ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system", r"\b(?:popen|system)\s*\("),
        ("getenv", r"\b(?:getenv|setenv|unsetenv)\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("Vulkan call", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\("),
    ):
        if re.search(pat, source):
            failures.append(f"probe C must not contain {bad}")
    for rel, want in PRODUCTION_PINS.items():
        got = sha256_file(ROOT / rel)
        if got != want:
            failures.append(f"production source changed: {rel} {got} != {want}")

    mesa_dir = pathlib.Path(os.environ.get("MESA_DIR") or os.path.expanduser(
        "~/gpu/stage3-phase0/mesa-min"))
    variants = {
        "release": mesa_dir / "build",
        "debug": mesa_dir / "build-dbg",
    }
    for v, b in variants.items():
        for lib in ("src/compiler/nir/libnir.a", "src/amd/compiler/libaco.a",
                    "src/amd/common/libamd_common.a", "src/util/libmesa_util.a"):
            if not (b / lib).is_file():
                failures.append(f"Mesa {v} missing {lib} under {mesa_dir.name}")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print("test_item405_nir_probe: FAIL (preconditions)", file=sys.stderr)
        return 1

    WORK.mkdir(parents=True, exist_ok=True)
    bindir = WORK / "bin"
    logdir = WORK / "logs"
    fixdir = WORK / "fixtures"
    for d in (bindir, logdir, fixdir):
        d.mkdir(parents=True, exist_ok=True)

    checks = 0
    def check(cond: bool, msg: str) -> None:
        nonlocal checks
        checks += 1
        if not cond:
            failures.append(msg)

    bins: dict[str, pathlib.Path] = {}
    for v, b in variants.items():
        out = bindir / f"item405_nir_probe_{v}"
        cmd = mesa_build_args(mesa_dir, b, v)
        cmd[cmd.index("-o") + 1:cmd.index("-o") + 1] = [str(out)]
        proc = run(cmd, timeout=1200)
        (logdir / f"build_{v}.log").write_text(proc.stdout, encoding="utf-8")
        check(proc.returncode == 0 and out.is_file(), f"probe build failed for {v}: {proc.stdout[-800:]}")
        bins[v] = out
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print("test_item405_nir_probe: FAIL (build)", file=sys.stderr)
        return 1

    strict_fixtures, gap_fixtures = build_fixtures()
    strict_expect = {
        "baseline": "ok",
        "unsupported_centroid": "unsupported_interpolation",
        "unsupported_sample": "unsupported_interpolation",
        "unsupported_pull_model": "unsupported_interpolation",
        "unsupported_flat": "unsupported_interpolation",
        "unsupported_no_perspective": "unsupported_interpolation",
        "wrong_order": "input0_binding_order",
        "wrong_param_order": "position_parameter_order",
        "wrong_type": "wrong_varying_type",
        "wrong_position_type": "wrong_position_type",
        "duplicate_input_binding": "duplicate_input_binding",
        "missing_input_binding": "missing_input_binding",
        "duplicate_output_binding": "duplicate_output_binding",
        "missing_output_binding": "output_binding_count",
        "wrong_output_binding": "bad_output_binding",
        "unknown_output_secondary_i32": "unknown_output_secondary_i32",
        "missing_generated": "bad_or_missing_generated",
        "wrong_return_position": "output_source_position",
        "wrong_return_constant": "output_source_constant",
        "unused_position_referenced": "frontend_rc=-2",
    }
    if set(strict_fixtures) != set(strict_expect):
        failures.append("strict fixture set mismatch")

    for name, text in strict_fixtures.items():
        path = fixdir / f"{name}.ll"
        path.write_text(text, encoding="utf-8")
    for name, text in gap_fixtures.items():
        path = fixdir / f"gap_{name}.ll"
        path.write_text(text, encoding="utf-8")

    outputs: dict[str, dict[str, str]] = {}
    for name, expect in strict_expect.items():
        path = fixdir / f"{name}.ll"
        outputs[name] = {}
        for v in ("release", "debug"):
            proc = run([bins[v], path, "strict"], timeout=300)
            out = proc.stdout
            (logdir / f"strict_{name}_{v}.log").write_text(out, encoding="utf-8")
            outputs[name][v] = out
            check(proc.returncode in (0, 2, 3, 4), f"{name}/{v}: unexpected rc={proc.returncode}")
            if expect == "ok":
                check(proc.returncode == 0, f"{name}/{v}: expected success, got rc={proc.returncode}: {out[-400:]}")
                check("RESULT ok" in out, f"{name}/{v}: missing RESULT ok")
                check("GATE accept" in out, f"{name}/{v}: baseline gate not accepted")
                expected_lines = [
                    "IFACE fn=item405_dualv4_ps nparams=2 ret=<4 x float> p0=%pos:<4 x float> p1=%color:<4 x float> entry=air.fragment",
                    "in0_role=position unused=1 interp=center/perspective type=float4 binding=0",
                    "in1_role=fragment_input generated=valid interp=center/perspective type=float4 binding=1",
                    "out0_role=render_target rt=0 nops=4 type=float4",
                    "FRONTEND_COMPILE rc=0 err=",
                    "PRE_SCAN interp=4 amd=0 frag_coord=0 flat=0 bary_pixel=1 bar_smooth=1 bar_nopersp=0 store_output=1 export_amd=0 ps_num_interp=1 ena=0x2 addr=0x2 cntl0=0x0 uses_frag_coord=0",
                    "PRE_DATAFLOW n=4 V(base=0,comp=0,loc=32,slots=1,dest=160) V(base=0,comp=1,loc=32,slots=1,dest=160) V(base=0,comp=2,loc=32,slots=1,dest=160) V(base=0,comp=3,loc=32,slots=1,dest=160)",
                    "PRE_DATAFLOW_RESULT ok",
                    "LOWER rc=0 passes_validated=17 err=",
                    "POST_SCAN interp=0 amd=4 frag_coord=0 flat=0 bary_pixel=0 store_output=0 export_amd=1 ps_info=0,32,64,96",
                    "POST_DATAFLOW n=6 VA(slot=0,comp=0,info=0,high=0,vertex=0) VA(slot=0,comp=1,info=32,high=0,vertex=0) VA(slot=0,comp=2,info=64,high=0,vertex=0) VA(slot=0,comp=3,info=96,high=0,vertex=0) UNDEF UNDEF",
                    "POST_DATAFLOW_RESULT ok",
                    "STATS stage=3 wave=32 exec=120 isa_bytes=120 insn=30 vgprs=16 sgprs=108 rsrc1=0x002cc001 rsrc2=0x00000000 rsrc3=0x007f003f rsrc4=0x00030000 ena=0x2 addr=0x2 in_control=0x8001 col=0x4 cb=0xf baryc=0x20000 db=0x10 ncntl=1 cntl0=0x0 num_in=1 last=0xbfb00000 fnv=baf49f224451e412",
                    "RESULT ok",
                ]
                for line in expected_lines:
                    check(line in out, f"{name}/{v}: missing expected line: {line[:120]}")
                impl = "release_header_noop" if v == "release" else "debug_real"
                check(f"VALIDATOR impl={impl} pre_invoked=1" in out,
                      f"{name}/{v}: validator implementation/line mismatch")
            else:
                check(proc.returncode != 0, f"{name}/{v}: negative fixture unexpectedly succeeded")
                check(f"RESULT reject" in out and expect in out,
                      f"{name}/{v}: expected rejection {expect!r}, got: {out[-400:]}")
        check(strip_validator_impl(outputs[name]["release"]) ==
              strip_validator_impl(outputs[name]["debug"]),
              f"{name}: release/debug semantic evidence mismatch")

    # NIR dumps for the positive fixture (release + debug must agree).
    dump_texts: dict[str, str] = {}
    for v in ("release", "debug"):
        proc = run([bins[v], fixdir / "baseline.ll", "strict", "dump"], timeout=300)
        (logdir / f"baseline_dump_{v}.log").write_text(proc.stdout, encoding="utf-8")
        dump_texts[v] = proc.stdout
        check(proc.returncode == 0 and "=== ITEM405 PRE NIR ===" in proc.stdout and
              "=== ITEM405 POST NIR ===" in proc.stdout, f"baseline dump missing for {v}")
        pre, _, rest = proc.stdout.partition("=== ITEM405 POST NIR ===")
        post = rest
        check("@load_barycentric_pixel (interp_mode=INTERP_MODE_SMOOTH)" in pre,
              f"{v}: pre NIR missing smooth barycentric")
        check(pre.count("@load_interpolated_input ") == 4 and
              "io location=VARYING_SLOT_VAR0" in pre and "wrmask=xyzw" in pre and
              "io location=FRAG_RESULT_DATA0" in pre, f"{v}: pre NIR varying/output shape mismatch")
        check("load_frag_coord" not in pre and "load_frag_coord" not in post,
              f"{v}: unexpected frag_coord load in baseline NIR")
        check(post.count("@load_interpolated_input_amd ") == 4 and
              all(f"ps_input_info_amd={x}" in post for x in (0, 32, 64, 96)),
              f"{v}: post NIR ps_input_info mismatch")
        check("@export_amd" in post and "target=0, enabled_channels=3, flags=6" in post,
              f"{v}: post NIR export semantics mismatch")
    check(strip_validator_impl(dump_texts["release"]) == strip_validator_impl(dump_texts["debug"]),
          "baseline NIR dump release/debug mismatch")
    baseline_fnv = re.search(r"fnv=([0-9a-f]{16})", outputs["baseline"]["release"])
    check(baseline_fnv is not None and baseline_fnv.group(1) == "baf49f224451e412",
          "baseline PS FNV does not match the Item 327 PS evidence hash")

    # Frontend-only diagnostic probes documenting strict-gate gaps. They do
    # not authorize acceptance; strict mode above always rejects these shapes.
    gap_expect = {
        "baseline": "pre_ok=1 post_ok=1 stats_ok=1",
        "centroid": "pre_ok=1 post_ok=1 stats_ok=1",
        "sample": "pre_ok=1 post_ok=1 stats_ok=1",
        "pull_model": "pre_ok=1 post_ok=1 stats_ok=1",
        "unknown_output_secondary_i32": "pre_ok=1 post_ok=1 stats_ok=1",
        "wrong_order": "pre_ok=1 post_ok=1 stats_ok=1",
        "duplicate_input_binding": "pre_ok=1 post_ok=1 stats_ok=1",
        "duplicate_output_binding": "pre_ok=1 post_ok=1 stats_ok=1",
        "missing_output_binding": "pre_ok=1 post_ok=1 stats_ok=1",
        "wrong_position_type": "pre_ok=1 post_ok=1 stats_ok=1",
        "missing_generated": "pre_ok=1 post_ok=1 stats_ok=1",
        "wrong_return_position": "pre_ok=0 post_ok=0 stats_ok=1",
        "wrong_return_constant": "pre_ok=0 post_ok=0 stats_ok=1",
        "unsupported_flat": "pre_ok=0 post_ok=0 stats_ok=1",
        "unsupported_no_perspective": "pre_ok=0 post_ok=1 stats_ok=1",
        "missing_input_binding": "frontend_reject",
        "wrong_output_binding": "pre_ok=0 post_ok=1 stats_ok=1",
        "wrong_type": "pre_ok=0 post_ok=0 stats_ok=1",
    }
    gap_outs: dict[str, dict[str, str]] = {}
    for name in gap_fixtures:
        gap_outs[name] = {}
        for v in ("release", "debug"):
            proc = run([bins[v], fixdir / f"gap_{name}.ll", "frontend"], timeout=300)
            (logdir / f"gap_{name}_{v}.log").write_text(proc.stdout, encoding="utf-8")
            gap_outs[name][v] = proc.stdout
            check(proc.returncode == 0, f"gap {name}/{v}: probe rc={proc.returncode}")
            check(gap_expect[name] in proc.stdout,
                  f"gap {name}/{v}: expected {gap_expect[name]!r} in output: {proc.stdout[-300:]}")
        check(strip_validator_impl(gap_outs[name]["release"]) ==
              strip_validator_impl(gap_outs[name]["debug"]),
              f"gap {name}: release/debug mismatch")
    # Explicit gap claims: unknown qualifier/secondary/order fixtures compile in
    # the permissive front end with the same baseline statistics, which is
    # precisely why the strict probe gate rejects them.
    for name in ("centroid", "sample", "pull_model", "unknown_output_secondary_i32",
                 "wrong_order", "duplicate_output_binding", "missing_generated"):
        check("RESULT frontend_complete pre_ok=1 post_ok=1 stats_ok=1" in gap_outs[name]["release"],
              f"gap {name}: expected permissive frontend acceptance documented")
        check("fnv=baf49f224451e412" in gap_outs[name]["release"],
              f"gap {name}: expected frontend to lower identically to baseline")

    if failures:
        for msg in failures[:80]:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item405_nir_probe.py: {len(failures)} FAIL", file=sys.stderr)
        return 1
    print(f"test_item405_nir_probe.py: OK ({checks} checks; release+debug Mesa; "
          "hand-written dual-vec4 fixture; param-1 return dataflow from varying slot0 "
          "components 0..3, not position/constant; pre/post NIR inputs/interpolation/"
          "channel mask/output semantics; real nir_validate_shader in debug tree, "
          "release header no-op noted; 17 lowering passes; ACO PS 120B/30 insn, "
          "PS FNV baf49f224451e412 == Item 327 PS evidence; 20 strict gate/dataflow "
          "negatives rejected; permissive frontend gaps documented separately; "
          "CPU-only offline, no GPU pixels claimed)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
