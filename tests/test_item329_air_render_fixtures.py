#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 329 owned MSL render fixture / verifier / provenance runner.

Strictly CPU-only and offline. Always runs:
  * source samples/descriptor/harness/tool/doc audits (owned MSL constant
    shader, vertex_id float4 buffer read, color-interpolation varying sample;
    reuse of Item 324 2J extraction and mainline Item 325/326 2K/2L strict
    entry points; no metal2vulkan/Vulkan/Turnip/LLVM hidden-loading bypass);
  * honest probe/generate/accept availability checks (no Apple Metal compiler
    on this host => UNAVAILABLE exit 2, no files written, no fake pass);
  * 2J container classification (raw / Darwin wrapper / MTLB) and separate
    container/blob/AIR hashes, truncated/malformed container negatives;
  * static manifest provenance mutations (schema/kind/sample/expectation/stage/
    entry/source MSL bytes/compiler/argv/hashes/container/blob/AIR block,
    traversal, swapped/wrong stage, truncated artifact, MTLB mismatch);
  * offline import of a project-owned fixture bundle labelled
    imported-unverified (never acceptance), plus import negatives;
  * builds the independent strict C verifier under ASan/UBSan and runs
    malformed/truncated/wrong-stage/unsupported-semantics fail-closed checks
    and missing-frontend refusal (no evidence/semantics fake pass);
  * optional full strict C/Mesa + production Objective-C offline validation
    for the fixture bundles when MESA_DIR/MESA_BUILD is supplied (evidence
    parity, declared-unsupported first incompatibility, no GPU pixels claim).

Hand-authored version-2 LLVM bitcode fixtures from the existing Item 325/326
test headers are used ONLY as clearly labelled deterministic parser/verifier
stand-ins for this hermetic harness; they are never accepted as genuine Apple
AIR. Real acceptance requires the 2J local Metal recompile provenance gate
(`tools/item329_air_render_fixtures.py accept`).

