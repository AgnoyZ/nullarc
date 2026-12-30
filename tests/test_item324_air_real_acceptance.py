#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 324 / AIR 2J real Apple AIR compute acceptance-entry runner.

Always hermetic and CPU-only:
  * audits the explicit local real-artifact acceptance entry, provenance schema,
    container-vs-AIR-bitcode split (raw / Darwin wrapper / MTLB), strict C/Mesa
    harness and 2I production Objective-C offline-capture harness wiring;
  * probes the local Apple Metal compiler honestly and reports UNAVAILABLE when
    it is absent (no install, no hand-authored fixture fallback);
  * tests negative provenance/container cases with the existing Item 323
    hand-authored fixture, showing a self-consistent fake manifest never passes;
  * compiles the real strict C acceptance harness under ASan/UBSan and verifies
    malformed-artifact fail-closed refusal (no fake positive run);
  * optionally syntax-checks the Objective-C acceptance harness when headers
    are available.

No genuine Apple AIR is generated, decoded or claimed without real input; a
positive acceptance only ever runs through tools/item324_air_real_accept.py
accept with a manifest+artifact recompiled by the local Apple Metal compiler.

Run with `nice -n 15 python3 -B tests/test_item324_air_real_acceptance.py`.
"""
from __future__ import annotations

import copy
import importlib.util
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools" / "item324_air_real_accept.py"
C_HARNESS = ROOT / "tests" / "item324_air_real_accept.c"
OBJC_HARNESS = ROOT / "tests" / "item324_air_objc_accept.m"
FIXTURE_H = ROOT / "tests" / "item323_air_fixture.h"
DOC = ROOT / "docs" / "item324-air-real-compute-acceptance.md"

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


def run(cmd, *, env=None, cwd=ROOT, timeout=1800):
    return subprocess.run(
        [str(c) for c in cmd], cwd=str(cwd), env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
    )


def load_tool():
    spec = importlib.util.spec_from_file_location("item324_air_real_accept", TOOL)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def audit_sources() -> None:
    tool = read("tools/item324_air_real_accept.py")
    c_src = read("tests/item324_air_real_accept.c")
    objc_src = read("tests/item324_air_objc_accept.m")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    forbidden_h = read("tests/test_item318_forbidden_calls.h")
    objc_forbidden_h = read("tests/test_item323_objc_forbidden.h")

    for tok in (
        "MANIFEST_SCHEMA = \"nullarc-air-real-compute-manifest/1\"",
        "MANIFEST_KIND = \"apple-metal-compiler-air\"",
        "ENTRY = \"item324_add_one\"",
        "out[i] = in[i] + 1u (u32 wrapping)",
        "CONTAINER_RAW = \"air-bitcode-raw\"",
        "CONTAINER_WRAPPER = \"air-bitcode-wrapper\"",
        "CONTAINER_METALLIB = \"metallib\"",
        "RAW_MAGIC = b\"BC\\xc0\\xde\"",
        "WRAPPER_MAGIC = b\"\\xde\\xc0\\x17\\x0b\"",
        "METALLIB_MAGIC = b\"MTLB\"",
        "CANONICAL_METAL_ARGV = [",
        "\"xcrun\", \"--sdk\", \"macosx\", \"metal\", \"-c\"",
        "probe_metal",
        "verify_compiler_rebuild",
        "recompiled AIR fingerprint does not match manifest",
        "hand-authored",
        "UNAVAILABLE",
        "REJECTED",
        "stage3_air_nir_poc",
        "build_dylib.sh",
        "item324_air_real_accept.c",
        "item324_air_objc_accept.m",
        "compare_evidence",
        "no GPU submission performed",
    ):
        check(tok in tool, f"acceptance tool missing token {tok!r}")

    for tok in (
        "#include \"nvmtl_air_strict_compile.h\"",
        "#include \"nvmtl_air_compute_capture.h\"",
        "nvmtl_air_strict_compile_expected(",
        "nvmtl_air_strict_compile_serialize(",
        "NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS",
        "nvmtl_air_decode_semantic_ex(air, air_size, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        "nvmtl_air_compute_pipeline_create(",
        "nvmtl_air_compute_capture_bind_buffer(",
        "nvmtl_air_compute_capture_dispatch(",
        "nvmtl_air_compute_capture_validate(",
        "nvmtl_air_compute_capture_dispatch_record(",
        "NVMTL_PM4_OK",
        "0xBFB00000u",
        "EVIDENCE_ITEM324_C",
        "semantics=ok",
        "test_dlopen",
        "g_forbidden_calls",
        "libnullarc_air_nir.dylib",
    ):
        check(tok in c_src, f"strict C acceptance harness missing token {tok!r}")
    c_code = strip_c_comments(c_src)
    check("nvmtl_vk_" not in c_code, "C acceptance harness must not call Vulkan")
    check("LLVMParseBitcodeInContext2(" not in c_code.replace(
        "nvmtl_test_forbidden_LLVMParseBitcodeInContext2(", ""),
        "C acceptance harness must not call LLVM directly")

    for tok in (
        "#include \"NVMTLObjects.h\"",
        "newLibraryWithData:",
        "newFunctionWithName:",
        "newComputePipelineStateWithFunction:",
        "newBufferWithBytes:",
        "setComputePipelineState:",
        "setBuffer:",
        "dispatchThreadgroups:",
        "endEncoding",
        "commit_expect_refusal",
        "strict AIR offline capture validated",
        "GPU submission disabled in strict mode",
        "EVIDENCE_ITEM324_OBJC",
        "check_no_forbidden_runtime",
        "item323_dlopen",
        "item323_dlsym",
        "item323_posix_spawn",
        "NVMTL_AIR_STRICT",
        "item324_air_objc_accept: %s",
        "nvmtl_air_compute_capture_validate(",
    ):
        check(tok in objc_src, f"ObjC acceptance harness missing token {tok!r}")
    objc_code = strip_c_comments(objc_src)
    check("nvmtl_vk_" not in objc_code, "ObjC acceptance harness must not call Vulkan")
    check("nvmtl_air_strict_" not in objc_code,
          "ObjC acceptance harness must only use production compute capture/NVSC path")

    for tok in ("#define dlopen nvmtl_test_forbidden_dlopen",
                "#define posix_spawn nvmtl_test_forbidden_posix_spawn"):
        check(tok in forbidden_h, f"Item 318 forbidden header missing token {tok!r}")
    for tok in ("#define dlopen item323_dlopen", "#define posix_spawn item323_posix_spawn"):
        check(tok in objc_forbidden_h, f"Item 323 ObjC forbidden header missing token {tok!r}")

    for tok in ("test-item324-air-real-acceptance",
                "tests/test_item324_air_real_acceptance.py"):
        check(tok in makefile, f"Makefile missing Item 324 token {tok!r}")
    check(bool(re.search(r"(?m)^check-wave18c:\s*test-item324-air-real-acceptance\s*$", makefile)),
          "check-wave18c missing Item 324 prerequisite line")
    check("item324-air-real-acceptance" in ci,
          "offline CI catalog missing item324-air-real-acceptance")
    check("\"NVMTL_AIR_STRICT\"" in ci,
          "offline CI STRIPPED_ENV_VARS must keep NVMTL_AIR_STRICT")

    check(DOC.is_file(), "missing docs/item324-air-real-compute-acceptance.md")
    if DOC.is_file():
        doc = read("docs/item324-air-real-compute-acceptance.md")
        for tok in (
            "Item 324", "AIR 2J", "Apple Metal compiler", "xcrun", "unavailable",
            "hand-authored", "provenance", "manifest", "SHA-256", "container",
            "AIR bitcode", "air-bitcode-raw", "air-bitcode-wrapper", "metallib",
            "strict C decode", "Mesa", "NIR/ACO", "2I", "Objective-C",
            "offline capture", "semantics", "ABI", "binding", "negative",
            "UNAVAILABLE", "no GPU submission", "no install", "PR #279",
        ):
            check(tok.lower() in doc.lower(), f"Item 324 doc missing token {tok!r}")

    for rel in ("tools/item324_air_real_accept.py",
                "tests/item324_air_real_accept.c",
                "tests/item324_air_objc_accept.m",
                "tests/test_item324_air_real_acceptance.py",
                "docs/item324-air-real-compute-acceptance.md"):
        text = read(rel)
        for pref in ("/" + "Users" + "/", "/" + "Volumes" + "/"):
            check(pref not in text, f"private absolute path in {rel}")


def probe_local_metal() -> tuple[bool, bool]:
    def found(tool: str) -> bool:
        proc = run(["xcrun", "--sdk", "macosx", "--find", tool])
        return proc.returncode == 0
    return found("metal"), found("metallib")


def make_wrapper(raw_air: bytes) -> bytes:
    import struct
    return struct.pack("<IIIII", 0x0B17C0DE, 0, 20, len(raw_air), 0) + raw_air


def build_fixture_dumper(tmp: pathlib.Path, cc: str) -> pathlib.Path:
    src = tmp / "dump_item323_fixture.c"
    src.write_text(
        "#include <stdio.h>\n#include <string.h>\n"
        "#include \"item323_air_fixture.h\"\n"
        "int main(int argc, char **argv) {\n"
        "  if (argc < 2) return 2;\n"
        "  spec_t s; meta_handles_t h; fixture_t fx;\n"
        "  memset(&s, 0, sizeof s); memset(&h, 0, sizeof h);\n"
        "  make_add_one(&s, &h); build_fixture(&s, &fx);\n"
        "  FILE *f = fopen(argv[1], \"wb\");\n"
        "  if (!f) return 1;\n"
        "  size_t n = fwrite(fx.data, 1u, fx.size, f);\n"
        "  fclose(f);\n"
        "  return n == fx.size ? 0 : 1;\n"
        "}\n",
        encoding="utf-8",
    )
    out = tmp / "dump_item323_fixture"
    proc = run([cc, "-std=c11", "-O1", "-Isrc/nmplugin", "-Itests", str(src), "-o", str(out)])
    check(proc.returncode == 0, f"fixture dumper compile failed: {proc.stdout}")
    check(out.is_file(), "fixture dumper binary missing")
    return out


def build_manifest_dict(tool, mdir: pathlib.Path, source_name: str, artifact_name: str,
                        output_air_name: str, compile_argv: list[str],
                        container_build: dict | None = None,
                        compiler_version: str = "Apple metal test-version 0") -> dict:
    source_bytes = (mdir / source_name).read_bytes()
    art_bytes = (mdir / artifact_name).read_bytes()
    classified = tool.classify_container(art_bytes)
    blob = classified["blobs"][0]
    out_air_sha = tool.sha256_hex((mdir / output_air_name).read_bytes())
    manifest = {
        "schema": tool.MANIFEST_SCHEMA,
        "kind": tool.MANIFEST_KIND,
        "entry": tool.ENTRY,
        "stage": "kernel",
        "source": {"file": source_name, "bytes": len(source_bytes),
                   "sha256": tool.sha256_hex(source_bytes)},
        "compiler": {"tool": "xcrun --sdk macosx metal",
                     "version": compiler_version, "sdk": "macosx"},
        "compile": {"argv": compile_argv, "output_air": output_air_name,
                    "output_air_sha256": out_air_sha},
        "artifact": {
            "file": artifact_name,
            "container": classified["container"],
            "bytes": len(art_bytes),
            "sha256": tool.sha256_hex(art_bytes),
            "blob_offset": blob["blob_offset"],
            "blob_bytes": blob["blob_bytes"],
            "blob_sha256": blob["blob_sha256"],
            "air_offset": blob["air_offset"],
            "air_bytes": blob["air_bytes"],
            "air_sha256": blob["air_sha256"],
        },
        "expected": copy.deepcopy(tool.EXPECTED),
    }
    if classified["container"] == tool.CONTAINER_METALLIB:
        manifest["artifact"]["blob_index"] = blob["index"]
        manifest["container_build"] = container_build
    return manifest


def test_probe(tool) -> None:
    metal_avail, metallib_avail = probe_local_metal()
    proc = run([sys.executable, "-B", str(TOOL), "probe", "--json"])
    try:
        payload = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        check(False, f"probe --json output invalid: {exc}: {proc.stdout}")
        return
    check_eq(payload.get("metal_available"), metal_avail, "probe metal_available truth")
    check_eq(payload.get("metallib_available"), metallib_avail, "probe metallib_available truth")
    check_eq(payload.get("entry"), tool.ENTRY, "probe entry")
    check_eq(payload.get("real_artifact_available"), bool(payload.get("workspace_real_artifacts")),
             "probe workspace real artifacts")
    if not metal_avail:
        check_eq(proc.returncode, 2, "probe exit code when Metal absent")
        check_eq(payload.get("status"), "unavailable", "probe status when Metal absent")
        check("unavailable" in proc.stdout.lower(), "probe must report unavailable")
        check("accepted" not in proc.stdout.lower(), "probe must not claim acceptance")
    else:
        check_eq(proc.returncode, 0, "probe exit code when Metal present")
        check_eq(payload.get("status"), "available", "probe status when Metal present")
    print(f"  probe: metal={metal_avail} metallib={metallib_avail} "
          f"local_real_artifacts={len(payload.get('workspace_real_artifacts') or [])} "
          f"status={payload.get('status')}")


def test_classifier(tool, tmp: pathlib.Path) -> None:
    raw = tool.RAW_MAGIC + b"\x01\x02payload"
    c_raw = tool.classify_container(raw)
    check_eq(c_raw["container"], tool.CONTAINER_RAW, "raw classification")
    check_eq(c_raw["blobs"][0]["air_offset"], 0, "raw air offset")
    check_eq(c_raw["blobs"][0]["air_sha256"], tool.sha256_hex(raw), "raw air hash")
    check_eq(c_raw["blobs"][0]["blob_sha256"], c_raw["blobs"][0]["air_sha256"],
             "raw blob/air hash equal")

    wrapper = make_wrapper(raw)
    c_wrap = tool.classify_container(wrapper)
    check_eq(c_wrap["container"], tool.CONTAINER_WRAPPER, "wrapper classification")
    wb = c_wrap["blobs"][0]
    check_eq(wb["air_offset"], 20, "wrapper air offset")
    check_eq(wb["air_bytes"], len(raw), "wrapper air bytes")
    check_eq(wb["air_sha256"], tool.sha256_hex(raw), "wrapper air hash")
    check_eq(wb["blob_sha256"], tool.sha256_hex(wrapper), "wrapper blob hash")
    check(wb["blob_sha256"] != wb["air_sha256"],
          "wrapper container hash must differ from AIR bitstream hash")

    # Apple aligns Darwin wrapper files to a 16-byte boundary.
    for pad, raw_size in ((4, 8), (8, 4), (12, 16)):
        padded_raw = tool.RAW_MAGIC + bytes(raw_size - 4)
        padded_wrapper = make_wrapper(padded_raw) + bytes(pad)
        check_eq(len(padded_wrapper) % 16, 0, f"{pad}-byte wrapper alignment")
        padded_blob = tool.classify_container(padded_wrapper)["blobs"][0]
        check_eq(padded_blob["blob_bytes"], len(padded_wrapper),
                 f"{pad}-byte padding blob length")
        check_eq(padded_blob["air_bytes"], len(padded_raw),
                 f"{pad}-byte padding AIR length")
        check_eq(padded_blob["air_sha256"], tool.sha256_hex(padded_raw),
                 f"{pad}-byte padding AIR fingerprint")

    fake_mtlb = b"MTLB" + b"\x11" * 12 + wrapper + b"\x22" * 8
    c_mtlb = tool.classify_container(fake_mtlb)
    check_eq(c_mtlb["container"], tool.CONTAINER_METALLIB, "metallib classification")
    check_eq(len(c_mtlb["blobs"]), 1, "metallib single blob")
    mb = c_mtlb["blobs"][0]
    check_eq(mb["blob_offset"], 16, "metallib blob offset")
    check_eq(mb["blob_sha256"], tool.sha256_hex(wrapper), "metallib blob hash")
    check_eq(mb["air_sha256"], tool.sha256_hex(raw), "metallib air hash")
    check_eq(mb["air_offset"], 16 + 20, "metallib air offset")
    check(c_mtlb["container_sha256"] != mb["air_sha256"],
          "metallib container hash must differ from embedded AIR hash")

    two_blobs = b"MTLB" + b"\x00" * 16 + make_wrapper(raw) + b"\x33" * 4 + make_wrapper(raw + b"x")
    c_two = tool.classify_container(two_blobs)
    check_eq(len(c_two["blobs"]), 2, "metallib two blobs classified")
    try:
        tool._select_blob(c_two, None)
        check(False, "ambiguous multi-blob metallib must require blob_index")
    except tool.ProvenanceError:
        check(True, "ambiguous multi-blob metallib rejected")

    for label, bad in (
        ("empty", b""),
        ("junk", b"not-an-air-artifact"),
        ("mtlb-empty", b"MTLB" + b"\x00" * 32),
        ("wrapper-version", b"\xde\xc0\x17\x0b" + (1).to_bytes(4, "little") + (20).to_bytes(4, "little")
            + len(raw).to_bytes(4, "little") + b"\x00" * 4 + raw),
        ("wrapper-trailing", wrapper + b"x"),
        ("wrapper-aligned-nonzero-padding", make_wrapper(tool.RAW_MAGIC + bytes(4)) + b"\x00\x00\x00\x01"),
        ("wrapper-unaligned-zero-padding", wrapper + b"\x00"),
        ("wrapper-oversized-zero-padding", make_wrapper(tool.RAW_MAGIC + bytes(8)) + bytes(16)),
        ("wrapper-bad-offset", b"\xde\xc0\x17\x0b" + (0).to_bytes(4, "little") + (4).to_bytes(4, "little")
            + len(raw).to_bytes(4, "little") + b"\x00" * 4 + raw),
        ("wrapper-payload-not-raw", make_wrapper(b"nope")),
    ):
        try:
            tool.classify_container(bad)
            check(False, f"invalid container {label} was not rejected")
        except tool.ProvenanceError:
            check(True, f"invalid container {label} rejected")
    _ = tmp


def test_c_wrapper_padding(tmp: pathlib.Path) -> None:
    source = ROOT / "tests" / "test_item324_wrapper_padding.c"
    for label, extra_flags in (("normal", []),
                               ("asan-ubsan", ["-fsanitize=address,undefined",
                                                   "-fno-sanitize-recover=all"])):
        binary = tmp / f"wrapper-padding-{label}"
        proc = run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", *extra_flags, "-Isrc/nmplugin", str(source),
                    "src/nmplugin/nvmtl_air_decode.c",
                    "-o", str(binary)])
        check_eq(proc.returncode, 0, f"C wrapper padding {label} compile: {proc.stdout}")
        if proc.returncode == 0:
            env = os.environ.copy()
            if label == "asan-ubsan":
                env["ASAN_OPTIONS"] = "detect_leaks=0"
            check_eq(run([str(binary)], env=env).returncode, 0,
                     f"C wrapper padding {label} positive/negative cases")


def test_manifest_negatives(tool, tmp: pathlib.Path, fixture_bytes: bytes) -> None:
    mdir = tmp / "manifest-neg"
    mdir.mkdir()
    source_name = "item324_add_one.metal"
    art_name = "hand_authored_add_one.air"
    (mdir / source_name).write_text(tool.MSL_SOURCE, encoding="utf-8")
    (mdir / art_name).write_bytes(fixture_bytes)
    argv = tool.CANONICAL_METAL_ARGV + [source_name, "-o", art_name]
    base = build_manifest_dict(tool, mdir, source_name, art_name, art_name, argv)

    # Static self-consistency check passes for a fabricated, self-consistent
    # hand-authored fixture manifest; only the mandatory compiler recompile
    # gate can reject it. Prove that separation explicitly.
    good_path = mdir / "base.manifest.json"
    good_path.write_text(json.dumps(base), encoding="utf-8")
    meta = tool.load_and_check_manifest(good_path)
    check_eq(meta["container"], tool.CONTAINER_RAW, "hand fixture classified raw")
    check(meta["blob_bytes"] == fixture_bytes, "hand fixture blob bytes extracted")

    mutations: list[tuple[str, callable]] = [
        ("schema", lambda m: m.__setitem__("schema", "wrong/1")),
        ("kind", lambda m: m.__setitem__("kind", "hand-authored-air")),
        ("entry", lambda m: m.__setitem__("entry", "item323_add_one")),
        ("stage", lambda m: m.__setitem__("stage", "fragment")),
        ("expected-binding", lambda m: m["expected"].__setitem__("binding", 1)),
        ("expected-semantics", lambda m: m["expected"].__setitem__("semantics", "identity")),
        ("source-file-traversal", lambda m: m["source"].__setitem__("file", "../x.metal")),
        ("source-file-absolute", lambda m: m["source"].__setitem__("file", "/tmp/x.metal")),
        ("source-sha", lambda m: m["source"].__setitem__("sha256", "0" * 64)),
        ("source-bytes", lambda m: m["source"].__setitem__("bytes", 1)),
        ("compiler-tool", lambda m: m["compiler"].__setitem__("tool", "clang")),
        ("compiler-version-empty", lambda m: m["compiler"].__setitem__("version", "")),
        ("compiler-sdk", lambda m: m["compiler"].__setitem__("sdk", "iphoneos")),
        ("compile-argv-extra", lambda m: m["compile"].__setitem__(
            "argv", tool.CANONICAL_METAL_ARGV + ["-O2", source_name, "-o", art_name])),
        ("compile-output-sha", lambda m: m["compile"].__setitem__("output_air_sha256", "1" * 64)),
        ("artifact-file", lambda m: m["artifact"].__setitem__("file", "missing.air")),
        ("artifact-bytes", lambda m: m["artifact"].__setitem__("bytes", 99)),
        ("artifact-sha", lambda m: m["artifact"].__setitem__("sha256", "2" * 64)),
        ("artifact-container", lambda m: m["artifact"].__setitem__("container", tool.CONTAINER_WRAPPER)),
        ("artifact-blob-offset", lambda m: m["artifact"].__setitem__("blob_offset", 1)),
        ("artifact-air-sha", lambda m: m["artifact"].__setitem__("air_sha256", "3" * 64)),
        ("expected-missing", lambda m: m.pop("expected")),
        ("source-missing-block", lambda m: m.pop("source")),
        ("artifact-missing-block", lambda m: m.pop("artifact")),
    ]
    for label, mutate in mutations:
        m = copy.deepcopy(base)
        mutate(m)
        p = mdir / f"bad-{label}.json"
        p.write_text(json.dumps(m), encoding="utf-8")
        try:
            tool.load_and_check_manifest(p)
            check(False, f"manifest mutation {label} was not rejected")
        except tool.ProvenanceError as exc:
            check(True, f"manifest mutation {label} rejected: {exc}")

    # Explicit --artifact path must match the manifest's recorded artifact.
    other = mdir / "other.air"
    other.write_bytes(fixture_bytes + b"x")
    try:
        tool.load_and_check_manifest(good_path, other)
        check(False, "--artifact mismatch was not rejected")
    except tool.ProvenanceError:
        check(True, "--artifact mismatch rejected")

    # Container vs AIR confusion: a valid wrapper artifact declared as raw AIR
    # (or vice versa) must be rejected by the container classification check.
    wrap_name = "hand_wrapped.air"
    wrap_bytes = make_wrapper(fixture_bytes)
    (mdir / wrap_name).write_bytes(wrap_bytes)
    w_argv = tool.CANONICAL_METAL_ARGV + [source_name, "-o", wrap_name]
    w_base = build_manifest_dict(tool, mdir, source_name, wrap_name, wrap_name, w_argv)
    check_eq(w_base["artifact"]["container"], tool.CONTAINER_WRAPPER, "wrapped fixture classification")
    # Build a self-consistent raw manifest by hand to exercise the container mismatch.
    raw_confused = copy.deepcopy(w_base)
    raw_class = tool.classify_container(fixture_bytes)
    raw_blob = raw_class["blobs"][0]
    raw_confused["artifact"].update({
        "container": tool.CONTAINER_RAW,
        "blob_offset": raw_blob["blob_offset"],
        "blob_bytes": raw_blob["blob_bytes"],
        "blob_sha256": raw_blob["blob_sha256"],
        "air_offset": raw_blob["air_offset"],
        "air_bytes": raw_blob["air_bytes"],
        "air_sha256": raw_blob["air_sha256"],
    })
    rc_path = mdir / "raw-confused.json"
    rc_path.write_text(json.dumps(raw_confused), encoding="utf-8")
    try:
        tool.load_and_check_manifest(rc_path)
        check(False, "wrapper-as-raw container confusion was not rejected")
    except tool.ProvenanceError:
        check(True, "wrapper-as-raw container confusion rejected")

    # MTLB container with embedded wrapper must be classified as container, not
    # raw AIR; a metallib manifest with a wrong embedded AIR blob hash fails.
    mtlb_bytes = b"MTLB" + b"\x00" * 16 + wrap_bytes + b"\x00" * 8
    mtlb_name = "hand.metallib"
    (mdir / mtlb_name).write_bytes(mtlb_bytes)
    mtlb_argv = tool.CANONICAL_METALLIB_ARGV + [wrap_name, "-o", mtlb_name]
    mtlb_manifest = build_manifest_dict(
        tool, mdir, source_name, mtlb_name, wrap_name, w_argv,
        container_build={"argv": mtlb_argv})
    check_eq(mtlb_manifest["artifact"]["container"], tool.CONTAINER_METALLIB,
             "metallib container classification")
    check(mtlb_manifest["artifact"]["air_sha256"] != mtlb_manifest["artifact"]["blob_sha256"],
          "metallib AIR bitstream hash must differ from blob/container hash")
    mtlb_path = mdir / "mtlb.manifest.json"
    mtlb_path.write_text(json.dumps(mtlb_manifest), encoding="utf-8")
    meta_m = tool.load_and_check_manifest(mtlb_path)
    check_eq(meta_m["container"], tool.CONTAINER_METALLIB, "metallib manifest accepted statically")
    bad_mtlb = copy.deepcopy(mtlb_manifest)
    bad_mtlb["artifact"]["air_sha256"] = "4" * 64
    bad_mtlb_path = mdir / "mtlb-bad.json"
    bad_mtlb_path.write_text(json.dumps(bad_mtlb), encoding="utf-8")
    try:
        tool.load_and_check_manifest(bad_mtlb_path)
        check(False, "metallib embedded AIR hash mismatch was not rejected")
    except tool.ProvenanceError:
        check(True, "metallib embedded AIR hash mismatch rejected")

    # Full CLI acceptance with the hand-authored fixture and self-consistent
    # manifest must never pass on any host: UNAVAILABLE when the compiler is
    # absent, provenance mismatch if a compiler exists. No acceptance evidence.
    proc = run([sys.executable, "-B", str(TOOL), "accept", "--manifest", str(good_path)])
    out = proc.stdout
    metal_avail, _ = probe_local_metal()
    if not metal_avail:
        check_eq(proc.returncode, 2, "hand-authored accept exit code without Metal")
        check("UNAVAILABLE" in out, "hand-authored accept must report UNAVAILABLE")
    else:
        check_eq(proc.returncode, 3, "hand-authored accept exit code with Metal")
        check("REJECT" in out, "hand-authored accept must be rejected with Metal")
    check("ACCEPTED" not in out, "hand-authored fixture must never be ACCEPTED")
    check("EVIDENCE_ITEM324_C" not in out and "EVIDENCE_ITEM324_OBJC" not in out,
          "hand-authored fixture must never emit acceptance evidence")


def test_generate_unavailable(tool, tmp: pathlib.Path) -> None:
    metal_avail, _ = probe_local_metal()
    out_dir = tmp / "gen-unavailable"
    proc = run([sys.executable, "-B", str(TOOL), "generate", "--out-dir", str(out_dir)])
    if not metal_avail:
        check_eq(proc.returncode, 2, "generate exit code without Metal")
        check("UNAVAILABLE" in proc.stdout, "generate must report UNAVAILABLE without Metal")
        check(not (out_dir / f"{tool.ENTRY}.air").exists(), "generate must not create AIR without Metal")
        check(not (out_dir / f"{tool.ENTRY}.air.manifest.json").exists(),
              "generate must not create manifest without Metal")
    else:
        check_eq(proc.returncode, 0, "generate exit code with Metal")
        check((out_dir / f"{tool.ENTRY}.air.manifest.json").is_file(),
              "generate creates manifest when Metal present")


def test_c_harness_fail_closed(tool, tmp: pathlib.Path) -> None:
    work = tmp / "c-harness"
    try:
        binary = tool.build_c_accept_binary(work)
    except Exception as exc:
        check(False, f"strict C acceptance harness build failed: {exc}")
        return
    check(binary.is_file(), "strict C acceptance harness binary built")
    try:
        tool._audit_binary_deps(binary, "test strict C acceptance harness")
        check(True, "strict C harness dependency audit clean")
    except Exception as exc:
        check(False, f"strict C harness dependency audit failed: {exc}")

    bad_air = work / "malformed.air"
    bad_air.write_bytes(b"not-a-valid-air-artifact")
    root = work / "run-root"
    root.mkdir(parents=True, exist_ok=True)
    env = tool._clean_env({
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(work), "TMPDIR": str(work),
        "ASAN_OPTIONS": "detect_leaks=0",
    })
    proc = run([str(binary), str(bad_air), tool.ENTRY, str(root),
                str(work / "missing_libnullarc_air_nir.dylib")], env=env)
    check(proc.returncode != 0, "strict C harness must refuse malformed AIR")
    check("REFUSED" in proc.stdout, "strict C harness malformed refusal marker missing")
    check("EVIDENCE_ITEM324_C" not in proc.stdout,
          "malformed AIR must not produce acceptance evidence")
    check("semantics=ok" not in proc.stdout, "malformed AIR must not claim semantics ok")
    print(f"  strict C acceptance harness build+negative: {'ok' if proc.returncode != 0 else 'FAIL'}")


def test_objc_harness_syntax(tool, tmp: pathlib.Path) -> None:
    vk = tool._find_vulkan_headers()
    if vk is None:
        print("  ObjC acceptance harness syntax: SKIP (Vulkan headers not found)")
        return
    clang = shutil.which("clang") or "clang"
    proc = run([
        clang, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
        "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
        "-Wno-unused-function", f"-I{vk}", "-Isrc/nmplugin", "-Itests",
        "-fsyntax-only", str(OBJC_HARNESS),
    ])
    check(proc.returncode == 0, f"ObjC acceptance harness syntax check failed:\n{proc.stdout}")
    if proc.returncode == 0:
        print("  ObjC acceptance harness syntax: ok")


def main() -> int:
    audit_sources()
    tool = load_tool()
    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item324-accept-", dir=str(build_root)))
    try:
        test_probe(tool)
        test_classifier(tool, tmp)
        test_c_wrapper_padding(tmp)
        cc = os.environ.get("CC", "cc")
        dumper = build_fixture_dumper(tmp, cc)
        fixture_file = tmp / "hand_authored_add_one.air"
        proc = run([str(dumper), str(fixture_file)])
        check(proc.returncode == 0 and fixture_file.is_file(),
              f"hand-authored fixture dump failed: {proc.stdout}")
        fixture_bytes = fixture_file.read_bytes() if fixture_file.is_file() else b""
        check(fixture_bytes[:4] == tool.RAW_MAGIC, "hand-authored fixture must be raw bitcode")
        test_manifest_negatives(tool, tmp, fixture_bytes)
        test_generate_unavailable(tool, tmp)
        test_c_harness_fail_closed(tool, tmp)
        test_objc_harness_syntax(tool, tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if g_failures:
        print(f"test_item324_air_real_acceptance: FAIL ({g_failures} of {g_checks} checks failed)",
              file=sys.stderr)
        return 1
    print(f"test_item324_air_real_acceptance: OK ({g_checks} checks; explicit real-artifact "
          "acceptance entry/provenance/container split negatives; Metal compiler honestly "
          "reported unavailable here; no hand-authored acceptance, no GPU submission)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
