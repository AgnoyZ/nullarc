#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 324 / AIR 2J: explicit local real Apple AIR compute acceptance entry.

The target is our own single-block uint buffer kernel:

    kernel void item324_add_one(device uint *buf [[buffer(0)]],
                               uint gid [[thread_position_in_grid]]) {
        buf[gid] = buf[gid] + 1u;
    }

This tool never installs a toolchain, never commits or writes binary fixtures,
never decodes bitcode with LLVM and never submits GPU work. It has three
explicit operations:

  probe
      Report whether the local Apple Metal compiler (xcrun --sdk macosx metal)
      and/or a traceable local real AIR artifact are available. No install is
      attempted; missing tooling is reported as UNAVAILABLE (exit 2).

  generate [--out-dir DIR]
      Only when the Apple Metal compiler is installed: compile the original MSL
      above with a recorded, canonical argv into ignored build output and write
      a provenance manifest (source/compile-args/compiler-version/artifact and
      AIR-bitstream SHA-256 fingerprints, plus container classification). If
      the metallib tool is also installed a second manifest is written for the
      MTLB container with the same embedded AIR fingerprint.

  accept --manifest FILE [--artifact FILE] [--mesa-dir DIR] [--mesa-build DIR]
      Explicit local real-artifact acceptance entry. It first validates the
      provenance manifest (schema, expected operation/ABI/bindings, source and
      artifact SHA-256, container vs AIR-bitstream fingerprints) and then
      requires the local Apple Metal compiler to recompile the recorded MSL
      source with the recorded canonical arguments and match the supplied
      artifact's AIR bitstream fingerprint byte-for-byte. A hand-authored
      bitcode fixture, a manifest-only claim, or a container/bitcode mix-up can
      therefore never pass. Only after that does it run:
        1. strict C decode (gateway v3 BUFFER_OPS -> strict compile NVSC v2)
        2. Mesa NIR/ACO via the existing libnullarc_air_nir.dylib build
        3. 2I production Objective-C offline capture (NVMTLDevice.m strict path)
      and cross-checks semantics, ABI, bindings and offline capture evidence.
      No GPU submission is performed; strict commit must refuse it.

Exit codes: 0 accepted/available, 2 unavailable (fail-closed), 3 provenance /
negative rejection, 1 execution failure. All work is CPU-only and offline.
"""
from __future__ import annotations

import argparse
import hashlib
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
ENTRY = "item324_add_one"
MANIFEST_SCHEMA = "nullarc-air-real-compute-manifest/1"
REPORT_SCHEMA = "nullarc-air-real-compute-acceptance/1"
MANIFEST_KIND = "apple-metal-compiler-air"

MSL_SOURCE = """\
#include <metal_stdlib>
using namespace metal;