Run with `nice -n 15 python3 -B tests/test_item329_air_render_fixtures.py`.
Set MESA_DIR (and optionally MESA_BUILD) for the full offline C/Mesa/ObjC stage.
"""
from __future__ import annotations

import copy
import importlib.util
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools" / "item329_air_render_fixtures.py"
SAMPLES_DIR = ROOT / "tests" / "item329_air_render_samples"
DOC = ROOT / "docs" / "item329-air-render-fixtures.md"
C_HARNESS = ROOT / "tests" / "item329_air_render_accept.c"
OBJC_HARNESS = ROOT / "tests" / "item329_air_render_objc_accept.m"

g_checks = 0
g_failures = 0


def check(cond: bool, msg: str) -> None:
    global g_checks, g_failures
    g_checks += 1
    if not cond:
        g_failures += 1
        print(f"FAIL: {msg}", file=sys.stderr)


def check_eq(got, want, msg: str) -> None:
    check(got == want, f"{msg}: got {got!r}, want {want!r}")


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, *, env=None, cwd=ROOT, timeout=2400):
    return subprocess.run(
        [str(c) for c in cmd], cwd=str(cwd), env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
    )


def load_tool():
    spec = importlib.util.spec_from_file_location("item329_air_render_fixtures", TOOL)
    mod = importlib.util.module_from_spec(spec)
    assert spec is not None and spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def strip_objc_comments(text: str) -> str:
    return strip_c_comments(text)


def probe_local_metal() -> tuple[bool, bool]:
    def found(tool_name: str) -> bool:
        try:
            p = subprocess.run(["xcrun", "--sdk", "macosx", "--find", tool_name],
                               text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               timeout=20)
        except (OSError, subprocess.TimeoutExpired):
            return False
        return p.returncode == 0 and bool(p.stdout.strip())

    return found("metal"), found("metallib")


# ---- source audits ----
def audit_sources() -> None:
    tool = read("tools/item329_air_render_fixtures.py")
    c_src = read("tests/item329_air_render_accept.c")
    objc_src = read("tests/item329_air_render_objc_accept.m")
    samples = read("tests/item329_air_render_samples/samples.json")
    desc = json.loads(samples)
    ms = {p.name: p.read_text(encoding="utf-8")
          for p in SAMPLES_DIR.glob("*.metal")}

    # Owned MSL samples: constant, vertex_id buffer position, color interpolation.
    for name in ("item329_vs_const.metal", "item329_ps_const.metal"):
        check(name in ms, f"missing constant MSL sample {name}")
    if "item329_vs_const.metal" in ms:
        s = ms["item329_vs_const.metal"]
        check("vertex float4 item329_vs_const()" in s, "constant VS entry signature missing")
        check("return float4(" in s, "constant VS constant float4 return missing")
    if "item329_ps_const.metal" in ms:
        s = ms["item329_ps_const.metal"]
        check("fragment float4 item329_ps_const()" in s, "constant PS entry signature missing")
        check("return float4(" in s, "constant PS constant float4 return missing")
    vbo = ms.get("item329_vs_vbo.metal", "")
    check("[[buffer(1)]]" in vbo, "VBO MSL sample missing buffer(1)")
    check("[[vertex_id]]" in vbo and "verts[vid]" in vbo,
          "VBO MSL sample must index verts by vertex_id")
    check("vertex float4 item329_vs_vbo(" in vbo, "VBO VS entry signature missing")
    color_vs = ms.get("item329_vs_color.metal", "")
    color_ps = ms.get("item329_ps_interp.metal", "")
    check("[[position]]" in color_vs and "float4 color;" in color_vs and
          "out.color =" in color_vs, "color interpolation VS sample missing varying export")
    check("[[stage_in]]" in color_ps and "return in.color;" in color_ps,
          "color interpolation PS sample missing interpolated input")
    check("vertex Item329ColorVarying item329_vs_color(" in color_vs,
          "color VS entry/struct missing")
    check("fragment float4 item329_ps_interp(" in color_ps,
          "color PS entry missing")

    check_eq(desc.get("schema"), "nullarc-air-render-samples/1", "sample descriptor schema")
    ids = [s.get("id") for s in desc.get("samples", [])]
    check_eq(ids, ["constant", "vertex_buffer", "color_interp"], "sample ids/order")
    by_id = {s.get("id"): s for s in desc.get("samples", [])}
    check(by_id["constant"]["expectation"] == "supported", "constant expectation")
    check(by_id["vertex_buffer"]["expectation"] == "supported", "vertex_buffer expectation")
    check(by_id["color_interp"]["expectation"] == "first-incompatibility-expected",
          "color_interp expectation")
    for sid, s in by_id.items():
        for stage in ("vertex", "fragment"):
            src = s["stages"][stage]["source"]
            check(src in ms, f"{sid}/{stage} source {src} exists in samples dir")
        check(s["stages"]["vertex"]["entry"].startswith("item329_"),
              f"{sid} vertex entry prefix")

    for tok in (
        "ITEM324_TOOL",
        "load_2j",
        "classify_container",
        "probe_metal",
        "CANONICAL_METAL_ARGV",
        "UNAVAILABLE",
        "REJECTED",
        "imported-unverified",
        "real_air_acceptance",
        "compiler_verified",
        "FIRST_INCOMPATIBILITY",
        "item329_air_render_accept.c",
        "item329_air_render_objc_accept.m",
        "no GPU submission",
    ):
        check(tok in tool, f"tool missing token {tok!r}")
    check("item324_air_real_accept.py" in tool, "tool must reuse 2J acceptance module")
    check("tools/item324_air_real_accept.py" in tool, "tool 2J path")

    for tok in (
        "#include \"nvmtl_air_strict_compile.h\"",
        "#include \"nvmtl_air_render_capture.h\"",
        "#include \"nvmtl_air_decode.h\"",
        "nvmtl_air_strict_compile_expected(",
        "nvmtl_air_strict_compile_serialize(",
        "nvmtl_air_render_pipeline_create(",
        "nvmtl_air_render_capture_begin_pass(",
        "nvmtl_air_render_capture_set_pipeline(",
        "nvmtl_air_render_capture_bind_buffer(",
        "nvmtl_air_render_capture_draw(",
        "nvmtl_air_render_capture_validate(",
        "nvmtl_air_decode_semantic_ex(",
        "NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "FIRST_INCOMPATIBILITY",
        "cpu_reference_only=1",
        "gpu_pixels_not_proven=1",
        "g_forbidden_calls",
        "test_dlopen",
        "libnullarc_air_nir.dylib",
        "metal2vulkan",
    ):
        check(tok in c_src, f"C verifier missing token {tok!r}")
    c_code = strip_c_comments(c_src)
    check("nvmtl_vk_" not in c_code, "C verifier must not call Vulkan")
    check("LLVMParseBitcodeInContext2(" not in c_code.replace(
        "nvmtl_test_forbidden_LLVMParseBitcodeInContext2(", ""),
        "C verifier must not call LLVM")
    check("posix_spawn(" not in c_code.replace(
        "nvmtl_test_forbidden_posix_spawn(", "").replace("int posix_spawn(", ""),
        "C verifier must not spawn toolchains")
    check("xcrun" not in c_code and "metal -c" not in c_code,
        "C verifier must not invoke the Apple Metal toolchain")

    for tok in (
        "#import <Metal/Metal.h>",
        "#include \"NVMTLObjects.h\"",
        "newLibraryWithData:",
        "newFunctionWithName:",
        "newRenderPipelineStateWithDescriptor:",
        "newTextureWithDescriptor:",
        "newBufferWithLength:",
        "renderCommandEncoderWithDescriptor:",
        "setRenderPipelineState:",
        "setVertexBuffer:",
        "drawPrimitives:",
        "endEncoding",
        "commit",
        "strict AIR offline capture validated",
        "GPU submission disabled in strict mode",
        "constant VS pipeline preparation only, degenerate triangle, no valid pixels claimed",
        "vertex-buffer triangle geometry verified by CPU reference over decoded VS semantics only",
        "check_no_forbidden_runtime",
        "item323_dlopen",
        "item323_dlsym",
        "item323_posix_spawn",
        "libnullarc_air_nir.dylib",
        "metal2vulkan",
    ):
        check(tok in objc_src, f"ObjC verifier missing token {tok!r}")
    objc_code = strip_objc_comments(objc_src)
    check("xcrun" not in objc_code and "metal -c" not in objc_code,
          "ObjC verifier must not invoke the Apple Metal toolchain")
    check("nvmtl_vk_init" not in objc_code, "ObjC verifier must not call Vulkan init")
    check("nvmtl_air_render_capture_" in objc_code,
          "ObjC verifier must inspect production strict render capture")

    if DOC.is_file():
        doc = read("docs/item329-air-render-fixtures.md")
        for tok in ("UNAVAILABLE", "FIRST_INCOMPATIBILITY", "imported-unverified",
                    "constant", "vertex_buffer", "color_interp",
                    "no GPU", "metal2vulkan"):
            check(tok in doc, f"doc missing token {tok!r}")
    else:
        check(False, "docs/item329-air-render-fixtures.md missing")


# ---- hand-authored fixture dumpers (clearly labelled stand-ins) ----
def build_fixture_dumpers(tmp: pathlib.Path, cc: str) -> dict[str, pathlib.Path]:
    d325 = tmp / "dump325.c"
    d325.write_text(
        "#include <stdio.h>\n#include <string.h>\n"
        "#include \"item325_air_fixture.h\"\n"
        "int main(int argc, char **argv) {\n"
        "  if (argc < 3) return 2;\n"
        "  spec_t s; fixture_t fx; memset(&s, 0, sizeof s);\n"
        "  if (!strcmp(argv[1], \"vs_const\")) make_item325_vs(&s, \"item329_vs_const\");\n"
        "  else if (!strcmp(argv[1], \"ps_const\")) make_item325_ps(&s, \"item329_ps_const\");\n"
        "  else return 2;\n"
        "  build_fixture(&s, &fx);\n"
        "  FILE *f = fopen(argv[2], \"wb\"); if (!f) return 1;\n"
        "  size_t n = fwrite(fx.data, 1u, fx.size, f); fclose(f);\n"
        "  return n == fx.size ? 0 : 1;\n"
        "}\n", encoding="utf-8")
    d326 = tmp / "dump326.c"
    d326.write_text(
        "#include <stdio.h>\n#include <string.h>\n"
        "#include \"item326_air_fixture.h\"\n"
        "int main(int argc, char **argv) {\n"
        "  if (argc < 3) return 2;\n"
        "  spec_t s; item326_vs_handles_t h; fixture_t fx;\n"
        "  memset(&s, 0, sizeof s); memset(&h, 0, sizeof h);\n"
        "  if (!strcmp(argv[1], \"vs_vbo\")) {\n"
        "    make_item326_vs_vbo_h(&s, \"item329_vs_vbo\", &h);\n"
        "  } else if (!strcmp(argv[1], \"ps_vbo\")) {\n"
        "    make_item326_ps_const(&s, \"item329_ps_vbo\");\n"
        "    s.fconst[0].bits = 0x3E800000ull; /* 0.25 */\n"
        "    s.fconst[2].bits = 0x3F400000ull; /* 0.75 */\n"
        "  } else if (!strcmp(argv[1], \"vs_unsupported_semantics\")) {\n"
        "    make_item326_vs_vbo_h(&s, \"item329_vs_color\", &h);\n"
        "    s.insts[1].ops[1] = (uint64_t)h.t_i32; /* GEP i32 stride unsupported */\n"
        "  } else if (!strcmp(argv[1], \"ps_unsupported_semantics\")) {\n"
        "    make_item326_ps_const(&s, \"item329_ps_interp\");\n"
        "  } else return 2;\n"
        "  build_fixture(&s, &fx);\n"
        "  FILE *f = fopen(argv[2], \"wb\"); if (!f) return 1;\n"
        "  size_t n = fwrite(fx.data, 1u, fx.size, f); fclose(f);\n"
        "  return n == fx.size ? 0 : 1;\n"
        "}\n", encoding="utf-8")
    out = {}
    for label, src in (("dump325", d325), ("dump326", d326)):
        exe = tmp / label
        proc = run([cc, "-std=c11", "-O1", "-Isrc/nmplugin", "-Itests", str(src), "-o", str(exe)])
        check(proc.returncode == 0, f"{label} compile failed: {proc.stdout}")
        check(exe.is_file(), f"{label} missing")
        out[label] = exe
    art = {}
    for label, dumper, kind in (
        ("vs_const", "dump325", "vs_const"),
        ("ps_const", "dump325", "ps_const"),
        ("vs_vbo", "dump326", "vs_vbo"),
        ("ps_vbo", "dump326", "ps_vbo"),
        ("vs_unsupported", "dump326", "vs_unsupported_semantics"),
        ("ps_unsupported", "dump326", "ps_unsupported_semantics"),
    ):
        p = tmp / f"{label}.air"
        proc = run([str(out[dumper]), kind, str(p)])
        check(proc.returncode == 0 and p.is_file(), f"fixture {label} dump failed: {proc.stdout}")
        art[label] = p.read_bytes() if p.is_file() else b""
    return {k: v for k, v in art.items()}


def make_wrapper(raw_air: bytes) -> bytes:
    return struct.pack("<IIIII", 0x0B17C0DE, 0, 20, len(raw_air), 0) + raw_air


def build_stage_manifest(tool, desc: dict, stage: str, artifact_bytes: bytes,
                         source_file: str | None = None) -> dict:
    dstage = desc["stages"][stage]
    src_name = source_file or tool.STAGE_SOURCE[stage]
    air_name = tool.STAGE_AIR[stage]
    classified = tool.load_2j().classify_container(artifact_bytes)
    if len(classified["blobs"]) != 1:
        raise RuntimeError("test fixture artifact must have one blob")
    blob = classified["blobs"][0]
    src = dstage["source_bytes"]
    argv = tool.CANONICAL_METAL_ARGV + [src_name, "-o", air_name]
    manifest = {
        "schema": tool.MANIFEST_SCHEMA,
        "kind": tool.MANIFEST_KIND,
        "sample": desc["id"],
        "expectation": desc["expectation"],
        "stage": stage,
        "entry": dstage["entry"],
        "source": {"file": src_name, "sample_file": dstage["source"],
                   "bytes": len(src), "sha256": tool.sha256_hex(src)},
        "compiler": {"tool": "xcrun --sdk macosx metal",
                     "version": "Apple metal test-version 0", "sdk": "macosx"},
        "compile": {"argv": argv, "output_air": air_name,
                    "output_air_sha256": tool.sha256_hex(artifact_bytes)},
        "artifact": {
            "file": air_name, "container": classified["container"],
            "bytes": len(artifact_bytes), "sha256": tool.sha256_hex(artifact_bytes),
            "blob_offset": blob["blob_offset"], "blob_bytes": blob["blob_bytes"],
            "blob_sha256": blob["blob_sha256"],
            "air_offset": blob["air_offset"], "air_bytes": blob["air_bytes"],
            "air_sha256": blob["air_sha256"],
        },
        "expected": tool._stage_expected_from_desc(desc, stage),
    }
    if classified["container"] == tool.load_2j().CONTAINER_METALLIB:
        manifest["artifact"]["blob_index"] = blob["index"]
    return manifest


def write_bundle(tool, samples: dict, tmp: pathlib.Path, sid: str,
                 vs_bytes: bytes, ps_bytes: bytes, *,
                 artifact_name_override: dict | None = None) -> pathlib.Path:
    desc = samples[sid]
    b = tmp / "bundles" / sid
    b.mkdir(parents=True, exist_ok=True)
    for stage, data in (("vertex", vs_bytes), ("fragment", ps_bytes)):
        dstage = desc["stages"][stage]
        src_name = tool.STAGE_SOURCE[stage]
        air_name = tool.STAGE_AIR[stage] if not artifact_name_override else \
            artifact_name_override.get(stage, tool.STAGE_AIR[stage])
        (b / src_name).write_bytes(dstage["source_bytes"])
        (b / air_name).write_bytes(data)
        manifest = build_stage_manifest(tool, desc, stage, data)
        manifest["artifact"]["file"] = air_name
        (b / tool.STAGE_MANIFEST[stage]).write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return b


# ---- tests ----
def test_probe(tool, samples) -> None:
    metal_avail, metallib_avail = probe_local_metal()
    proc = run([sys.executable, "-B", str(TOOL), "probe", "--json"])
    try:
        payload = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        check(False, f"probe --json invalid: {exc}: {proc.stdout}")
        return
    check_eq(payload.get("metal_available"), metal_avail, "probe metal_available truth")
    check_eq(payload.get("metallib_available"), metallib_avail, "probe metallib truth")
    check_eq(payload.get("samples"), sorted(samples), "probe samples")
    check_eq(payload.get("real_artifact_available"), bool(payload.get("local_bundles")),
             "probe real artifact availability")
    if not metal_avail and not payload.get("local_bundles"):
        check_eq(proc.returncode, 2, "probe exit when unavailable")
        check_eq(payload.get("status"), "unavailable", "probe status unavailable")
        check("unavailable" in proc.stdout.lower(), "probe reports UNAVAILABLE")
        check("accepted" not in proc.stdout.lower(), "probe must not claim acceptance")
    else:
        check_eq(proc.returncode, 0, "probe exit when available")
        check_eq(payload.get("status"), "available", "probe status available")
    print(f"  probe: metal={metal_avail} metallib={metallib_avail} "
          f"local_bundles={len(payload.get('local_bundles') or [])} status={payload.get('status')}")


def test_container_classifier(tool) -> None:
    t2j = tool.load_2j()
    raw = b"BC\xc0\xde" + b"\x01\x02payload"
    c_raw = t2j.classify_container(raw)
    check_eq(c_raw["container"], t2j.CONTAINER_RAW, "raw class")
    check_eq(c_raw["blobs"][0]["air_sha256"], tool.sha256_hex(raw), "raw air hash")

    wrapper = make_wrapper(raw)
    c_wrap = t2j.classify_container(wrapper)
    check_eq(c_wrap["container"], t2j.CONTAINER_WRAPPER, "wrapper class")
    wb = c_wrap["blobs"][0]
    check_eq(wb["air_offset"], 20, "wrapper air offset")
    check_eq(wb["air_sha256"], tool.sha256_hex(raw), "wrapper air hash")
    check(wb["blob_sha256"] != wb["air_sha256"], "wrapper blob hash differs from AIR hash")

    mtlb = b"MTLB" + b"\x00" * 16 + wrapper + b"\x11" * 8
    c_mtlb = t2j.classify_container(mtlb)
    check_eq(c_mtlb["container"], t2j.CONTAINER_METALLIB, "metallib class")
    mb = c_mtlb["blobs"][0]
    check_eq(mb["blob_offset"], 20, "metallib blob offset")
    check_eq(mb["air_offset"], 40, "metallib air offset")
    check_eq(mb["air_sha256"], tool.sha256_hex(raw), "metallib embedded air hash")
    check(c_mtlb["container_sha256"] != mb["blob_sha256"] != mb["air_sha256"],
          "metallib container/blob/air hashes distinct")

    for label, bad in (
        ("empty", b""),
        ("junk", b"not-air"),
        ("truncated-raw-magic", b"BC\xc0"),
        ("truncated-wrapper", wrapper[:-3]),
        ("truncated-mtlb", mtlb[:20]),
        ("mtlb-no-blob", b"MTLB" + b"\x00" * 32),
        ("wrapper-version", struct.pack("<IIIII", 0x0B17C0DE, 1, 20, len(raw), 0) + raw),
        ("wrapper-trailing", wrapper + b"x"),
        ("wrapper-payload", make_wrapper(b"nope")),
    ):
        try:
            t2j.classify_container(bad)
            check(False, f"invalid container {label} was not rejected")
        except t2j.ProvenanceError:
            check(True, f"invalid container {label} rejected")


def test_static_manifest_negatives(tool, samples, tmp: pathlib.Path,
                                   fixtures: dict[str, bytes]) -> None:
    desc = samples["constant"]
    bdir = write_bundle(tool, samples, tmp, "constant",
                        fixtures["vs_const"], fixtures["ps_const"])
    bundle = tool.load_static_bundle(samples, "constant", bdir)
    check_eq(bundle["stages"]["vertex"]["container"], tool.load_2j().CONTAINER_RAW,
             "constant VS raw stand-in class")
    check("blob_bytes" in bundle["stages"]["vertex"], "bundle blob bytes")
    mpath = bdir / tool.STAGE_MANIFEST["vertex"]
    base = json.loads(mpath.read_text(encoding="utf-8"))

    mutations = [
        ("schema", lambda m: m.__setitem__("schema", "wrong/1")),
        ("kind", lambda m: m.__setitem__("kind", "hand-authored-air")),
        ("sample", lambda m: m.__setitem__("sample", "vertex_buffer")),
        ("expectation", lambda m: m.__setitem__("expectation", "first-incompatibility-expected")),
        ("stage", lambda m: m.__setitem__("stage", "fragment")),
        ("entry", lambda m: m.__setitem__("entry", "item329_vs_vbo")),
        ("expected-extra", lambda m: m["expected"].__setitem__("binding", 1)),
        ("expected-missing", lambda m: m.pop("expected")),
        ("source-traversal", lambda m: m["source"].__setitem__("file", "../x.metal")),
        ("source-absolute", lambda m: m["source"].__setitem__("file", "/tmp/x.metal")),
        ("source-sample-file", lambda m: m["source"].__setitem__("sample_file", "other.metal")),
        ("source-bytes", lambda m: m["source"].__setitem__("bytes", 1)),
        ("source-sha", lambda m: m["source"].__setitem__("sha256", "0" * 64)),
        ("compiler-tool", lambda m: m["compiler"].__setitem__("tool", "clang")),
        ("compiler-version-empty", lambda m: m["compiler"].__setitem__("version", "")),
        ("compiler-sdk", lambda m: m["compiler"].__setitem__("sdk", "iphoneos")),
        ("compile-argv-extra", lambda m: m["compile"].__setitem__(
            "argv", tool.CANONICAL_METAL_ARGV + ["-O2", "vertex.metal", "-o", "vertex.air"])),
        ("compile-argv-wrong-out", lambda m: m["compile"].__setitem__(
            "argv", tool.CANONICAL_METAL_ARGV + ["vertex.metal", "-o", "other.air"])),
        ("compile-output-sha", lambda m: m["compile"].__setitem__("output_air_sha256", "1" * 64)),
        ("compile-output-missing", lambda m: m["compile"].__setitem__("output_air", "missing.air")),
        ("artifact-file", lambda m: m["artifact"].__setitem__("file", "missing.air")),
        ("artifact-bytes", lambda m: m["artifact"].__setitem__("bytes", 1)),
        ("artifact-sha", lambda m: m["artifact"].__setitem__("sha256", "2" * 64)),
        ("artifact-container", lambda m: m["artifact"].__setitem__(
            "container", tool.load_2j().CONTAINER_WRAPPER)),
        ("artifact-blob-offset", lambda m: m["artifact"].__setitem__("blob_offset", 1)),
        ("artifact-air-sha", lambda m: m["artifact"].__setitem__("air_sha256", "3" * 64)),
        ("artifact-blob-index", lambda m: m["artifact"].__setitem__("blob_index", 0)),
    ]
    for label, mutate in mutations:
        m = copy.deepcopy(base)
        mutate(m)
        p = bdir / f"bad-{label}.json"
        p.write_text(json.dumps(m), encoding="utf-8")
        try:
            tool.load_static_stage_manifest(samples, desc, "vertex", p)
            check(False, f"manifest mutation {label} was not rejected")
        except tool.FixtureError:
            check(True, f"manifest mutation {label} rejected")

    # Wrong source MSL bytes with self-consistent hash must still be rejected
    # because the source must equal the committed project-owned sample.
    alt_dir = bdir / "altsrc"
    alt_dir.mkdir(exist_ok=True)
    alt_src = b"#include <metal_stdlib>\nusing namespace metal;\n" \
              b"vertex float4 item329_vs_const() { return float4(9.0f); }\n"
    (alt_dir / "vertex.metal").write_bytes(alt_src)
    shutil.copy2(bdir / "vertex.air", alt_dir / "vertex.air")
    m = copy.deepcopy(base)
    m["source"]["bytes"] = len(alt_src)
    m["source"]["sha256"] = tool.sha256_hex(alt_src)
    (alt_dir / "v.json").write_text(json.dumps(m), encoding="utf-8")
    try:
        tool.load_static_stage_manifest(samples, desc, "vertex", alt_dir / "v.json")
        check(False, "non-committed source MSL was not rejected")
    except tool.FixtureError as exc:
        check("committed" in str(exc), f"source rejection reason: {exc}")

    # --artifact override mismatch.
    other = bdir / "other.air"
    other.write_bytes(fixtures["vs_const"] + b"x")
    try:
        tool.load_static_stage_manifest(samples, desc, "vertex", mpath, other)
        check(False, "--artifact mismatch not rejected")
    except tool.FixtureError:
        check(True, "--artifact mismatch rejected")

    # Container confusion: wrapper artifact declared as raw AIR.
    wdir = bdir / "wrap"
    wdir.mkdir(exist_ok=True)
    wrap_bytes = make_wrapper(fixtures["vs_const"])
    (wdir / "vertex.metal").write_bytes(desc["stages"]["vertex"]["source_bytes"])
    (wdir / "vertex.air").write_bytes(wrap_bytes)
    wm = build_stage_manifest(tool, desc, "vertex", wrap_bytes)
    wm["artifact"]["container"] = tool.load_2j().CONTAINER_RAW
    raw_blob = tool.load_2j().classify_container(fixtures["vs_const"])["blobs"][0]
    wm["artifact"].update({
        "blob_offset": raw_blob["blob_offset"], "blob_bytes": raw_blob["blob_bytes"],
        "blob_sha256": raw_blob["blob_sha256"],
        "air_offset": raw_blob["air_offset"], "air_bytes": raw_blob["air_bytes"],
        "air_sha256": raw_blob["air_sha256"],
    })
    (wdir / "v.json").write_text(json.dumps(wm), encoding="utf-8")
    try:
        tool.load_static_stage_manifest(samples, desc, "vertex", wdir / "v.json")
        check(False, "wrapper-as-raw confusion not rejected")
    except tool.FixtureError:
        check(True, "wrapper-as-raw confusion rejected")

    # Truncated artifact with matching manifest hashes rejected by container.
    tdir = bdir / "trunc"
    tdir.mkdir(exist_ok=True)
    trunc = make_wrapper(fixtures["vs_const"])[:-5]
    (tdir / "vertex.metal").write_bytes(desc["stages"]["vertex"]["source_bytes"])
    (tdir / "vertex.air").write_bytes(trunc)
    tm = build_stage_manifest(tool, desc, "vertex", fixtures["vs_const"])
    tm["artifact"]["bytes"] = len(trunc)
    tm["artifact"]["sha256"] = tool.sha256_hex(trunc)
    tm["compile"]["output_air_sha256"] = tool.sha256_hex(trunc)
    (tdir / "v.json").write_text(json.dumps(tm), encoding="utf-8")
    try:
        tool.load_static_stage_manifest(samples, desc, "vertex", tdir / "v.json")
        check(False, "truncated wrapper artifact not rejected")
    except tool.FixtureError:
        check(True, "truncated wrapper artifact rejected")

    # Wrong-stage swap: stage manifest for fragment carrying vertex entry/data.
    swap = tmp / "swap"
    shutil.copytree(bdir, swap)
    ms = json.loads((swap / tool.STAGE_MANIFEST["fragment"]).read_text(encoding="utf-8"))
    ms["stage"] = "vertex"
    ms["entry"] = desc["stages"]["fragment"]["entry"]
    p = swap / "swapped.json"
    p.write_text(json.dumps(ms), encoding="utf-8")
    try:
        tool.load_static_stage_manifest(samples, desc, "fragment", p)
        # should fail: stage is vertex
        check(False, "wrong stage manifest accepted")
    except tool.FixtureError:
        check(True, "wrong stage manifest rejected")

    # Self-consistent metallib manifest with wrong embedded AIR hash rejected.
    mdir = bdir / "mtlb"
    mdir.mkdir(exist_ok=True)
    mtlb = b"MTLB" + b"\x00" * 16 + wrap_bytes + b"\x22" * 8
    (mdir / "vertex.metal").write_bytes(desc["stages"]["vertex"]["source_bytes"])
    (mdir / "vertex.air").write_bytes(wrap_bytes)
    (mdir / "vertex.metallib").write_bytes(mtlb)
    mm = build_stage_manifest(tool, desc, "vertex", wrap_bytes)
    mm["artifact"] = {
        "file": "vertex.metallib",
        "container": tool.load_2j().CONTAINER_METALLIB,
        "bytes": len(mtlb), "sha256": tool.sha256_hex(mtlb),
        "blob_index": 0,
    }
    mtlb_blob = tool.load_2j().classify_container(mtlb)["blobs"][0]
    for k in ("blob_offset", "blob_bytes", "blob_sha256",
              "air_offset", "air_bytes", "air_sha256"):
        mm["artifact"][k] = mtlb_blob[k]
    mm["container_build"] = {"argv": tool.CANONICAL_METALLIB_ARGV +
                             ["vertex.air", "-o", "vertex.metallib"]}
    (mdir / "ok.json").write_text(json.dumps(mm), encoding="utf-8")
    meta_m = tool.load_static_stage_manifest(samples, desc, "vertex", mdir / "ok.json")
    check_eq(meta_m["container"], tool.load_2j().CONTAINER_METALLIB,
             "metallib manifest classified")
    bad_m = copy.deepcopy(mm)
    bad_m["artifact"]["air_sha256"] = "4" * 64
    (mdir / "bad.json").write_text(json.dumps(bad_m), encoding="utf-8")
    try:
        tool.load_static_stage_manifest(samples, desc, "vertex", mdir / "bad.json")
        check(False, "metallib embedded AIR hash mismatch not rejected")
    except tool.FixtureError:
        check(True, "metallib embedded AIR hash mismatch rejected")


def test_generate_and_accept_unavailable(tool, samples, tmp: pathlib.Path,
                                         fixtures: dict[str, bytes]) -> None:
    metal_avail, _ = probe_local_metal()
    out_dir = tmp / "gen-unavailable"
    proc = run([sys.executable, "-B", str(TOOL), "generate", "--out-dir", str(out_dir)])
    if not metal_avail:
        check_eq(proc.returncode, 2, "generate exit without Metal")
        check("UNAVAILABLE" in proc.stdout, "generate reports UNAVAILABLE")
        check(not out_dir.exists() or not any(out_dir.rglob("*.air")),
              "generate must not create AIR without Metal")
        check(not out_dir.exists() or not any(out_dir.rglob("*.manifest.json")),
              "generate must not create manifests without Metal")
    else:
        check_eq(proc.returncode, 0, "generate exit with Metal")
        check(out_dir.is_dir(), "generate creates output with Metal")

    bdir = write_bundle(tool, samples, tmp, "constant",
                        fixtures["vs_const"], fixtures["ps_const"])
    proc = run([sys.executable, "-B", str(TOOL), "accept", "--sample", "constant",
                "--bundle", str(bdir)])
    if not metal_avail:
        check_eq(proc.returncode, 2, "accept exit without Metal on static-valid stand-in")
        check("UNAVAILABLE" in proc.stdout, "accept reports UNAVAILABLE without Metal")
    else:
        check_eq(proc.returncode, 3, "accept rejects fabricated stand-in with Metal")
        check("REJECT" in proc.stdout, "fabricated stand-in rejected with Metal")
    check("ACCEPTED:" not in proc.stdout, "hand-authored stand-in must never be ACCEPTED")
    check("EVIDENCE_ITEM329_C" not in proc.stdout and "EVIDENCE_ITEM329_OBJC" not in proc.stdout,
          "stand-in accept must emit no verifier evidence")

    proc = run([sys.executable, "-B", str(TOOL), "accept", "--sample", "constant",
                "--bundle", str(tmp / "does-not-exist")])
    check_eq(proc.returncode, 2, "accept with no bundle input is UNAVAILABLE")
    check("UNAVAILABLE" in proc.stdout, "accept no-input reports UNAVAILABLE")

    env = {k: v for k, v in os.environ.items() if k != "MESA_DIR"}
    proc = run([sys.executable, "-B", str(TOOL), "validate", "--sample", "constant",
                "--bundle", str(bdir)], env=env)
    check_eq(proc.returncode, 2, "validate without Mesa is UNAVAILABLE")
    check("UNAVAILABLE" in proc.stdout, "validate without Mesa reports UNAVAILABLE")


def test_import(tool, samples, tmp: pathlib.Path, fixtures: dict[str, bytes]) -> None:
    bdir = write_bundle(tool, samples, tmp, "constant",
                        fixtures["vs_const"], fixtures["ps_const"])
    out_root = tmp / "imported"
    proc = run([sys.executable, "-B", str(TOOL), "import", "--sample", "constant",
                "--bundle", str(bdir), "--out-dir", str(out_root), "--json"])
    check_eq(proc.returncode, 0, f"valid static stand-in bundle import failed: {proc.stdout}")
    try:
        payload = json.loads(proc.stdout)
    except json.JSONDecodeError:
        payload = {}
    check_eq(payload.get("status"), "imported-unverified", "import status label")
    check_eq(payload.get("compiler_verified"), False, "import compiler_verified false")
    check_eq(payload.get("real_air_acceptance"), False, "import real_air_acceptance false")
    check("ACCEPTED" not in proc.stdout, "import must not print ACCEPTED")
    receipt = out_root / "constant" / "import_receipt.json"
    check(receipt.is_file(), "import receipt written")
    if receipt.is_file():
        rec = json.loads(receipt.read_text(encoding="utf-8"))
        check_eq(rec.get("schema"), tool.RECEIPT_SCHEMA, "receipt schema")
        check_eq(rec.get("status"), "imported-unverified", "receipt status")
        check_eq(rec.get("compiler_verified"), False, "receipt compiler flag")
        check_eq(rec.get("real_air_acceptance"), False, "receipt real acceptance flag")

    # Import negatives: wrong stage, truncated container, bad source hash.
    bad = tmp / "import-bad"
    shutil.copytree(bdir, bad)
    shutil.copy2(bad / "vertex.air", bad / "fragment.air")
    proc = run([sys.executable, "-B", str(TOOL), "import", "--sample", "constant",
                "--bundle", str(bad), "--out-dir", str(out_root)])
    check_eq(proc.returncode, 3, "import wrong stage rejected")
    check("REJECTED" in proc.stdout, "import wrong stage output")

    bad2 = tmp / "import-bad2"
    shutil.copytree(bdir, bad2)
    m = json.loads((bad2 / tool.STAGE_MANIFEST["vertex"]).read_text(encoding="utf-8"))
    m["source"]["sha256"] = "0" * 64
    (bad2 / tool.STAGE_MANIFEST["vertex"]).write_text(json.dumps(m), encoding="utf-8")
    proc = run([sys.executable, "-B", str(TOOL), "import", "--sample", "constant",
                "--bundle", str(bad2), "--out-dir", str(out_root)])
    check_eq(proc.returncode, 3, "import bad source hash rejected")


def test_c_harness(tool, tmp: pathlib.Path, fixtures: dict[str, bytes]) -> None:
    cc = os.environ.get("CC", "cc")
    work = tmp / "c-harness"
    try:
        binary = tool.build_c_verifier_binary(work, cc)
    except Exception as exc:
        check(False, f"C verifier build failed: {exc}")
        return
    check(binary.is_file(), "C verifier binary built")
    try:
        tool.load_2j()._audit_binary_deps(binary, "test C verifier")
        check(True, "C verifier dependency audit clean")
    except Exception as exc:
        check(False, f"C verifier dependency audit failed: {exc}")

    def run_c(mode: str, kind: str, vs: bytes, vs_entry: str, ps: bytes, ps_entry: str):
        root = work / f"run-{mode}-{kind}-{g_checks}"
        root.mkdir(parents=True, exist_ok=True)
        vsf = root / "vs.air"
        psf = root / "ps.air"
        vsf.write_bytes(vs)
        psf.write_bytes(ps)
        benv = tool._clean_env({
            "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME": str(work), "TMPDIR": str(work),
            "ASAN_OPTIONS": "detect_leaks=0",
        })
        return run([str(binary), mode, kind, str(vsf), vs_entry, str(psf), ps_entry,
                    str(root / "work"), str(work / "missing_libnullarc_air_nir.dylib")],
                   env=benv)

    # Truncated raw bitcode fails closed with structured first incompatibility.
    trunc = fixtures["vs_vbo"][:100]
    proc = run_c("refuse", "truncated", trunc, "item329_vs_vbo",
                 fixtures["ps_vbo"], "item329_ps_vbo")
    check_eq(proc.returncode, 0, "C verifier refuses truncated AIR")
    check("FIRST_INCOMPATIBILITY" in proc.stdout, "truncated reports FIRST_INCOMPATIBILITY")
    check("refused=1" in proc.stdout, "truncated refusal evidence")
    check("semantics=ok" not in proc.stdout, "truncated must not claim semantics ok")

    # Unsupported instruction semantics (i32 GEP stride) fails closed.
    proc = run_c("refuse", "unsupported-semantics", fixtures["vs_unsupported"],
                 "item329_vs_color", fixtures["ps_unsupported"], "item329_ps_interp")
    check_eq(proc.returncode, 0, "C verifier refuses unsupported semantics")
    check("FIRST_INCOMPATIBILITY" in proc.stdout, "unsupported reports FIRST_INCOMPATIBILITY")
    check("refused=1" in proc.stdout, "unsupported refusal evidence")
    check("semantics=ok" not in proc.stdout, "unsupported must not claim semantics ok")

    # Invalid/wrong stage or truncated input must fail without frontend load.
    proc = run_c("expect-unsupported", "color_interp", fixtures["vs_unsupported"],
                 "item329_vs_color", fixtures["ps_unsupported"], "item329_ps_interp")
    check_eq(proc.returncode, 0, "expect-unsupported refuses unsupported fixture")
    check("FIRST_INCOMPATIBILITY" in proc.stdout, "expect-unsupported records incompatibility")
    check("first_incompatibility_recorded=1" in proc.stdout, "expect-unsupported marker")

    # Supported run without real frontend must fail closed, never produce evidence.
    proc = run_c("supported", "constant", fixtures["vs_const"], "item329_vs_const",
                 fixtures["ps_const"], "item329_ps_const")
    check(proc.returncode != 0, "supported run without frontend must fail")
    check("EVIDENCE_ITEM329_C" not in proc.stdout or "semantics=ok" not in proc.stdout,
          "supported run without frontend must not emit success evidence")
    check("REFUSED" in proc.stdout or "FIRST_INCOMPATIBILITY" in proc.stdout,
          "supported run without frontend reports refusal")
    print("  C verifier: build + truncated/unsupported/no-frontend fail-closed: ok")


def test_objc_harness_syntax(tool, tmp: pathlib.Path) -> None:
    vk = tool.load_2j()._find_vulkan_headers()
    if vk is None:
        print("  ObjC verifier syntax: SKIP (Vulkan headers not found)")
        return
    clang = shutil.which("clang") or "clang"
    proc = run([
        clang, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
        "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
        "-Wno-unused-function", f"-I{vk}", "-Isrc/nmplugin", "-Itests",
        "-fsyntax-only", str(OBJC_HARNESS),
    ])
    check(proc.returncode == 0, f"ObjC verifier syntax check failed:\n{proc.stdout}")
    if proc.returncode == 0:
        print("  ObjC verifier syntax: ok")


def test_full_offline_validation(tool, samples, tmp: pathlib.Path,
                                 fixtures: dict[str, bytes]) -> None:
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    if not mesa_dir:
        print("  full offline C/Mesa + production ObjC validation: SKIP "
              "(set MESA_DIR to enable)")
        return
    b_constant = write_bundle(tool, samples, tmp, "constant",
                              fixtures["vs_const"], fixtures["ps_const"])
    b_vbo = write_bundle(tool, samples, tmp, "vertex_buffer",
                         fixtures["vs_vbo"], fixtures["ps_vbo"])
    b_interp = write_bundle(tool, samples, tmp, "color_interp",
                            fixtures["vs_unsupported"], fixtures["ps_unsupported"])
    env = dict(os.environ)
    env["MESA_DIR"] = mesa_dir
    results = {}
    for sid, bdir in (("constant", b_constant), ("vertex_buffer", b_vbo),
                      ("color_interp", b_interp)):
        wd = tmp / f"validate-{sid}"
        proc = run([sys.executable, "-B", str(TOOL), "validate", "--sample", sid,
                    "--bundle", str(bdir), "--work-dir", str(wd), "--json"], env=env)
        check_eq(proc.returncode, 0,
                 f"full offline validate {sid} rc:\n{proc.stdout[-3000:]}")
        try:
            payload = json.loads(proc.stdout)
        except json.JSONDecodeError as exc:
            check(False, f"validate {sid} JSON invalid: {exc}: {proc.stdout[:500]}")
            continue
        results[sid] = payload
        check_eq(payload.get("compiler_verified"), False, f"{sid} offline compiler_verified")
        check_eq(payload.get("real_air_acceptance"), False, f"{sid} offline real_air_acceptance")
        check("ACCEPTED" not in proc.stdout and "genuine Apple AIR verified" not in proc.stdout,
              f"{sid} validate must not claim real-AIR acceptance")
        if sid == "color_interp":
            check_eq(payload.get("status"), "offline-first-incompatibility-recorded",
                     "color_interp status")
            inc = payload.get("first_incompatibility") or {}
            check_eq(inc.get("stage"), "vertex", "color_interp first incompatibility stage")
            check(str(inc.get("guard_reason") or inc.get("decode_status")) != "",
                  "color_interp first incompatibility recorded")
            check("first_incompatibility_recorded=1" in
                  payload["stages"]["strict_c"]["output"], "color_interp C refusal marker")
            check("declared_unsupported=1" in
                  payload["stages"]["production_objc"]["output"],
                  "color_interp ObjC refusal recorded")
        else:
            check_eq(payload.get("status"), "offline-validated-unverified",
                     f"{sid} status")
            ev = payload.get("evidence") or {}
            if sid == "constant":
                check_eq(ev.get("vs_isa"), "80", "constant VS ISA")
                check_eq(ev.get("ps_isa"), "28", "constant PS ISA")
                check_eq(ev.get("pm4_dwords"), "516", "constant PM4 dwords")
                check_eq(ev.get("binding"), "0", "constant no vertex buffer binding")
            else:
                check_eq(ev.get("vs_isa"), "104", "vbo VS ISA")
                check_eq(ev.get("ps_isa"), "28", "vbo PS ISA")
                check_eq(ev.get("binding"), "1", "vbo binding")
                check_eq(ev.get("vb_required"), "48", "vbo required bytes")
                check_eq(ev.get("pm4_dwords"), "520", "vbo PM4 dwords")
            check(ev.get("cpu_reference_only") == "1" and
                  ev.get("gpu_pixels_not_proven") == "1",
                  f"{sid} CPU-only evidence flags")
        print(f"  offline validate {sid}: {payload.get('status')} "
              f"eval={payload.get('evidence', {}).get('vs_isa', '-')}/"
              f"{payload.get('evidence', {}).get('ps_isa', '-')}")


def main() -> int:
    audit_sources()
    tool = load_tool()
    samples = tool.load_samples()
    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item329-fixtures-", dir=str(build_root)))
    try:
        test_probe(tool, samples)
        test_container_classifier(tool)
        fixtures = build_fixture_dumpers(tmp, os.environ.get("CC", "cc"))
        for key in fixtures:
            check(fixtures[key][:4] == b"BC\xc0\xde",
                  f"hand-authored stand-in {key} is raw version-2 bitcode")
        test_static_manifest_negatives(tool, samples, tmp, fixtures)
        test_generate_and_accept_unavailable(tool, samples, tmp, fixtures)
        test_import(tool, samples, tmp, fixtures)
        test_c_harness(tool, tmp, fixtures)
        test_objc_harness_syntax(tool, tmp)
        test_full_offline_validation(tool, samples, tmp, fixtures)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if g_failures:
        print(f"test_item329_air_render_fixtures: FAIL ({g_failures} of {g_checks} checks failed)",
              file=sys.stderr)
        return 1
    print(f"test_item329_air_render_fixtures: OK ({g_checks} checks; owned MSL render samples, "
          "2J reuse, static provenance/container/stage/entry/truncation negatives, offline import "
          "unverified labelling, strict C verifier fail-closed; no fake pass, no GPU submission)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