kernel void item324_add_one(device uint *buf [[buffer(0)]],
                           uint gid [[thread_position_in_grid]]) {
    buf[gid] = buf[gid] + 1u;
}
"""

RAW_MAGIC = b"BC\xc0\xde"
WRAPPER_MAGIC = b"\xde\xc0\x17\x0b"
METALLIB_MAGIC = b"MTLB"

CONTAINER_RAW = "air-bitcode-raw"
CONTAINER_WRAPPER = "air-bitcode-wrapper"
CONTAINER_METALLIB = "metallib"

EXPECTED = {
    "entry": ENTRY,
    "stage": "kernel",
    "binding": 0,
    "access": "read_write",
    "type": "uint",
    "size": 4,
    "align": 4,
    "semantics": "out[i] = in[i] + 1u (u32 wrapping)",
    "inputs": [10, 0xFFFFFFFF, 0, 0x80000000],
    "outputs": [11, 0, 1, 0x80000001],
}

CANONICAL_METAL_ARGV = [
    "xcrun", "--sdk", "macosx", "metal", "-c",
]
CANONICAL_METALLIB_ARGV = [
    "xcrun", "--sdk", "macosx", "metallib",
]

C_HARNESS = ROOT / "tests" / "item324_air_real_accept.c"
OBJC_HARNESS = ROOT / "tests" / "item324_air_objc_accept.m"
FORBIDDEN_C_H = ROOT / "tests" / "test_item318_forbidden_calls.h"
OBJC_FORBIDDEN_H = ROOT / "tests" / "test_item323_objc_forbidden.h"
BUILD_DYLIB = ROOT / "tools" / "stage3_air_nir_poc" / "build_dylib.sh"
PLUGIN_BUILD = ROOT / "src" / "nmplugin" / "build.sh"

C_FRONTEND_SOURCES = (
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

FORBIDDEN_RUNTIME_TOKENS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate",
    "radeon", "Radeon", "turnip", "Turnip",
)
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|air-opt"
)


class ProvenanceError(Exception):
    """Fail-closed provenance, manifest or artifact rejection."""


class UnavailableError(Exception):
    """Required real compiler or real input is unavailable on this host."""


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _u32(data: bytes, off: int) -> int:
    return struct.unpack_from("<I", data, off)[0]


def _parse_wrapper_at(data: bytes, start: int, limit: int) -> dict:
    """Validate one Darwin LLVM bitcode wrapper starting at `start`.

    Mirrors nvmtl_air_decode.c: version 0, offset >= 20, size >= 4, the raw
    AIR magic at offset, and only the bounded zero padding used to align a
    Darwin wrapper to its 16-byte file boundary.
    """
    if start + 20 > limit:
        raise ProvenanceError("wrapper header truncated")
    magic = data[start:start + 4]
    if magic != WRAPPER_MAGIC:
        raise ProvenanceError("wrapper magic mismatch")
    version = _u32(data, start + 4)
    offset = _u32(data, start + 8)
    size = _u32(data, start + 12)
    cpu_type = _u32(data, start + 16)
    if version != 0:
        raise ProvenanceError(f"unsupported wrapper version {version}")
    if offset < 20 or size < 4 or start + offset > limit or size > limit - (start + offset):
        raise ProvenanceError("wrapper bounds invalid")
    total = limit - start
    end = offset + size
    pad = total - end
    if pad and (pad >= 16 or total % 16 != 0 or
                any(data[start + end:limit])):
        raise ProvenanceError("wrapper trailing data")
    air_off = start + offset
    air_bytes = data[air_off:air_off + size]
    if air_bytes[:4] != RAW_MAGIC:
        raise ProvenanceError("wrapper payload is not raw AIR bitcode")
    return {
        "container": CONTAINER_WRAPPER,
        "blob_offset": start,
        "blob_bytes": limit - start,
        "blob_sha256": sha256_hex(data[start:limit]),
        "wrapper_version": version,
        "wrapper_offset": offset,
        "wrapper_size": size,
        "wrapper_cpu_type": cpu_type,
        "air_offset": air_off,
        "air_bytes": size,
        "air_sha256": sha256_hex(air_bytes),
    }


def classify_container(data: bytes) -> dict:
    """Classify container vs AIR bitcode and expose separately hashed parts.

    Returns a dictionary with:
      container: "air-bitcode-raw" | "air-bitcode-wrapper" | "metallib"
      blob_offset/blob_bytes/blob_sha256: the AIR bitcode unit (raw bitstream
          or Darwin wrapper) that strict C decode consumes
      air_offset/air_bytes/air_sha256: the raw LLVM/AIR bitstream itself
      blobs: list of embedded blob descriptors (one for AIR, N for metallib)
    """
    if not data:
        raise ProvenanceError("empty artifact")
    if data[:4] == METALLIB_MAGIC:
        blobs = []
        pos = 0
        while True:
            j = data.find(WRAPPER_MAGIC, pos)
            if j < 0:
                break
            try:
                # A metallib container embeds one or more complete wrapper blobs.
                # Find candidate end from the header; strict parsing checks it.
                if j + 20 > len(data):
                    break
                offset = _u32(data, j + 8)
                size = _u32(data, j + 12)
                end = j + offset + size
                if offset < 20 or size < 4 or end > len(data):
                    pos = j + 1
                    continue
                blob = _parse_wrapper_at(data, j, end)
            except ProvenanceError:
                pos = j + 1
                continue
            blob["index"] = len(blobs)
            blobs.append(blob)
            pos = end
        if not blobs:
            raise ProvenanceError("metallib container has no valid embedded AIR bitcode blob")
        return {
            "container": CONTAINER_METALLIB,
            "container_bytes": len(data),
            "container_sha256": sha256_hex(data),
            "blobs": blobs,
        }
    if data[:4] == RAW_MAGIC:
        blob = {
            "container": CONTAINER_RAW,
            "blob_offset": 0,
            "blob_bytes": len(data),
            "blob_sha256": sha256_hex(data),
            "air_offset": 0,
            "air_bytes": len(data),
            "air_sha256": sha256_hex(data),
        }
        blob["index"] = 0
        return {
            "container": CONTAINER_RAW,
            "container_bytes": len(data),
            "container_sha256": sha256_hex(data),
            "blobs": [blob],
        }
    if data[:4] == WRAPPER_MAGIC:
        blob = _parse_wrapper_at(data, 0, len(data))
        blob["index"] = 0
        return {
            "container": CONTAINER_WRAPPER,
            "container_bytes": len(data),
            "container_sha256": sha256_hex(data),
            "blobs": [blob],
        }
    raise ProvenanceError("unrecognized artifact container magic (not raw AIR, wrapper AIR or MTLB)")


def _select_blob(classified: dict, blob_index: int | None) -> dict:
    blobs = classified["blobs"]
    if blob_index is None:
        if len(blobs) != 1:
            raise ProvenanceError(
                f"metallib container has {len(blobs)} AIR blobs; select an explicit blob_index")
        return blobs[0]
    if not isinstance(blob_index, int) or isinstance(blob_index, bool) or blob_index < 0 or blob_index >= len(blobs):
        raise ProvenanceError(f"blob_index {blob_index!r} out of range for {len(blobs)} blob(s)")
    return blobs[blob_index]


def probe_metal() -> dict:
    """Probe the locally installed Apple Metal compiler without installing anything."""
    out = {
        "metal_available": False,
        "metallib_available": False,
        "metal_path": None,
        "metallib_path": None,
        "metal_version": "",
        "metal_probe_rc": None,
        "metal_probe_output": "",
        "metallib_probe_rc": None,
        "metallib_probe_output": "",
    }
    for tool in ("metal", "metallib"):
        try:
            proc = subprocess.run(
                ["xcrun", "--sdk", "macosx", "--find", tool],
                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20,
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            out[f"{tool}_probe_rc"] = -1
            out[f"{tool}_probe_output"] = str(exc)
            continue
        out[f"{tool}_probe_rc"] = proc.returncode
        out[f"{tool}_probe_output"] = proc.stdout.strip()
        if proc.returncode == 0:
            path = proc.stdout.strip().splitlines()[-1] if proc.stdout.strip() else ""
            out[f"{tool}_available"] = bool(path)
            out[f"{tool}_path"] = path
    if out["metal_available"]:
        try:
            proc = subprocess.run(
                ["xcrun", "--sdk", "macosx", "metal", "--version"],
                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20,
            )
            if proc.returncode == 0:
                out["metal_version"] = proc.stdout.strip()
        except (OSError, subprocess.TimeoutExpired):
            pass
    return out


def _find_workspace_real_artifacts() -> list[str]:
    """List candidate project-local .air/.metallib files without scanning outside ROOT."""
    found: list[str] = []
    tracked = subprocess.run(
        ["git", "-C", str(ROOT), "ls-files"], text=True, stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL, timeout=20,
    )
    names = []
    if tracked.returncode == 0:
        names.extend(tracked.stdout.splitlines())
    generated = ROOT / "build" / "item324-air-real"
    if generated.is_dir():
        for p in sorted(generated.iterdir()):
            if p.suffix in (".air", ".metallib"):
                names.append(str(p.relative_to(ROOT)))
    for rel in names:
        if rel.endswith((".air", ".metallib")):
            path = ROOT / rel
            if path.is_file() and str(rel) not in found:
                found.append(str(rel))
    return found


def probe_payload() -> dict:
    metal = probe_metal()
    candidates = _find_workspace_real_artifacts()
    available = bool(metal["metal_available"])
    return {
        "schema": "nullarc-item324-air-probe/1",
        "entry": ENTRY,
        "target": "uint buffer add_one (in-place read_write, thread_position_in_grid)",
        "metal": metal,
        "metal_available": bool(metal["metal_available"]),
        "metallib_available": bool(metal["metallib_available"]),
        "workspace_real_artifacts": candidates,
        "real_artifact_available": bool(candidates),
        "status": "available" if available else "unavailable",
        "reason": (
            "Apple Metal compiler found; explicit manifest+artifact acceptance can recompile and verify."
            if available else
            "Apple Metal compiler absent (xcrun --sdk macosx --find metal failed); "
            "existing project fixtures are hand-authored, so genuine Apple AIR cannot be "
            "generated or provenance-verified on this host. No toolchain install was attempted."
        ),
    }


def _safe_rel_file(name: object, label: str) -> str:
    if not isinstance(name, str) or not name:
        raise ProvenanceError(f"{label} must be a non-empty relative file name")
    p = pathlib.PurePosixPath(name)
    if p.is_absolute() or len(p.parts) != 1 or p.name in (".", "..") or "\\" in name:
        raise ProvenanceError(f"{label} must be a plain file name in the manifest directory: {name!r}")
    return name


def _expect_hex(value: object, label: str) -> str:
    if not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{64}", value):
        raise ProvenanceError(f"{label} must be a lowercase SHA-256 hex digest")
    return value


def _check_expected(value: object) -> None:
    if not isinstance(value, dict):
        raise ProvenanceError("manifest expected block missing or not an object")
    for key, want in EXPECTED.items():
        if value.get(key) != want:
            raise ProvenanceError(f"manifest expected.{key} must equal {want!r}")


def load_and_check_manifest(manifest_path: str | os.PathLike, artifact_path: str | os.PathLike | None = None) -> dict:
    """Static provenance check: manifest schema, source/artifact hashes and container split.

    This does not invoke the compiler; verify_provenance() additionally requires
    a local Metal compiler recompile match before anything can be accepted.
    """
    mpath = pathlib.Path(manifest_path)
    if not mpath.is_file():
        raise ProvenanceError(f"manifest not found: {mpath}")
    try:
        manifest = json.loads(mpath.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ProvenanceError(f"manifest is not readable JSON: {exc}") from exc
    if not isinstance(manifest, dict):
        raise ProvenanceError("manifest root must be a JSON object")
    if manifest.get("schema") != MANIFEST_SCHEMA:
        raise ProvenanceError(f"manifest schema must be {MANIFEST_SCHEMA!r}")
    if manifest.get("kind") != MANIFEST_KIND:
        raise ProvenanceError(f"manifest kind must be {MANIFEST_KIND!r}")
    if manifest.get("entry") != ENTRY:
        raise ProvenanceError(f"manifest entry must be {ENTRY!r}")
    if manifest.get("stage") != "kernel":
        raise ProvenanceError("manifest stage must be 'kernel'")
    _check_expected(manifest.get("expected"))

    mdir = mpath.resolve().parent
    source = manifest.get("source")
    if not isinstance(source, dict):
        raise ProvenanceError("manifest source block missing")
    source_name = _safe_rel_file(source.get("file"), "source.file")
    source_sha = _expect_hex(source.get("sha256"), "source.sha256")
    source_path = mdir / source_name
    if not source_path.is_file():
        raise ProvenanceError(f"source file not found next to manifest: {source_name}")
    source_bytes = source_path.read_bytes()
    if not source_bytes:
        raise ProvenanceError("source file is empty")
    if source.get("bytes") != len(source_bytes):
        raise ProvenanceError("source byte length does not match manifest")
    if sha256_hex(source_bytes) != source_sha:
        raise ProvenanceError("source SHA-256 does not match manifest")
    if ENTRY.encode("ascii") not in source_bytes:
        raise ProvenanceError(f"source does not mention entry {ENTRY!r}")

    compiler = manifest.get("compiler")
    if not isinstance(compiler, dict):
        raise ProvenanceError("manifest compiler block missing")
    if compiler.get("tool") != "xcrun --sdk macosx metal":
        raise ProvenanceError("manifest compiler.tool must be 'xcrun --sdk macosx metal'")
    if not isinstance(compiler.get("version"), str) or not compiler.get("version"):
        raise ProvenanceError("manifest compiler.version must be recorded")
    if compiler.get("sdk") != "macosx":
        raise ProvenanceError("manifest compiler.sdk must be 'macosx'")

    compile_blk = manifest.get("compile")
    if not isinstance(compile_blk, dict):
        raise ProvenanceError("manifest compile block missing")
    output_air = _safe_rel_file(compile_blk.get("output_air"), "compile.output_air")
    air_sha_out = _expect_hex(compile_blk.get("output_air_sha256"), "compile.output_air_sha256")
    want_argv = CANONICAL_METAL_ARGV + [source_name, "-o", output_air]
    if compile_blk.get("argv") != want_argv:
        raise ProvenanceError(
            "manifest compile.argv must match the canonical Metal compiler invocation "
            f"{want_argv!r}")

    artifact = manifest.get("artifact")
    if not isinstance(artifact, dict):
        raise ProvenanceError("manifest artifact block missing")
    art_name = _safe_rel_file(artifact.get("file"), "artifact.file")
    art_path = mdir / art_name
    if artifact_path is not None:
        given = pathlib.Path(artifact_path).resolve()
        if given != art_path.resolve():
            raise ProvenanceError(
                f"--artifact path does not match manifest artifact.file ({art_path.name})")
    if not art_path.is_file():
        raise ProvenanceError(f"artifact file not found next to manifest: {art_name}")
    art_bytes = art_path.read_bytes()
    if not art_bytes:
        raise ProvenanceError("artifact file is empty")
    if artifact.get("bytes") != len(art_bytes):
        raise ProvenanceError("artifact byte length does not match manifest")
    art_sha = _expect_hex(artifact.get("sha256"), "artifact.sha256")
    if sha256_hex(art_bytes) != art_sha:
        raise ProvenanceError("artifact SHA-256 does not match manifest")

    classified = classify_container(art_bytes)
    if artifact.get("container") != classified["container"]:
        raise ProvenanceError(
            f"manifest container {artifact.get('container')!r} != classified {classified['container']!r}")
    blob_index = artifact.get("blob_index")
    if blob_index is None and classified["container"] == CONTAINER_METALLIB:
        if len(classified["blobs"]) != 1:
            raise ProvenanceError(
                f"metallib container has {len(classified['blobs'])} AIR blobs; manifest must set blob_index")
    blob = _select_blob(classified, blob_index)
    if blob_index is not None and artifact.get("blob_index") != blob["index"]:
        raise ProvenanceError("manifest artifact.blob_index mismatch")
    for key, val, label in (
        ("blob_offset", blob["blob_offset"], "artifact.blob_offset"),
        ("blob_bytes", blob["blob_bytes"], "artifact.blob_bytes"),
        ("blob_sha256", blob["blob_sha256"], "artifact.blob_sha256"),
        ("air_offset", blob["air_offset"], "artifact.air_offset"),
        ("air_bytes", blob["air_bytes"], "artifact.air_bytes"),
        ("air_sha256", blob["air_sha256"], "artifact.air_sha256"),
    ):
        got = artifact.get(key)
        if key.endswith("_sha256"):
            got = _expect_hex(got, label)
        if got != val:
            raise ProvenanceError(f"{label} does not match the classified artifact")

    if classified["container"] in (CONTAINER_RAW, CONTAINER_WRAPPER):
        if blob["blob_sha256"] != air_sha_out:
            raise ProvenanceError(
                "AIR artifact blob fingerprint does not match compile.output_air_sha256")
        if art_sha != air_sha_out:
            raise ProvenanceError(
                "AIR artifact file fingerprint does not match compile.output_air_sha256")
    else:
        # MTLB embeds the exact compiled wrapper/AIR blob; verify the recorded
        # container build command and that the embedded blob is the compiled AIR.
        if blob["blob_sha256"] != air_sha_out:
            raise ProvenanceError(
                "metallib embedded AIR blob fingerprint does not match compile.output_air_sha256")
        cb = manifest.get("container_build")
        if not isinstance(cb, dict):
            raise ProvenanceError("metallib manifest missing container_build block")
        want_mtlb_argv = CANONICAL_METALLIB_ARGV + [output_air, "-o", art_name]
        if cb.get("argv") != want_mtlb_argv:
            raise ProvenanceError(
                f"container_build.argv must match canonical metallib invocation {want_mtlb_argv!r}")

    blob_bytes = art_bytes[blob["blob_offset"]:blob["blob_offset"] + blob["blob_bytes"]]
    air_bytes = art_bytes[blob["air_offset"]:blob["air_offset"] + blob["air_bytes"]]
    return {
        "manifest_path": str(mpath),
        "manifest_dir": str(mdir),
        "manifest": manifest,
        "source_path": str(source_path),
        "source_bytes": source_bytes,
        "artifact_path": str(art_path),
        "artifact_bytes": art_bytes,
        "classified": classified,
        "blob": blob,
        "blob_bytes": blob_bytes,
        "air_bitstream_bytes": air_bytes,
        "blob_index": blob["index"],
        "container": classified["container"],
        "output_air_name": output_air,
        "compiler_version": compiler["version"],
        "source_name": source_name,
    }


def verify_compiler_rebuild(meta: dict, metal: dict | None = None) -> dict:
    """Require the local Apple Metal compiler to recompile and match the AIR bitstream."""
    metal = metal or probe_metal()
    if not metal.get("metal_available"):
        detail = metal.get("metal_probe_output") or "xcrun --sdk macosx --find metal failed"
        raise UnavailableError(
            "UNAVAILABLE: Apple Metal compiler is not installed on this host "
            f"({detail}); cannot recompile the recorded MSL to verify genuine AIR provenance. "
            "No hand-authored fixture is accepted as real AIR and no toolchain install was attempted.")
    cur_version = metal.get("metal_version") or ""
    if cur_version.strip() != meta["compiler_version"].strip():
        raise ProvenanceError(
            "local Apple Metal compiler version does not match manifest compiler.version; "
            "cannot verify provenance")
    with tempfile.TemporaryDirectory(prefix=".item324-recompile-",
                                     dir=meta["manifest_dir"]) as td:
        tdir = pathlib.Path(td)
        out_name = f"{tdir.name}/{meta['output_air_name']}"
        argv = CANONICAL_METAL_ARGV + [meta["source_name"], "-o", out_name]
        try:
            proc = subprocess.run(
                argv, cwd=meta["manifest_dir"], text=True, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, timeout=120,
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise ProvenanceError(f"Apple Metal compiler invocation failed: {exc}") from exc
        out_air = pathlib.Path(meta["manifest_dir"]) / out_name
        if proc.returncode != 0 or not out_air.is_file():
            raise ProvenanceError(
                "Apple Metal compiler did not produce AIR for the recorded source/args: "
                + proc.stdout.strip())
        rebuilt = out_air.read_bytes()
        if not rebuilt:
            raise ProvenanceError("Apple Metal compiler produced empty AIR output")
        rebuilt_sha = sha256_hex(rebuilt)
        if rebuilt_sha != meta["manifest"]["compile"]["output_air_sha256"]:
            raise ProvenanceError(
                "recompiled AIR fingerprint does not match manifest compile.output_air_sha256 "
                "(fabricated/hand-authored provenance rejected)")
        rebuilt_class = classify_container(rebuilt)
        rebuilt_blob = _select_blob(rebuilt_class, None)
        if rebuilt_blob["blob_sha256"] != meta["blob"]["blob_sha256"]:
            raise ProvenanceError(
                "recompiled AIR blob fingerprint does not match the supplied artifact blob "
                "(artifact is not genuine output of the recorded MSL/args)")
        if rebuilt_blob["air_sha256"] != meta["blob"]["air_sha256"]:
            raise ProvenanceError(
                "recompiled AIR bitstream fingerprint does not match the supplied artifact bitstream")
        if meta["container"] in (CONTAINER_RAW, CONTAINER_WRAPPER):
            if rebuilt != meta["blob_bytes"]:
                raise ProvenanceError("recompiled AIR bytes differ from supplied AIR artifact")
        return {
            "verified": True,
            "compiler_version": cur_version.strip(),
            "recompiled_sha256": rebuilt_sha,
            "recompiled_air_sha256": rebuilt_blob["air_sha256"],
            "recompiled_container": rebuilt_class["container"],
        }


def verify_provenance(manifest_path: str | os.PathLike, artifact_path: str | os.PathLike | None = None) -> dict:
    meta = load_and_check_manifest(manifest_path, artifact_path)
    meta["compiler_verification"] = verify_compiler_rebuild(meta)
    return meta


def _clean_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {
        k: v for k, v in os.environ.items()
        if not k.startswith("NVMTL_") and not k.startswith("NULLARC_AIR_")
        and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "AIR_PERFTEST",
                      "RADV_PERFTEST", "ASAN_OPTIONS")
    }
    if extra:
        env.update(extra)
    return env


def _run(cmd, *, env=None, cwd=ROOT, timeout=1800):
    return subprocess.run(
        [str(c) for c in cmd], cwd=str(cwd), env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
    )


def _write_deterministic_wrapper(raw_air: bytes) -> bytes:
    """Wrap raw AIR in the 20-byte Darwin bitcode wrapper production expects."""
    if raw_air[:4] != RAW_MAGIC:
        raise ProvenanceError("cannot wrap non-raw AIR")
    hdr = struct.pack("<IIIII", 0x0B17C0DE, 0, 20, len(raw_air), 0)
    return hdr + raw_air


def build_c_accept_binary(workdir: pathlib.Path, cc: str | None = None) -> pathlib.Path:
    """Compile the CPU-only strict C/Mesa acceptance harness (no Mesa needed to build)."""
    cc = cc or os.environ.get("CC", "cc")
    workdir.mkdir(parents=True, exist_ok=True)
    inc = ["-Isrc/nmplugin"]
    warn = ["-Wall", "-Wextra", "-Werror"]
    san = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]

    def compile_obj(label: str, src: str, extra: list[str]) -> pathlib.Path:
        obj = workdir / f"{label}.o"
        proc = _run([cc, "-std=c11", *warn, *san, *inc, *extra, "-c", src, "-o", str(obj)])
        if proc.returncode != 0:
            raise RuntimeError(f"strict C acceptance object build failed ({label}):\n{proc.stdout}")
        return obj

    gw_obj = compile_obj("acc_gateway", "src/nmplugin/nvmtl_air_gateway.c",
                         ["-include", str(FORBIDDEN_C_H)])
    strict_obj = compile_obj("acc_strict", "src/nmplugin/nvmtl_air_loader_strict.c",
                             ["-include", str(FORBIDDEN_C_H)])
    compile_obj2 = compile_obj("acc_compile", "src/nmplugin/nvmtl_air_strict_compile.c",
                               ["-include", str(FORBIDDEN_C_H)])
    cap_obj = compile_obj("acc_capture", "src/nmplugin/nvmtl_air_compute_capture.c",
                          ["-include", str(FORBIDDEN_C_H)])
    nload_obj = compile_obj("acc_nload", "src/nmplugin/nvmtl_air_nir_loader.c",
                            ["-Ddlopen=test_dlopen", "-Ddlsym=test_dlsym"])
    fe_objs = []
    for src in C_FRONTEND_SOURCES:
        if src == "src/nmplugin/nvmtl_air_nir_loader.c":
            continue
        fe_objs.append(compile_obj("acc_" + pathlib.Path(src).stem, src, []))
    test_obj = compile_obj("acc_harness", str(C_HARNESS), ["-Itests"])
    binary = workdir / "item324_air_real_accept"
    link_cmd = [
        cc, "-std=c11", *san, *inc,
        str(test_obj), str(gw_obj), str(strict_obj), str(compile_obj2),
        str(cap_obj), str(nload_obj), *[str(o) for o in fe_objs],
        "-Wl,-dead_strip", "-o", str(binary),
    ]
    proc = _run(link_cmd)
    if proc.returncode != 0:
        raise RuntimeError(f"strict C acceptance harness link failed:\n{proc.stdout}")
    return binary


def _parse_evidence_line(text: str, prefix: str) -> dict:
    for line in text.splitlines():
        if line.startswith(prefix):
            out = {}
            for tok in line[len(prefix):].split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    out[k] = v
            return out
    return {}


def _find_vulkan_headers() -> pathlib.Path | None:
    cands = [os.environ.get("VULKAN_HEADERS"), os.environ.get("VULKAN_HEADERS_INCLUDE")]
    try:
        cands.append(str(pathlib.Path.home() / "gpu" / "Vulkan-Headers" / "include"))
    except RuntimeError:
        pass
    for c in cands:
        if c and (pathlib.Path(c) / "vulkan" / "vulkan_core.h").is_file():
            return pathlib.Path(c)
    return None


def _audit_binary_deps(binary: pathlib.Path, label: str) -> None:
    proc = _run(["otool", "-L", str(binary)])
    if proc.returncode != 0:
        raise RuntimeError(f"otool -L {label} failed: {proc.stdout.strip()}")
    deps = []
    for line in proc.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            dependency = m.group(1)
            # otool -L lists a dylib's own install name before its linked
            # dependencies. It is an identity, not a loaded dependency.
            if dependency == f"@rpath/{binary.name}":
                continue
            deps.append(dependency)
    if not deps:
        raise RuntimeError(f"otool -L {label} produced no dependencies")
    for dep in deps:
        if dep.startswith("@rpath/libclang_rt."):
            continue
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            raise RuntimeError(f"unexpected {label} dependency {dep!r}")
        for needle in FORBIDDEN_RUNTIME_TOKENS:
            if needle in dep:
                raise RuntimeError(f"forbidden {label} dependency {dep!r} matches {needle!r}")
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = _run([nm, "-u", str(binary)])
    if proc.returncode == 0:
        for line in proc.stdout.splitlines():
            toks = line.split()
            if not toks:
                continue
            sym = toks[-1]
            if sym.startswith("_") and FORBIDDEN_SYMBOL_RE.search(sym):
                raise RuntimeError(f"forbidden {label} undefined symbol {sym!r}")


def build_objc_accept_binary(workdir: pathlib.Path, vk: pathlib.Path,
                             cc: str | None = None) -> tuple[pathlib.Path, list[pathlib.Path]]:
    """Compile the 2I production Objective-C offline capture acceptance harness."""
    cc = cc or os.environ.get("CC", "clang")
    workdir.mkdir(parents=True, exist_ok=True)
    objdir = workdir / "plugin_obj"
    objdir.mkdir()
    env = _clean_env({"OUT": str(objdir), "DRIVER_OUT": str(objdir / "NVMTLDriver.acc.new")})
    proc = _run(["sh", str(PLUGIN_BUILD), str(vk)], env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"production build.sh failed:\n{proc.stdout}")
    objs = sorted(objdir.glob("*.o"))
    objs = [p for p in objs if p.name != "nvmtl_air_nir_loader.o"]

    loader_obj = workdir / "nvmtl_air_nir_loader_acc.o"
    proc = _run([cc, "-std=c11", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror", "-O1",
                 "-Isrc/nmplugin", "-include", str(OBJC_FORBIDDEN_H),
                 "-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
                 "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL",
                 "-c", "src/nmplugin/nvmtl_air_nir_loader.c", "-o", str(loader_obj)])
    if proc.returncode != 0:
        raise RuntimeError(f"instrumented native loader build failed:\n{proc.stdout}")

    dev_obj = workdir / "NVMTLDevice_acc.o"
    proc = _run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                 "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                 "-include", str(OBJC_FORBIDDEN_H), f"-I{vk}", "-Isrc/nmplugin",
                 "-c", "src/nmplugin/NVMTLDevice.m", "-o", str(dev_obj)])
    if proc.returncode != 0:
        raise RuntimeError(f"production NVMTLDevice.m object build failed:\n{proc.stdout}")

    test_obj = workdir / "item324_air_objc_accept.o"
    proc = _run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                 "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                 "-Wno-unused-function", f"-I{vk}", "-Isrc/nmplugin", "-Itests",
                 "-c", str(OBJC_HARNESS), "-o", str(test_obj)])
    if proc.returncode != 0:
        raise RuntimeError(f"ObjC acceptance harness object build failed:\n{proc.stdout}")

    binary = workdir / "item324_air_objc_accept"
    cmd = [cc, "-arch", "x86_64", str(test_obj), str(dev_obj), str(loader_obj)]
    cmd += [str(o) for o in objs]
    cmd += ["-framework", "CoreFoundation", "-framework", "Foundation",
            "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal",
            "-lc++", "-o", str(binary)]
    proc = _run(cmd)
    if proc.returncode != 0:
        raise RuntimeError(f"ObjC acceptance harness link failed:\n{proc.stdout}")
    return binary, [binary, loader_obj, dev_obj]


def run_strict_c_stage(blob_bytes: bytes, workdir: pathlib.Path, meta: dict,
                       mesa_dir: str, mesa_build: str) -> dict:
    """Run strict C decode + Mesa NIR/ACO + pure-C pipeline/capture evidence."""
    if not mesa_dir:
        raise UnavailableError(
            "UNAVAILABLE: MESA_DIR is required for the Mesa NIR/ACO acceptance stage")
    mesa = pathlib.Path(mesa_dir)
    build = pathlib.Path(mesa_build) if mesa_build else mesa / "build"
    dylib_dir = workdir / "dylib"
    dylib_dir.mkdir(parents=True, exist_ok=True)
    dylib = dylib_dir / "libnullarc_air_nir.dylib"
    genv = _clean_env({"MESA_DIR": str(mesa), "MESA_BUILD": str(build), "TMPDIR": str(workdir)})
    proc = _run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
    if proc.returncode != 0 or not dylib.is_file():
        raise RuntimeError(f"could not build libnullarc_air_nir.dylib from Mesa {build}:\n{proc.stdout}")
    _audit_binary_deps(dylib, "native frontend dylib")
    audit = _run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                  "--format", "json", "--artifact", f"dylib={dylib}"])
    if audit.returncode != 0:
        raise RuntimeError(f"native frontend dylib dependency audit failed:\n{audit.stdout}")

    binary = build_c_accept_binary(workdir / "c_accept")
    _audit_binary_deps(binary, "strict C acceptance harness")

    air_file = workdir / "accepted_air.blob"
    air_file.write_bytes(blob_bytes)
    run_root = workdir / "c_run"
    run_root.mkdir()
    benv = _clean_env({
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(workdir), "TMPDIR": str(workdir),
        "ASAN_OPTIONS": "detect_leaks=0",
        "NVMTL_AIR_NIR_CACHE": "0",
        "NVMTL_AIR_COMPILER_FC": "0",
    })
    proc = _run([str(binary), str(air_file), ENTRY, str(run_root), str(dylib)], env=benv)
    if proc.returncode != 0:
        raise RuntimeError(
            f"strict C/Mesa acceptance stage refused the real artifact:\n{proc.stdout}")
    ev = _parse_evidence_line(proc.stdout, "EVIDENCE_ITEM324_C ")
    if not ev:
        raise RuntimeError(f"strict C/Mesa acceptance stage produced no evidence:\n{proc.stdout}")
    if "semantics=ok" not in proc.stdout:
        raise RuntimeError(f"strict C/Mesa semantic check missing:\n{proc.stdout}")
    return {
        "dylib": str(dylib),
        "dylib_sha256": sha256_hex(dylib.read_bytes()),
        "mesa_dir": str(mesa),
        "mesa_build": str(build),
        "evidence": ev,
        "output": proc.stdout.strip(),
    }


def run_objc_stage(meta: dict, workdir: pathlib.Path, dylib_path: str) -> dict:
    """Run 2I production Objective-C offline capture with the real artifact."""
    if sys.platform != "darwin":
        raise UnavailableError("UNAVAILABLE: production Objective-C offline capture requires macOS")
    vk = _find_vulkan_headers()
    if vk is None:
        raise UnavailableError(
            "UNAVAILABLE: Vulkan headers not found (set VULKAN_HEADERS) for the production ObjC build")
    binary, _audit_objs = build_objc_accept_binary(workdir / "objc_accept", vk)
    _audit_binary_deps(binary, "production ObjC acceptance binary")

    objc_artifact = pathlib.Path(meta["artifact_path"])
    derived_wrapper = False
    if meta["container"] == CONTAINER_RAW:
        # Production newLibraryWithData expects a Darwin wrapper/container; wrap
        # the verified raw AIR deterministically without changing AIR bytes.
        wrapper_bytes = _write_deterministic_wrapper(meta["blob_bytes"])
        objc_artifact = workdir / "derived_air_wrapper.air"
        objc_artifact.write_bytes(wrapper_bytes)
        derived_wrapper = True
    elif meta["container"] == CONTAINER_METALLIB:
        # Pass the original container; production extracts the embedded wrapper blob.
        pass

    run_root = workdir / "objc_run"
    run_root.mkdir()
    log_path = run_root / "nvmtl.log"
    benv = _clean_env({
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(workdir), "TMPDIR": str(workdir),
        "NVMTL_LOG_PATH": str(log_path),
    })
    proc = _run([str(binary), str(run_root), str(objc_artifact), dylib_path, ENTRY], env=benv)
    if proc.returncode != 0 or "item324_air_objc_accept: PASS" not in proc.stdout:
        raise RuntimeError(
            f"2I production Objective-C offline capture refused the real artifact:\n{proc.stdout}")
    log_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
    for bad in ("dlopen(libnvmtl_translate", "libLLVM", "air-opt:"):
        if bad in log_text:
            raise RuntimeError(f"production log shows forbidden fallback token {bad!r}")
    ev = _parse_evidence_line(proc.stdout, "EVIDENCE_ITEM324_OBJC ")
    if not ev:
        raise RuntimeError(f"ObjC acceptance stage produced no evidence:\n{proc.stdout}")
    return {
        "objc_artifact": str(objc_artifact),
        "derived_deterministic_wrapper": derived_wrapper,
        "objc_artifact_sha256": sha256_hex(objc_artifact.read_bytes()),
        "evidence": ev,
        "output": proc.stdout.strip(),
    }


def compare_evidence(c_ev: dict, objc_ev: dict) -> None:
    keys = ("isa_bytes", "fnv1a", "pm4_dwords", "user_sgprs", "binding",
            "access", "flags", "tg", "required")
    for key in keys:
        if key not in c_ev or key not in objc_ev:
            raise RuntimeError(f"evidence missing key {key!r} (C={c_ev.get(key)} ObjC={objc_ev.get(key)})")
        if c_ev[key] != objc_ev[key]:
            raise RuntimeError(
                f"strict C/Mesa vs ObjC offline capture evidence mismatch for {key}: "
                f"C={c_ev[key]} ObjC={objc_ev[key]}")
    if c_ev.get("binding") != "0" or c_ev.get("access") != "3":
        raise RuntimeError(f"unexpected buffer ABI evidence: binding={c_ev.get('binding')} access={c_ev.get('access')}")
    if c_ev.get("required") != "256":
        raise RuntimeError(f"unexpected required bytes {c_ev.get('required')} (want 256 for 64x1x1 uint)")


def cmd_probe(args: argparse.Namespace) -> int:
    payload = probe_payload()
    if args.json:
        print(json.dumps(payload, indent=2, sort_keys=True))
    else:
        metal = payload["metal"]
        print(f"item324_air_real_accept: entry={ENTRY}")
        print(f"  metal_available={payload['metal_available']} "
              f"(rc={metal.get('metal_probe_rc')}: {metal.get('metal_probe_output')})")
        print(f"  metallib_available={payload['metallib_available']} "
              f"(rc={metal.get('metallib_probe_rc')}: {metal.get('metallib_probe_output')})")
        print(f"  workspace_real_artifacts={payload['workspace_real_artifacts']}")
        print(f"  status={payload['status'].upper()}: {payload['reason']}")
    if payload["metal_available"]:
        return 0
    if not args.json:
        print("item324_air_real_accept: UNAVAILABLE: no local Apple Metal compiler; "
              "genuine Apple AIR acceptance is unavailable on this host", file=sys.stderr)
    return 2


def _build_manifest(out_dir: pathlib.Path, source_name: str, air_name: str,
                    artifact_name: str, compile_argv: list[str],
                    container_build: dict | None, metal_version: str) -> dict:
    source_bytes = (out_dir / source_name).read_bytes()
    artifact_bytes = (out_dir / artifact_name).read_bytes()
    classified = classify_container(artifact_bytes)
    if len(classified["blobs"]) != 1:
        raise ProvenanceError(
            f"generated {artifact_name} has {len(classified['blobs'])} AIR blobs; expected exactly one")
    blob = classified["blobs"][0]
    air_file = out_dir / air_name
    air_file_sha = sha256_hex(air_file.read_bytes())
    manifest = {
        "schema": MANIFEST_SCHEMA,
        "kind": MANIFEST_KIND,
        "entry": ENTRY,
        "stage": "kernel",
        "source": {
            "file": source_name,
            "bytes": len(source_bytes),
            "sha256": sha256_hex(source_bytes),
        },
        "compiler": {
            "tool": "xcrun --sdk macosx metal",
            "version": metal_version,
            "sdk": "macosx",
        },
        "compile": {
            "argv": compile_argv,
            "output_air": air_name,
            "output_air_sha256": air_file_sha,
        },
        "artifact": {
            "file": artifact_name,
            "container": classified["container"],
            "bytes": len(artifact_bytes),
            "sha256": sha256_hex(artifact_bytes),
            "blob_offset": blob["blob_offset"],
            "blob_bytes": blob["blob_bytes"],
            "blob_sha256": blob["blob_sha256"],
            "air_offset": blob["air_offset"],
            "air_bytes": blob["air_bytes"],
            "air_sha256": blob["air_sha256"],
        },
        "expected": EXPECTED,
    }
    if classified["container"] == CONTAINER_METALLIB:
        manifest["artifact"]["blob_index"] = blob["index"]
        manifest["container_build"] = container_build
    return manifest


def cmd_generate(args: argparse.Namespace) -> int:
    metal = probe_metal()
    if not metal.get("metal_available"):
        print("item324_air_real_accept: UNAVAILABLE: Apple Metal compiler is not installed "
              f"({metal.get('metal_probe_output')}); cannot generate genuine AIR. No install attempted.",
              file=sys.stderr)
        return 2
    out_dir = pathlib.Path(args.out_dir or (ROOT / "build" / "item324-air-real"))
    if not out_dir.is_absolute():
        out_dir = (ROOT / out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    source_name = f"{ENTRY}.metal"
    air_name = f"{ENTRY}.air"
    (out_dir / source_name).write_text(MSL_SOURCE, encoding="utf-8")
    argv = CANONICAL_METAL_ARGV + [source_name, "-o", air_name]
    proc = _run(argv, cwd=out_dir)
    if proc.returncode != 0 or not (out_dir / air_name).is_file():
        print(f"item324_air_real_accept: FAIL: Metal compile failed:\n{proc.stdout}", file=sys.stderr)
        return 1
    version = metal.get("metal_version") or ""
    manifests = []
    air_manifest = _build_manifest(out_dir, source_name, air_name, air_name,
                                   argv, None, version)
    air_manifest_path = out_dir / f"{air_name}.manifest.json"
    air_manifest_path.write_text(json.dumps(air_manifest, indent=2, sort_keys=True) + "\n",
                                 encoding="utf-8")
    manifests.append(str(air_manifest_path))
    if metal.get("metallib_available"):
        mtlb_name = f"{ENTRY}.metallib"
        mtlb_argv = CANONICAL_METALLIB_ARGV + [air_name, "-o", mtlb_name]
        proc = _run(mtlb_argv, cwd=out_dir)
        if proc.returncode == 0 and (out_dir / mtlb_name).is_file():
            mtlb_manifest = _build_manifest(
                out_dir, source_name, air_name, mtlb_name, argv,
                {"argv": mtlb_argv}, version)
            mtlb_manifest_path = out_dir / f"{mtlb_name}.manifest.json"
            mtlb_manifest_path.write_text(json.dumps(mtlb_manifest, indent=2, sort_keys=True) + "\n",
                                          encoding="utf-8")
            manifests.append(str(mtlb_manifest_path))
    print(json.dumps({
        "status": "generated",
        "entry": ENTRY,
        "out_dir": str(out_dir),
        "manifests": manifests,
        "source_sha256": air_manifest["source"]["sha256"],
        "air_artifact_sha256": air_manifest["artifact"]["sha256"],
        "air_bitstream_sha256": air_manifest["artifact"]["air_sha256"],
        "container": air_manifest["artifact"]["container"],
        "compile_argv": argv,
    }, indent=2, sort_keys=True))
    return 0


def cmd_accept(args: argparse.Namespace) -> int:
    try:
        meta = verify_provenance(args.manifest, args.artifact)
    except UnavailableError as exc:
        print(f"item324_air_real_accept: {exc}", file=sys.stderr)
        print("item324_air_real_accept: UNAVAILABLE (acceptance NOT passed; no hand-authored fallback)",
              file=sys.stderr)
        return 2
    except ProvenanceError as exc:
        print(f"item324_air_real_accept: REJECT: {exc}", file=sys.stderr)
        print("item324_air_real_accept: REJECTED (provenance/negative check failed)",
              file=sys.stderr)
        return 3

    manifest = meta["manifest"]
    report = {
        "schema": REPORT_SCHEMA,
        "status": "accepted",
        "entry": ENTRY,
        "provenance": {
            "manifest": meta["manifest_path"],
            "artifact": meta["artifact_path"],
            "container": meta["container"],
            "artifact_sha256": manifest["artifact"]["sha256"],
            "blob_offset": meta["blob"]["blob_offset"],
            "blob_bytes": meta["blob"]["blob_bytes"],
            "blob_sha256": meta["blob"]["blob_sha256"],
            "air_offset": meta["blob"]["air_offset"],
            "air_bytes": meta["blob"]["air_bytes"],
            "air_sha256": meta["blob"]["air_sha256"],
            "source_sha256": manifest["source"]["sha256"],
            "compile_argv": manifest["compile"]["argv"],
            "compiler": manifest["compiler"],
            "compiler_verification": meta["compiler_verification"],
        },
        "stages": {},
    }
    workdir = pathlib.Path(args.work_dir or tempfile.mkdtemp(prefix="item324-accept-"))
    workdir.mkdir(parents=True, exist_ok=True)
    try:
        c_stage = run_strict_c_stage(
            meta["blob_bytes"], workdir / "strict_c", meta,
            args.mesa_dir or os.environ.get("MESA_DIR", "").strip(),
            args.mesa_build or os.environ.get("MESA_BUILD", "").strip(),
        )
        report["stages"]["strict_c_decode_and_mesa_nir_aco"] = c_stage
        objc_stage = run_objc_stage(meta, workdir, c_stage["dylib"])
        report["stages"]["production_objc_offline_capture"] = objc_stage
        compare_evidence(c_stage["evidence"], objc_stage["evidence"])
        report["evidence"] = c_stage["evidence"]
        report["work_dir"] = str(workdir)
        if args.json:
            print(json.dumps(report, indent=2, sort_keys=True))
        else:
            print("item324_air_real_accept: ACCEPTED: genuine Apple AIR verified by local Metal "
                  f"recompile; strict C decode + Mesa NIR/ACO + 2I production ObjC offline capture match "
                  f"(isa_bytes={report['evidence'].get('isa_bytes')} "
                  f"fnv1a={report['evidence'].get('fnv1a')} "
                  f"pm4_dwords={report['evidence'].get('pm4_dwords')})")
            print("item324_air_real_accept: no GPU submission performed")
        return 0
    except UnavailableError as exc:
        print(f"item324_air_real_accept: {exc}", file=sys.stderr)
        print("item324_air_real_accept: UNAVAILABLE (acceptance NOT passed)", file=sys.stderr)
        return 2
    except (RuntimeError, ProvenanceError) as exc:
        print(f"item324_air_real_accept: FAIL: {exc}", file=sys.stderr)
        return 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)

    sp = sub.add_parser("probe", help="report local Metal compiler / real artifact availability")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_probe)

    sg = sub.add_parser("generate", help="compile the recorded MSL with local Apple Metal (if present)")
    sg.add_argument("--out-dir", default="build/item324-air-real")
    sg.set_defaults(func=cmd_generate)

    sa = sub.add_parser("accept", help="accept an explicit local genuine AIR artifact")
    sa.add_argument("--manifest", required=True)
    sa.add_argument("--artifact")
    sa.add_argument("--mesa-dir")
    sa.add_argument("--mesa-build")
    sa.add_argument("--work-dir")
    sa.add_argument("--json", action="store_true")
    sa.set_defaults(func=cmd_accept)

    args = ap.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
