#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 329: owned MSL render fixtures for the strict native AIR render path.

This tool adds standalone, project-owned MSL samples plus an explicit
probe/generate/import/accept/validate entry for the mainline Item 325/326
(2K/2L) strict render pipeline. It reuses the Item 324 (2J) extraction
mechanisms from tools/item324_air_real_accept.py (Apple Metal probe, raw /
Darwin-wrapper / MTLB container classification, canonical compiler argv,
deterministic wrapper, clean environment and dependency audit helpers).

The Apple Metal toolchain is confined to external fixture generation
(`generate`) and the optional 2J-style local recompile provenance gate in
`accept`; the C verifier (tests/item329_air_render_accept.c), the production
Objective-C verifier (tests/item329_air_render_objc_accept.m) and the
production driver never invoke or depend on the Apple toolchain.  No GPU
submission, no deployment, no system modification and no LLVM, Vulkan,
Turnip, RADV or metal2vulkan dependency is used.

Commands (all CPU-only and offline unless a local Apple Metal toolchain exists
and `generate`/`accept` provenance recompile is explicitly requested):

  probe [--json]
      Report local Apple Metal compiler availability, committed sample ids and
      any local generated/imported fixture bundles. Missing toolchain and no
      real fixture input => UNAVAILABLE (exit 2).

  generate [--sample ID] [--out-dir DIR] [--json]
      Only with a local Apple Metal compiler: compile each committed MSL
      sample stage into ignored build output (`build/item329-air-render/generated`
      by default) with recorded provenance manifests. Never commits binary
      fixtures. Missing toolchain => UNAVAILABLE (exit 2), no files written.

  import --sample ID --bundle DIR [--out-dir DIR] [--json]
      Offline import of an existing project-owned sample fixture bundle
      (artifacts + provenance manifests + MSL source) into ignored local
      storage. Static provenance is checked (schema, committed MSL source
      hash, stage/entry, canonical compile argv, container split, artifact
      hashes) and the bundle is labelled `imported-unverified`: it is NOT an
      acceptance and never claims genuine Apple AIR provenance.

  accept --sample ID --bundle DIR [--mesa-dir DIR] [--mesa-build BUILD]
         [--work-dir DIR] [--json]
      Strict real-AIR acceptance entry. Static provenance checks first, then
      the local Apple Metal compiler must recompile the recorded MSL and match
      the artifact AIR bitstream byte-for-byte (2J provenance gate; missing
      compiler => UNAVAILABLE exit 2). Only then it runs the independent
      strict C/Mesa verifier and the production Objective-C offline-capture
      verifier (Item 325/326 strict entries) and cross-checks evidence. A
      supported sample rejected by the guarded subset records the structured
      first incompatibility and is rejected. Declared-unsupported samples
      must fail closed and record their first incompatibility.

  validate --sample ID --bundle DIR [--mesa-dir DIR] [--mesa-build BUILD]
           [--work-dir DIR] [--json]
      Offline verifier/production validation of an imported bundle WITHOUT
      invoking the Apple toolchain. Static provenance checks still apply.
      This never claims real-AIR acceptance (`real_air_acceptance=false`,
      `compiler_verified=false`) and reports the strict verifier status and
      first incompatibility only.

Exit codes: 0 success/expected, 2 unavailable (fail-closed), 3 rejected
(provenance/container/stage/entry/semantic), 1 execution failure.
"""
from __future__ import annotations

import argparse
import copy
import hashlib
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
ITEM324_TOOL = ROOT / "tools" / "item324_air_real_accept.py"
SAMPLES_DIR = ROOT / "tests" / "item329_air_render_samples"
SAMPLES_JSON = SAMPLES_DIR / "samples.json"
C_HARNESS = ROOT / "tests" / "item329_air_render_accept.c"
OBJC_HARNESS = ROOT / "tests" / "item329_air_render_objc_accept.m"
FORBIDDEN_C_H = ROOT / "tests" / "test_item318_forbidden_calls.h"
OBJC_FORBIDDEN_H = ROOT / "tests" / "test_item323_objc_forbidden.h"
BUILD_DYLIB = ROOT / "tools" / "stage3_air_nir_poc" / "build_dylib.sh"
PLUGIN_BUILD = ROOT / "src" / "nmplugin" / "build.sh"
DEFAULT_OUT_ROOT = ROOT / "build" / "item329-air-render"

SAMPLES_SCHEMA = "nullarc-air-render-samples/1"
MANIFEST_SCHEMA = "nullarc-air-render-fixture-manifest/1"
MANIFEST_KIND = "apple-metal-compiler-air"
REPORT_SCHEMA = "nullarc-air-render-acceptance/1"
SAMPLES_HOST_SCHEMA = "nullarc-air-render-probe/1"
RECEIPT_SCHEMA = "nullarc-air-render-import-receipt/1"

CANONICAL_METAL_ARGV = ["xcrun", "--sdk", "macosx", "metal", "-c"]
CANONICAL_METALLIB_ARGV = ["xcrun", "--sdk", "macosx", "metallib"]
STAGES = ("vertex", "fragment")
STAGE_MANIFEST = {"vertex": "vertex.manifest.json", "fragment": "fragment.manifest.json"}
STAGE_SOURCE = {"vertex": "vertex.metal", "fragment": "fragment.metal"}
STAGE_AIR = {"vertex": "vertex.air", "fragment": "fragment.air"}

EXPECTED_STAGE_KEYS = (
    "semantics", "expected_output", "expected_output_bits", "binding",
    "user_sgprs", "vertex_buffer_required",
)

C_VERIFIER_SOURCES = (
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_native_render_g1_plan.c",
    "src/nmplugin/nvmtl_native_render_g1_exec.c",
)
C_VERIFIER_INSTRUMENTED = (
    ("gateway", "src/nmplugin/nvmtl_air_gateway.c"),
    ("strict_loader", "src/nmplugin/nvmtl_air_loader_strict.c"),
    ("strict_compile", "src/nmplugin/nvmtl_air_strict_compile.c"),
    ("render_capture", "src/nmplugin/nvmtl_air_render_capture.c"),
)
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|"
    r"xlate_|air-opt|metal2vulkan"
)

_tool324 = None


def load_2j():
    """Reuse the Item 324 (2J) extraction mechanisms."""
    global _tool324
    if _tool324 is None:
        spec = importlib.util.spec_from_file_location("item324_air_real_accept", ITEM324_TOOL)
        if spec is None or spec.loader is None:
            raise RuntimeError("cannot load Item 324 extraction tool")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _tool324 = mod
    return _tool324


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _safe_name(name: object, label: str) -> str:
    if not isinstance(name, str) or not name:
        raise ValueError(f"{label} must be a non-empty relative file name")
    p = pathlib.PurePosixPath(name)
    if p.is_absolute() or len(p.parts) != 1 or p.name in (".", "..") or "\\" in name:
        raise ValueError(f"{label} must be a plain file name: {name!r}")
    return name


class FixtureError(Exception):
    """Static provenance/input rejection."""


class Unavailable(Exception):
    """Required real input/toolchain/environment is unavailable."""


class VerifierRejection(Exception):
    """Strict verifier rejection with optional structured first incompatibility."""

    def __init__(self, message: str, first_incompatibility: dict | None = None):
        super().__init__(message)
        self.first_incompatibility = first_incompatibility


def load_samples() -> dict[str, dict]:
    try:
        data = json.loads(SAMPLES_JSON.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise FixtureError(f"cannot read sample descriptor: {exc}") from exc
    if not isinstance(data, dict) or data.get("schema") != SAMPLES_SCHEMA:
        raise FixtureError(f"sample descriptor schema must be {SAMPLES_SCHEMA!r}")
    samples: dict[str, dict] = {}
    seen_entries: set[str] = set()
    for raw in data.get("samples") or []:
        if not isinstance(raw, dict):
            raise FixtureError("sample descriptor entry must be an object")
        sid = raw.get("id")
        if not isinstance(sid, str) or not re.fullmatch(r"[a-z][a-z0-9_]*", sid):
            raise FixtureError(f"invalid sample id {sid!r}")
        if sid in samples:
            raise FixtureError(f"duplicate sample id {sid!r}")
        expectation = raw.get("expectation")
        if expectation not in ("supported", "first-incompatibility-expected"):
            raise FixtureError(f"sample {sid} has invalid expectation {expectation!r}")
        stages = raw.get("stages")
        if not isinstance(stages, dict) or set(stages) != set(STAGES):
            raise FixtureError(f"sample {sid} must define exactly vertex and fragment stages")
        desc_stages = {}
        for stage in STAGES:
            st = stages[stage]
            if not isinstance(st, dict):
                raise FixtureError(f"sample {sid} stage {stage} must be an object")
            entry = st.get("entry")
            if not isinstance(entry, str) or not re.fullmatch(r"[A-Za-z_.$][A-Za-z0-9_.$]*", entry):
                raise FixtureError(f"sample {sid} stage {stage} has invalid entry {entry!r}")
            if entry in seen_entries:
                raise FixtureError(f"duplicate sample entry {entry!r}")
            seen_entries.add(entry)
            source = _safe_name(st.get("source"), f"sample {sid} {stage}.source")
            source_path = SAMPLES_DIR / source
            if not source_path.is_file():
                raise FixtureError(f"committed sample source missing: {source}")
            for key in EXPECTED_STAGE_KEYS:
                if key not in st:
                    raise FixtureError(f"sample {sid} stage {stage} missing expected key {key!r}")
            desc_stages[stage] = {
                "entry": entry,
                "source": source,
                "source_path": source_path,
                "source_bytes": source_path.read_bytes(),
                "source_sha256": sha256_hex(source_path.read_bytes()),
                "expected": {k: copy.deepcopy(st[k]) for k in EXPECTED_STAGE_KEYS},
            }
            if not desc_stages[stage]["source_bytes"]:
                raise FixtureError(f"committed sample source is empty: {source}")
            if entry.encode("ascii") not in desc_stages[stage]["source_bytes"]:
                raise FixtureError(f"committed sample {source} does not mention entry {entry!r}")
        samples[sid] = {
            "id": sid,
            "description": raw.get("description", ""),
            "expectation": expectation,
            "stages": desc_stages,
        }
    if not samples:
        raise FixtureError("sample descriptor has no samples")
    for required in ("constant", "vertex_buffer", "color_interp"):
        if required not in samples:
            raise FixtureError(f"sample descriptor missing required sample {required!r}")
    return samples


def _get_sample(samples: dict[str, dict], sid: str) -> dict:
    if sid not in samples:
        raise FixtureError(f"unknown sample {sid!r} (known: {', '.join(sorted(samples))})")
    return samples[sid]


def _expected_from_desc(desc: dict) -> dict:
    return {
        "sample": desc["id"],
        "expectation": desc["expectation"],
        "stages": {
            stage: {
                "stage": stage,
                "entry": desc["stages"][stage]["entry"],
                **copy.deepcopy(desc["stages"][stage]["expected"]),
            }
            for stage in STAGES
        },
    }


def _stage_expected_from_desc(desc: dict, stage: str) -> dict:
    return {
        "sample": desc["id"],
        "expectation": desc["expectation"],
        "stage": stage,
        "entry": desc["stages"][stage]["entry"],
        **copy.deepcopy(desc["stages"][stage]["expected"]),
    }


def _check_hex(value: object, label: str) -> str:
    if not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{64}", value):
        raise FixtureError(f"{label} must be a lowercase SHA-256 hex digest")
    return value


def _manifest_artifact_classify(art_bytes: bytes, artifact: dict) -> tuple[dict, dict]:
    tool = load_2j()
    try:
        classified = tool.classify_container(art_bytes)
    except tool.ProvenanceError as exc:
        raise FixtureError(f"artifact container rejected: {exc}") from exc
    if artifact.get("container") != classified["container"]:
        raise FixtureError(
            f"manifest container {artifact.get('container')!r} != classified {classified['container']!r}")
    blob_index = artifact.get("blob_index")
    if classified["container"] != tool.CONTAINER_METALLIB:
        if blob_index is not None:
            raise FixtureError("manifest artifact.blob_index is only valid for metallib containers")
    else:
        if blob_index is None:
            raise FixtureError("metallib manifest artifact.blob_index must be set explicitly")
        if not isinstance(blob_index, int) or isinstance(blob_index, bool):
            raise FixtureError("metallib manifest artifact.blob_index must be an integer")
    try:
        blob = tool._select_blob(classified, blob_index)
    except tool.ProvenanceError as exc:
        raise FixtureError(str(exc)) from exc
    if blob_index is not None and artifact.get("blob_index") != blob["index"]:
        raise FixtureError("manifest artifact.blob_index mismatch")
    for key, label in (
        ("blob_offset", "artifact.blob_offset"),
        ("blob_bytes", "artifact.blob_bytes"),
        ("blob_sha256", "artifact.blob_sha256"),
        ("air_offset", "artifact.air_offset"),
        ("air_bytes", "artifact.air_bytes"),
        ("air_sha256", "artifact.air_sha256"),
    ):
        got = artifact.get(key)
        if key.endswith("_sha256"):
            got = _check_hex(got, label)
        if got != blob[key]:
            raise FixtureError(f"{label} does not match the classified artifact")
    return classified, blob


def load_static_stage_manifest(samples: dict[str, dict], desc: dict, stage: str,
                               manifest_path: pathlib.Path,
                               artifact_path: pathlib.Path | None = None) -> dict:
    """2J-style static provenance check for one stage manifest of an owned sample."""
    if stage not in STAGES:
        raise FixtureError(f"invalid stage {stage!r}")
    desc_stage = desc["stages"][stage]
    if not manifest_path.is_file():
        raise FixtureError(f"stage manifest not found: {manifest_path.name}")
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise FixtureError(f"stage manifest is not readable JSON: {exc}") from exc
    if not isinstance(manifest, dict):
        raise FixtureError("manifest root must be a JSON object")
    if manifest.get("schema") != MANIFEST_SCHEMA:
        raise FixtureError(f"manifest schema must be {MANIFEST_SCHEMA!r}")
    if manifest.get("kind") != MANIFEST_KIND:
        raise FixtureError(f"manifest kind must be {MANIFEST_KIND!r}")
    if manifest.get("sample") != desc["id"]:
        raise FixtureError(f"manifest sample must be {desc['id']!r}")
    if manifest.get("expectation") != desc["expectation"]:
        raise FixtureError(f"manifest expectation must be {desc['expectation']!r}")
    if manifest.get("stage") != stage:
        raise FixtureError(f"manifest stage must be {stage!r}")
    entry = desc_stage["entry"]
    if manifest.get("entry") != entry:
        raise FixtureError(f"manifest entry must be {entry!r}")
    if manifest.get("expected") != _stage_expected_from_desc(desc, stage):
        raise FixtureError("manifest expected block does not match the committed sample descriptor")

    mdir = manifest_path.resolve().parent
    source = manifest.get("source")
    if not isinstance(source, dict):
        raise FixtureError("manifest source block missing")
    try:
        source_name = _safe_name(source.get("file"), "source.file")
    except ValueError as exc:
        raise FixtureError(str(exc)) from exc
    if source.get("sample_file") != desc_stage["source"]:
        raise FixtureError(
            f"source.sample_file must be committed sample source {desc_stage['source']!r}")
    source_sha = _check_hex(source.get("sha256"), "source.sha256")
    source_path = mdir / source_name
    if not source_path.is_file():
        raise FixtureError(f"source file not found next to manifest: {source_name}")
    source_bytes = source_path.read_bytes()
    if not source_bytes:
        raise FixtureError("source file is empty")
    if source.get("bytes") != len(source_bytes):
        raise FixtureError("source byte length does not match manifest")
    if sha256_hex(source_bytes) != source_sha:
        raise FixtureError("source SHA-256 does not match manifest")
    if source_bytes != desc_stage["source_bytes"] or source_sha != desc_stage["source_sha256"]:
        raise FixtureError(
            f"source bytes do not match committed project-owned MSL sample {desc_stage['source']}")
    if entry.encode("ascii") not in source_bytes:
        raise FixtureError(f"source does not mention entry {entry!r}")

    compiler = manifest.get("compiler")
    if not isinstance(compiler, dict):
        raise FixtureError("manifest compiler block missing")
    if compiler.get("tool") != "xcrun --sdk macosx metal":
        raise FixtureError("manifest compiler.tool must be 'xcrun --sdk macosx metal'")
    if not isinstance(compiler.get("version"), str) or not compiler.get("version").strip():
        raise FixtureError("manifest compiler.version must be recorded")
    if compiler.get("sdk") != "macosx":
        raise FixtureError("manifest compiler.sdk must be 'macosx'")

    compile_blk = manifest.get("compile")
    if not isinstance(compile_blk, dict):
        raise FixtureError("manifest compile block missing")
    try:
        output_air = _safe_name(compile_blk.get("output_air"), "compile.output_air")
    except ValueError as exc:
        raise FixtureError(str(exc)) from exc
    air_sha_out = _check_hex(compile_blk.get("output_air_sha256"), "compile.output_air_sha256")
    want_argv = CANONICAL_METAL_ARGV + [source_name, "-o", output_air]
    if compile_blk.get("argv") != want_argv:
        raise FixtureError(
            "manifest compile.argv must match the canonical Metal compiler invocation "
            f"{want_argv!r}")
    output_air_path = mdir / output_air
    if not output_air_path.is_file():
        raise FixtureError(f"compiled AIR output not found next to manifest: {output_air}")
    output_air_bytes = output_air_path.read_bytes()
    if not output_air_bytes:
        raise FixtureError("compiled AIR output is empty")
    if sha256_hex(output_air_bytes) != air_sha_out:
        raise FixtureError("compiled AIR output SHA-256 does not match manifest")

    artifact = manifest.get("artifact")
    if not isinstance(artifact, dict):
        raise FixtureError("manifest artifact block missing")
    try:
        art_name = _safe_name(artifact.get("file"), "artifact.file")
    except ValueError as exc:
        raise FixtureError(str(exc)) from exc
    art_path = mdir / art_name
    if artifact_path is not None:
        given = pathlib.Path(artifact_path).resolve()
        if given != art_path.resolve():
            raise FixtureError("--artifact path does not match manifest artifact.file")
    if not art_path.is_file():
        raise FixtureError(f"artifact file not found next to manifest: {art_name}")
    art_bytes = art_path.read_bytes()
    if not art_bytes:
        raise FixtureError("artifact file is empty")
    if artifact.get("bytes") != len(art_bytes):
        raise FixtureError("artifact byte length does not match manifest")
    art_sha = _check_hex(artifact.get("sha256"), "artifact.sha256")
    if sha256_hex(art_bytes) != art_sha:
        raise FixtureError("artifact SHA-256 does not match manifest")

    classified, blob = _manifest_artifact_classify(art_bytes, artifact)
    tool = load_2j()
    if classified["container"] in (tool.CONTAINER_RAW, tool.CONTAINER_WRAPPER):
        if blob["blob_sha256"] != air_sha_out or art_sha != air_sha_out:
            raise FixtureError(
                "AIR artifact fingerprint does not match compile.output_air_sha256")
    else:
        if blob["blob_sha256"] != air_sha_out:
            raise FixtureError(
                "metallib embedded AIR blob fingerprint does not match compile.output_air_sha256")
        cb = manifest.get("container_build")
        if not isinstance(cb, dict):
            raise FixtureError("metallib manifest missing container_build block")
        want_mtlb_argv = CANONICAL_METALLIB_ARGV + [output_air, "-o", art_name]
        if cb.get("argv") != want_mtlb_argv:
            raise FixtureError(
                f"container_build.argv must match {want_mtlb_argv!r}")

    blob_bytes = art_bytes[blob["blob_offset"]:blob["blob_offset"] + blob["blob_bytes"]]
    air_bytes = art_bytes[blob["air_offset"]:blob["air_offset"] + blob["air_bytes"]]
    return {
        "manifest_path": str(manifest_path),
        "manifest_dir": str(mdir),
        "manifest": manifest,
        "source_path": str(source_path),
        "source_bytes": source_bytes,
        "artifact_path": str(art_path),
        "artifact_bytes": art_bytes,
        "output_air_name": output_air,
        "output_air_path": str(output_air_path),
        "classified": classified,
        "blob": blob,
        "blob_bytes": blob_bytes,
        "air_bitstream_bytes": air_bytes,
        "blob_index": blob["index"],
        "container": classified["container"],
        "compiler_version": compiler["version"],
        "source_name": source_name,
    }


def _resolve_bundle_dir(root: pathlib.Path, samples: dict[str, dict], sid: str) -> pathlib.Path:
    if root.is_dir() and all((root / STAGE_MANIFEST[s]).is_file() for s in STAGES):
        return root
    cand = root / sid
    if cand.is_dir():
        return cand
    return root


def load_static_bundle(samples: dict[str, dict], sid: str, bundle_dir: pathlib.Path) -> dict:
    desc = _get_sample(samples, sid)
    bdir = _resolve_bundle_dir(bundle_dir, samples, sid)
    if not bdir.is_dir():
        raise Unavailable(
            f"UNAVAILABLE: no fixture bundle input found at {bundle_dir}; run generate on a host "
            "with the Apple Metal compiler or import an existing project-owned bundle first")
    stages = {}
    for stage in STAGES:
        stages[stage] = load_static_stage_manifest(
            samples, desc, stage, bdir / STAGE_MANIFEST[stage])
    return {"desc": desc, "dir": bdir, "stages": stages}


# ---- 2J-style local compiler provenance recompile gate ----
def verify_compiler_rebuild_stage(samples: dict[str, dict], desc: dict, stage: str,
                                  meta: dict, metal: dict | None = None) -> dict:
    tool = load_2j()
    metal = metal or tool.probe_metal()
    if not metal.get("metal_available"):
        detail = metal.get("metal_probe_output") or "xcrun --sdk macosx --find metal failed"
        raise Unavailable(
            "UNAVAILABLE: Apple Metal compiler is not installed on this host "
            f"({detail}); cannot verify genuine AIR provenance by local recompile for "
            f"{desc['id']}/{stage}. Imported manifests are never accepted as genuine AIR "
            "without this gate and no toolchain install was attempted.")
    cur_version = metal.get("metal_version") or ""
    if cur_version.strip() != meta["compiler_version"].strip():
        raise FixtureError(
            "local Apple Metal compiler version does not match manifest compiler.version; "
            "cannot verify provenance")
    desc_stage = desc["stages"][stage]
    with tempfile.TemporaryDirectory(prefix="item329-recompile-") as td:
        tdir = pathlib.Path(td)
        src_name = meta["source_name"]
        out_name = meta["output_air_name"]
        (tdir / src_name).write_bytes(desc_stage["source_bytes"])
        argv = CANONICAL_METAL_ARGV + [src_name, "-o", out_name]
        try:
            proc = subprocess.run(
                argv, cwd=str(tdir), text=True, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, timeout=120,
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise FixtureError(f"Apple Metal compiler invocation failed: {exc}") from exc
        out_air = tdir / out_name
        if proc.returncode != 0 or not out_air.is_file():
            raise FixtureError(
                "Apple Metal compiler did not produce AIR for the recorded source/args: "
                + proc.stdout.strip())
        rebuilt = out_air.read_bytes()
        if not rebuilt:
            raise FixtureError("Apple Metal compiler produced empty AIR output")
        rebuilt_sha = sha256_hex(rebuilt)
        if rebuilt_sha != meta["manifest"]["compile"]["output_air_sha256"]:
            raise FixtureError(
                "recompiled AIR fingerprint does not match manifest compile.output_air_sha256 "
                "(fabricated/hand-authored provenance rejected)")
        try:
            rebuilt_class = tool.classify_container(rebuilt)
            rebuilt_blob = tool._select_blob(rebuilt_class, None)
        except tool.ProvenanceError as exc:
            raise FixtureError(f"recompiled AIR container invalid: {exc}") from exc
        if rebuilt_blob["blob_sha256"] != meta["blob"]["blob_sha256"]:
            raise FixtureError(
                "recompiled AIR blob fingerprint does not match the supplied artifact blob")
        if rebuilt_blob["air_sha256"] != meta["blob"]["air_sha256"]:
            raise FixtureError(
                "recompiled AIR bitstream fingerprint does not match the supplied artifact bitstream")
        if meta["container"] in (tool.CONTAINER_RAW, tool.CONTAINER_WRAPPER):
            if rebuilt != meta["blob_bytes"]:
                raise FixtureError("recompiled AIR bytes differ from supplied AIR artifact")
        return {
            "verified": True,
            "stage": stage,
            "entry": desc_stage["entry"],
            "compiler_version": cur_version.strip(),
            "recompiled_sha256": rebuilt_sha,
            "recompiled_air_sha256": rebuilt_blob["air_sha256"],
            "recompiled_container": rebuilt_class["container"],
        }


# ---- verifier build/run helpers (independent of the Apple toolchain) ----
def _run(cmd, *, env=None, cwd=ROOT, timeout=1800):
    return subprocess.run(
        [str(c) for c in cmd], cwd=str(cwd), env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
    )


def _clean_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    return load_2j()._clean_env(extra)


def _parse_evidence(text: str, prefix: str) -> dict:
    return load_2j()._parse_evidence_line(text, prefix)


def _parse_first_incompatibility(text: str) -> dict | None:
    for line in text.splitlines():
        if line.startswith("FIRST_INCOMPATIBILITY "):
            out = {}
            for m in re.finditer(
                    r'([a-z_][a-z0-9_]*)=("(?:[^"\\]|\\.)*"|\S+)',
                    line[len("FIRST_INCOMPATIBILITY "):]):
                k, v = m.group(1), m.group(2)
                out[k] = v[1:-1] if v.startswith('"') and v.endswith('"') else v
            return out
    return None


def build_c_verifier_binary(workdir: pathlib.Path, cc: str | None = None) -> pathlib.Path:
    """Compile the independent strict C render fixture verifier (no Mesa needed)."""
    cc = cc or os.environ.get("CC", "cc")
    workdir.mkdir(parents=True, exist_ok=True)
    inc = ["-Isrc/nmplugin", "-Itests"]
    warn = ["-Wall", "-Wextra", "-Werror"]
    san = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]

    def compile_obj(label: str, src: str, extra: list[str]) -> pathlib.Path:
        obj = workdir / f"{label}.o"
        proc = _run([cc, "-std=c11", *warn, *san, *inc, *extra, "-c", src, "-o", str(obj)])
        if proc.returncode != 0:
            raise RuntimeError(f"strict C verifier object build failed ({label}):\n{proc.stdout}")
        return obj

    objs = []
    for label, src in C_VERIFIER_INSTRUMENTED:
        objs.append(compile_obj("it329_" + label, src, ["-include", str(FORBIDDEN_C_H)]))
    for src in C_VERIFIER_SOURCES:
        objs.append(compile_obj("it329_" + pathlib.Path(src).stem, src, []))
    objs.append(compile_obj("it329_nload", "src/nmplugin/nvmtl_air_nir_loader.c",
                            ["-Ddlopen=test_dlopen", "-Ddlsym=test_dlsym"]))
    objs.append(compile_obj("it329_harness", str(C_HARNESS), []))
    binary = workdir / "item329_air_render_accept"
    link_cmd = [cc, "-std=c11", *san, *inc, *[str(o) for o in objs],
                "-Wl,-dead_strip", "-o", str(binary)]
    proc = _run(link_cmd)
    if proc.returncode != 0:
        raise RuntimeError(f"strict C verifier link failed:\n{proc.stdout}")
    return binary


def _audit_objc_production_object(path: pathlib.Path, label: str) -> None:
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = _run([nm, "-u", str(path)])
    if proc.returncode != 0:
        raise RuntimeError(f"nm -u {label} failed: {proc.stdout.strip()}")
    syms = set()
    for line in proc.stdout.splitlines():
        s = line.strip()
        if not s:
            continue
        if re.match(r"^U\s+(\S+)\s*$", line):
            syms.add(re.match(r"^U\s+(\S+)\s*$", line).group(1))
            continue
        toks = s.split()
        if len(toks) == 1 and toks[0].startswith("_"):
            syms.add(toks[0])
    for need in ("_item323_dlopen", "_item323_dlsym", "_item323_posix_spawn"):
        if need not in syms:
            raise RuntimeError(f"{label} not instrumented: missing {need}")
    for direct in ("_dlopen", "_dlsym", "_posix_spawn", "_posix_spawnp"):
        if direct in syms:
            raise RuntimeError(f"{label} imports direct dynamic/subprocess symbol {direct}")
    for sym in sorted(syms):
        if FORBIDDEN_SYMBOL_RE.search(sym):
            raise RuntimeError(f"{label} imports forbidden symbol {sym}")


def build_objc_verifier_binary(workdir: pathlib.Path, vk: pathlib.Path,
                               cc: str | None = None) -> pathlib.Path:
    """Compile the production Objective-C strict render fixture verifier."""
    cc = cc or os.environ.get("CC", "clang")
    workdir.mkdir(parents=True, exist_ok=True)
    objdir = workdir / "plugin_obj"
    objdir.mkdir()
    env = _clean_env({"OUT": str(objdir), "DRIVER_OUT": str(objdir / "NVMTLDriver.item329.new")})
    proc = _run(["sh", str(PLUGIN_BUILD), str(vk)], env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"production build.sh failed:\n{proc.stdout[-4000:]}")
    objs = [p for p in sorted(objdir.glob("*.o")) if p.name != "nvmtl_air_nir_loader.o"]

    loader_obj = workdir / "nvmtl_air_nir_loader_it329.o"
    proc = _run([cc, "-std=c11", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror", "-O1",
                 "-Isrc/nmplugin", "-include", str(OBJC_FORBIDDEN_H),
                 "-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
                 "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL",
                 "-c", "src/nmplugin/nvmtl_air_nir_loader.c", "-o", str(loader_obj)])
    if proc.returncode != 0:
        raise RuntimeError(f"instrumented native loader build failed:\n{proc.stdout[-4000:]}")

    dev_obj = workdir / "NVMTLDevice_it329.o"
    proc = _run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                 "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                 "-include", str(OBJC_FORBIDDEN_H), f"-I{vk}", "-Isrc/nmplugin",
                 "-c", "src/nmplugin/NVMTLDevice.m", "-o", str(dev_obj)])
    if proc.returncode != 0:
        raise RuntimeError(f"production NVMTLDevice.m object build failed:\n{proc.stdout[-4000:]}")
    _audit_objc_production_object(dev_obj, "production NVMTLDevice.m object")

    test_obj = workdir / "item329_air_render_objc_accept.o"
    proc = _run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                 "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                 "-Wno-unused-function", f"-I{vk}", "-Isrc/nmplugin", "-Itests",
                 "-c", str(OBJC_HARNESS), "-o", str(test_obj)])
    if proc.returncode != 0:
        raise RuntimeError(f"ObjC verifier harness object build failed:\n{proc.stdout[-4000:]}")

    binary = workdir / "item329_air_render_objc_accept"
    cmd = [cc, "-arch", "x86_64", str(test_obj), str(dev_obj), str(loader_obj)]
    cmd += [str(o) for o in objs]
    cmd += ["-framework", "CoreFoundation", "-framework", "Foundation",
            "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal",
            "-lc++", "-o", str(binary)]
    proc = _run(cmd)
    if proc.returncode != 0:
        raise RuntimeError(f"ObjC verifier link failed:\n{proc.stdout[-4000:]}")
    return binary


def audit_dylib_deps(dylib: pathlib.Path, label: str) -> None:
    """Audit the external native frontend dylib (own @rpath install name allowed)."""
    tool = load_2j()
    proc = _run(["otool", "-L", str(dylib)])
    if proc.returncode != 0:
        raise RuntimeError(f"otool -L {label} failed: {proc.stdout.strip()}")
    deps = 0
    for line in proc.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if not m:
            continue
        dep = m.group(1)
        deps += 1
        if dep == "@rpath/libnullarc_air_nir.dylib" or dep.startswith("@rpath/libclang_rt."):
            continue
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            raise RuntimeError(f"unexpected {label} dependency {dep!r}")
        for needle in tool.FORBIDDEN_RUNTIME_TOKENS:
            if needle in dep:
                raise RuntimeError(f"forbidden {label} dependency {dep!r} matches {needle!r}")
    if deps == 0:
        raise RuntimeError(f"otool -L {label} produced no dependencies")
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = _run([nm, "-u", str(dylib)])
    if proc.returncode == 0:
        for line in proc.stdout.splitlines():
            toks = line.split()
            if toks and toks[-1].startswith("_") and tool.FORBIDDEN_SYMBOL_RE.search(toks[-1]):
                raise RuntimeError(f"forbidden {label} undefined symbol {toks[-1]!r}")


def ensure_dylib(workdir: pathlib.Path, mesa_dir: str, mesa_build: str) -> pathlib.Path:
    if not mesa_dir:
        raise Unavailable(
            "UNAVAILABLE: MESA_DIR is required to build the native libnullarc_air_nir.dylib "
            "for the strict render verifier stage")
    mesa = pathlib.Path(mesa_dir)
    build = pathlib.Path(mesa_build) if mesa_build else mesa / "build"
    dylib_dir = workdir / "dylib"
    dylib_dir.mkdir(parents=True, exist_ok=True)
    dylib = dylib_dir / "libnullarc_air_nir.dylib"
    genv = _clean_env({"MESA_DIR": str(mesa), "MESA_BUILD": str(build), "TMPDIR": str(workdir)})
    proc = _run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
    if proc.returncode != 0 or not dylib.is_file():
        raise RuntimeError(f"could not build libnullarc_air_nir.dylib from Mesa {build}:\n{proc.stdout[-4000:]}")
    audit_dylib_deps(dylib, "native frontend dylib")
    audit = _run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                  "--format", "json", "--artifact", f"dylib={dylib}"])
    if audit.returncode != 0:
        raise RuntimeError(f"native frontend dylib dependency audit failed:\n{audit.stdout}")
    return dylib


def _artifact_for_objc(meta: dict, workdir: pathlib.Path, stage: str) -> pathlib.Path:
    tool = load_2j()
    if meta["container"] == tool.CONTAINER_RAW:
        wrapper = tool._write_deterministic_wrapper(meta["blob_bytes"])
        out = workdir / f"{stage}.wrapper.air"
        out.write_bytes(wrapper)
        return out
    return pathlib.Path(meta["artifact_path"])


def run_c_verifier(binary: pathlib.Path, sample: dict, bundle: dict,
                   workdir: pathlib.Path, dylib: pathlib.Path) -> dict:
    desc = sample
    sid = desc["id"]
    mode = "supported" if desc["expectation"] == "supported" else "expect-unsupported"
    vs = bundle["stages"]["vertex"]
    ps = bundle["stages"]["fragment"]
    workdir.mkdir(parents=True, exist_ok=True)
    vs_file = workdir / "vs.blob"
    ps_file = workdir / "ps.blob"
    vs_file.write_bytes(vs["blob_bytes"])
    ps_file.write_bytes(ps["blob_bytes"])
    run_root = workdir / "c_run"
    run_root.mkdir(parents=True, exist_ok=True)
    benv = _clean_env({
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(workdir), "TMPDIR": str(workdir),
        "ASAN_OPTIONS": "detect_leaks=0",
        "NVMTL_AIR_NIR_CACHE": "0",
        "NVMTL_AIR_COMPILER_FC": "0",
    })
    cmd = [str(binary), mode, sid, str(vs_file), desc["stages"]["vertex"]["entry"],
           str(ps_file), desc["stages"]["fragment"]["entry"], str(run_root), str(dylib)]
    proc = _run(cmd, env=benv)
    ev = _parse_evidence(proc.stdout, "EVIDENCE_ITEM329_C ")
    incompat = _parse_first_incompatibility(proc.stdout)
    return {
        "mode": mode,
        "returncode": proc.returncode,
        "evidence": ev,
        "first_incompatibility": incompat,
        "output": proc.stdout.strip(),
    }


def run_objc_verifier(binary: pathlib.Path, sample: dict, bundle: dict,
                      workdir: pathlib.Path, dylib: pathlib.Path) -> dict:
    desc = sample
    sid = desc["id"]
    mode = "supported" if desc["expectation"] == "supported" else "expect-unsupported"
    workdir.mkdir(parents=True, exist_ok=True)
    vs_art = _artifact_for_objc(bundle["stages"]["vertex"], workdir, "vs")
    ps_art = _artifact_for_objc(bundle["stages"]["fragment"], workdir, "ps")
    run_root = workdir / "objc_run"
    run_root.mkdir(parents=True, exist_ok=True)
    log_path = run_root / "nvmtl.log"
    benv = _clean_env({
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(workdir), "TMPDIR": str(workdir),
        "NVMTL_LOG_PATH": str(log_path),
    })
    cmd = [str(binary), str(run_root), mode, sid, str(vs_art),
           desc["stages"]["vertex"]["entry"], str(ps_art),
           desc["stages"]["fragment"]["entry"], str(dylib)]
    proc = _run(cmd, env=benv)
    log_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
    forbidden_log = []
    for bad in ("dlopen(libnvmtl_translate", "libLLVM", "air-opt:",
                "dlopen(/Library/GPUBundles/nvmtl/libvulkan",
                "metal2vulkan"):
        if bad in log_text:
            forbidden_log.append(bad)
    ev = _parse_evidence(proc.stdout, "EVIDENCE_ITEM329_OBJC ")
    return {
        "mode": mode,
        "returncode": proc.returncode,
        "evidence": ev,
        "forbidden_log_tokens": forbidden_log,
        "output": proc.stdout.strip(),
    }


def compare_evidence(sample: dict, c_res: dict, objc_res: dict) -> dict:
    sid = sample["id"]
    if not c_res["evidence"] or "semantics" not in c_res["output"] and not c_res["evidence"]:
        pass
    if sample["expectation"] == "supported":
        keys = ("sample", "vs_entry", "ps_entry", "vs_isa", "vs_fnv", "ps_isa", "ps_fnv",
                "user_sgprs", "binding", "size", "align", "vb_required",
                "pm4_dwords", "load", "clear_quad")
        c_ev = c_res["evidence"]
        o_ev = objc_res["evidence"]
        if not c_ev or not o_ev:
            raise RuntimeError(
                f"{sid}: missing verifier evidence (C={bool(c_ev)} ObjC={bool(o_ev)})")
        for key in keys:
            if key not in c_ev or key not in o_ev:
                raise RuntimeError(f"{sid}: evidence missing key {key!r}")
            if c_ev[key] != o_ev[key]:
                raise RuntimeError(
                    f"{sid}: strict C vs production ObjC evidence mismatch for {key}: "
                    f"C={c_ev[key]} ObjC={o_ev[key]}")
        if c_ev.get("semantics") != "ok" or "semantics=ok" not in c_res["output"]:
            raise RuntimeError(f"{sid}: strict C verifier did not report semantics=ok")
        want_kind = "vertex_buffer" if sid == "vertex_buffer" else "constant"
        if c_ev.get("sample") != want_kind:
            raise RuntimeError(f"{sid}: unexpected evidence sample {c_ev.get('sample')!r}")
        if sid == "vertex_buffer" and (c_ev.get("binding") != "1" or
                                       c_ev.get("vb_required") != "48"):
            raise RuntimeError(f"{sid}: unexpected vertex buffer ABI evidence {c_ev}")
        return c_ev
    # first-incompatibility-expected: both stages must fail closed and record
    c_ev = c_res["evidence"]
    o_ev = objc_res["evidence"]
    if not c_ev or c_ev.get("unsupported") != "1" or c_ev.get("declared_unsupported") != "1":
        raise RuntimeError(f"{sid}: declared unsupported sample did not record C refusal evidence")
    if c_res["returncode"] != 0:
        raise RuntimeError(f"{sid}: C verifier failed in expect-unsupported mode:\n{c_res['output']}")
    if not c_res["first_incompatibility"]:
        raise RuntimeError(f"{sid}: declared unsupported sample recorded no FIRST_INCOMPATIBILITY")
    if not o_ev or o_ev.get("unsupported") != "1" or o_ev.get("declared_unsupported") != "1":
        raise RuntimeError(f"{sid}: production ObjC verifier did not record unsupported refusal")
    if objc_res["returncode"] != 0:
        raise RuntimeError(f"{sid}: ObjC verifier failed in expect-unsupported mode:\n{objc_res['output']}")
    return c_ev


def run_strict_verifiers(samples: dict[str, dict], sid: str, bundle: dict,
                         workdir: pathlib.Path, mesa_dir: str, mesa_build: str) -> dict:
    desc = _get_sample(samples, sid)
    dylib = ensure_dylib(workdir / "strict_c", mesa_dir, mesa_build)
    c_binary = build_c_verifier_binary(workdir / "c_verify")
    load_2j()._audit_binary_deps(c_binary, "strict C verifier harness")
    c_res = run_c_verifier(c_binary, desc, bundle, workdir / "c_verify" / "run", dylib)
    if desc["expectation"] == "supported" and (
            c_res["returncode"] != 0 or not c_res["evidence"]):
        raise VerifierRejection(
            f"{sid}: strict C verifier refused the supported sample: {c_res['output']}",
            c_res["first_incompatibility"])
    if desc["expectation"] == "first-incompatibility-expected" and c_res["returncode"] != 0:
        raise VerifierRejection(
            f"{sid}: strict C verifier failed in expect-unsupported mode: {c_res['output']}",
            c_res["first_incompatibility"])
    if desc["expectation"] == "first-incompatibility-expected" and not c_res["first_incompatibility"]:
        raise VerifierRejection(
            f"{sid}: declared unsupported sample recorded no FIRST_INCOMPATIBILITY: "
            f"{c_res['output']}")

    if sys.platform != "darwin":
        raise Unavailable("UNAVAILABLE: production Objective-C verifier requires macOS")
    vk = load_2j()._find_vulkan_headers()
    if vk is None:
        raise Unavailable(
            "UNAVAILABLE: Vulkan headers not found (set VULKAN_HEADERS) for the production ObjC build")
    objc_binary = build_objc_verifier_binary(workdir / "objc_verify", vk)
    load_2j()._audit_binary_deps(objc_binary, "production ObjC verifier binary")
    objc_res = run_objc_verifier(objc_binary, desc, bundle, workdir / "objc_verify" / "run", dylib)
    if objc_res["forbidden_log_tokens"]:
        raise RuntimeError(
            f"{sid}: production log shows forbidden fallback tokens {objc_res['forbidden_log_tokens']}")

    evidence = compare_evidence(desc, c_res, objc_res)
    return {
        "dylib": str(dylib),
        "dylib_sha256": sha256_hex(dylib.read_bytes()),
        "mesa_dir": str(pathlib.Path(mesa_dir)),
        "mesa_build": str(pathlib.Path(mesa_build_resolve(mesa_dir, mesa_build))),
        "strict_c": c_res,
        "production_objc": objc_res,
        "evidence": evidence,
    }


def mesa_build_resolve(mesa_dir: str, mesa_build: str) -> str:
    if mesa_build:
        return mesa_build
    return str(pathlib.Path(mesa_dir) / "build")


def bundle_provenance_summary(bundle: dict) -> dict:
    out = {}
    for stage in STAGES:
        meta = bundle["stages"][stage]
        m = meta["manifest"]
        out[stage] = {
            "entry": m["entry"],
            "manifest_sha256": sha256_hex(pathlib.Path(meta["manifest_path"]).read_bytes()),
            "source_file": m["source"]["file"],
            "source_sample_file": m["source"]["sample_file"],
            "source_sha256": m["source"]["sha256"],
            "compile_argv": m["compile"]["argv"],
            "compiler": m["compiler"],
            "artifact_file": m["artifact"]["file"],
            "container": meta["container"],
            "artifact_sha256": m["artifact"]["sha256"],
            "blob_offset": meta["blob"]["blob_offset"],
            "blob_bytes": meta["blob"]["blob_bytes"],
            "blob_sha256": meta["blob"]["blob_sha256"],
            "air_offset": meta["blob"]["air_offset"],
            "air_bytes": meta["blob"]["air_bytes"],
            "air_sha256": meta["blob"]["air_sha256"],
        }
    return out


# ---- manifest generation ----
def _write_stage_bundle(bundle_dir: pathlib.Path, desc: dict, stage: str,
                        metal: dict) -> tuple[dict, list[str]]:
    desc_stage = desc["stages"][stage]
    source_name = STAGE_SOURCE[stage]
    air_name = STAGE_AIR[stage]
    (bundle_dir / source_name).write_bytes(desc_stage["source_bytes"])
    argv = CANONICAL_METAL_ARGV + [source_name, "-o", air_name]
    tool = load_2j()
    proc = _run(argv, cwd=bundle_dir)
    air_path = bundle_dir / air_name
    if proc.returncode != 0 or not air_path.is_file():
        raise RuntimeError(f"metal compile failed for {desc['id']}/{stage}:\n{proc.stdout}")
    air_bytes = air_path.read_bytes()
    if not air_bytes:
        raise RuntimeError(f"metal compile produced empty AIR for {desc['id']}/{stage}")
    try:
        classified = tool.classify_container(air_bytes)
        if len(classified["blobs"]) != 1:
            raise tool.ProvenanceError(
                f"generated {air_name} has {len(classified['blobs'])} AIR blobs; expected 1")
        blob = classified["blobs"][0]
    except tool.ProvenanceError as exc:
        raise RuntimeError(f"generated artifact container invalid: {exc}") from exc
    manifest = {
        "schema": MANIFEST_SCHEMA,
        "kind": MANIFEST_KIND,
        "sample": desc["id"],
        "expectation": desc["expectation"],
        "stage": stage,
        "entry": desc_stage["entry"],
        "source": {
            "file": source_name,
            "sample_file": desc_stage["source"],
            "bytes": len(desc_stage["source_bytes"]),
            "sha256": desc_stage["source_sha256"],
        },
        "compiler": {
            "tool": "xcrun --sdk macosx metal",
            "version": metal.get("metal_version") or "",
            "sdk": "macosx",
        },
        "compile": {
            "argv": argv,
            "output_air": air_name,
            "output_air_sha256": sha256_hex(air_bytes),
        },
        "artifact": {
            "file": air_name,
            "container": classified["container"],
            "bytes": len(air_bytes),
            "sha256": sha256_hex(air_bytes),
            "blob_offset": blob["blob_offset"],
            "blob_bytes": blob["blob_bytes"],
            "blob_sha256": blob["blob_sha256"],
            "air_offset": blob["air_offset"],
            "air_bytes": blob["air_bytes"],
            "air_sha256": blob["air_sha256"],
        },
        "expected": _stage_expected_from_desc(desc, stage),
    }
    if classified["container"] == tool.CONTAINER_METALLIB:
        manifest["artifact"]["blob_index"] = blob["index"]
    manifest_path = bundle_dir / STAGE_MANIFEST[stage]
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                             encoding="utf-8")
    return manifest, [str(manifest_path)]


# ---- commands ----
def _local_bundles(out_root: pathlib.Path, samples: dict[str, dict]) -> list[dict]:
    found = []
    if not out_root.is_dir():
        return found
    roots = [out_root]
    for sub in sorted(out_root.iterdir()):
        if sub.is_dir() and sub.name not in samples:
            roots.append(sub)
    seen = set()
    for root in roots:
        for sid in samples:
            bdir = root / sid
            if bdir.is_dir() and all((bdir / STAGE_MANIFEST[s]).is_file() for s in STAGES):
                key = str(bdir.resolve())
                if key in seen:
                    continue
                seen.add(key)
                found.append({"sample": sid, "bundle": str(bdir),
                              "receipt": (bdir / "import_receipt.json").is_file()})
    return found


def probe_payload(samples: dict[str, dict] | None = None) -> dict:
    tool = load_2j()
    samples = samples or load_samples()
    metal = tool.probe_metal()
    bundles = _local_bundles(DEFAULT_OUT_ROOT, samples)
    available = bool(metal["metal_available"]) or bool(bundles)
    return {
        "schema": SAMPLES_HOST_SCHEMA,
        "samples": sorted(samples),
        "sample_sources": {
            sid: {
                "expectation": samples[sid]["expectation"],
                "stages": {
                    stage: {
                        "entry": samples[sid]["stages"][stage]["entry"],
                        "source": samples[sid]["stages"][stage]["source"],
                        "sha256": samples[sid]["stages"][stage]["source_sha256"],
                    }
                    for stage in STAGES
                },
            }
            for sid in sorted(samples)
        },
        "metal": metal,
        "metal_available": bool(metal["metal_available"]),
        "metallib_available": bool(metal["metallib_available"]),
        "local_bundles": bundles,
        "real_artifact_available": bool(bundles),
        "status": "available" if available else "unavailable",
        "reason": (
            "Apple Metal compiler found; fixture generation and strict provenance recompile are available."
            if metal["metal_available"] else
            ("No local Apple Metal compiler; offline imported fixture bundle(s) available for labelled "
             "offline validation only (not acceptance)."
             if bundles else
             "Apple Metal compiler absent (xcrun --sdk macosx --find metal failed) and no local generated/"
             "imported fixture bundle exists under build/item329-air-render; genuine Apple AIR fixture "
             "acceptance is UNAVAILABLE. No toolchain install was attempted.")
        ),
    }


def cmd_probe(args: argparse.Namespace) -> int:
    samples = load_samples()
    payload = probe_payload(samples)
    if args.json:
        print(json.dumps(payload, indent=2, sort_keys=True))
    else:
        metal = payload["metal"]
        print(f"item329_air_render_fixtures: samples={','.join(payload['samples'])}")
        print(f"  metal_available={payload['metal_available']} "
              f"(rc={metal.get('metal_probe_rc')}: {metal.get('metal_probe_output')})")
        print(f"  metallib_available={payload['metallib_available']}")
        print(f"  local_bundles={len(payload['local_bundles'])}")
        print(f"  status={payload['status'].upper()}: {payload['reason']}")
    if payload["status"] == "available":
        return 0
    if not args.json:
        print("item329_air_render_fixtures: UNAVAILABLE: no local Apple Metal toolchain and no "
              "project-owned fixture bundle; nothing is claimed accepted", file=sys.stderr)
    return 2


def cmd_generate(args: argparse.Namespace) -> int:
    samples = load_samples()
    if args.sample is not None:
        try:
            selected = [_get_sample(samples, args.sample)["id"]]
        except FixtureError as exc:
            print(f"item329_air_render_fixtures: REJECT: {exc}", file=sys.stderr)
            return 3
    else:
        selected = list(samples)
    tool = load_2j()
    metal = tool.probe_metal()
    if not metal.get("metal_available"):
        print("item329_air_render_fixtures: UNAVAILABLE: Apple Metal compiler is not installed "
              f"({metal.get('metal_probe_output')}); cannot generate genuine AIR. No install attempted.",
              file=sys.stderr)
        return 2
    out_root = pathlib.Path(args.out_dir or (DEFAULT_OUT_ROOT / "generated"))
    if not out_root.is_absolute():
        out_root = (ROOT / out_root).resolve()
    out_root.mkdir(parents=True, exist_ok=True)
    summary = {"status": "generated", "out_dir": str(out_root), "samples": {}, "manifests": []}
    for sid in selected:
        desc = samples[sid]
        bdir = out_root / sid
        bdir.mkdir(parents=True, exist_ok=True)
        stages_summary = {}
        for stage in STAGES:
            manifest, manifests = _write_stage_bundle(bdir, desc, stage, metal)
            summary["manifests"].extend(manifests)
            stages_summary[stage] = {
                "manifest": manifests[0],
                "entry": manifest["entry"],
                "artifact_sha256": manifest["artifact"]["sha256"],
                "air_bitstream_sha256": manifest["artifact"]["air_sha256"],
                "container": manifest["artifact"]["container"],
            }
        bundle_meta = {
            "schema": "nullarc-air-render-bundle/1",
            "sample": sid,
            "expectation": desc["expectation"],
            "stages": {
                stage: json.loads((bdir / STAGE_MANIFEST[stage]).read_text(encoding="utf-8"))
                for stage in STAGES
            },
        }
        (bdir / "bundle.json").write_text(
            json.dumps(bundle_meta, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        summary["samples"][sid] = {
            "bundle": str(bdir),
            "expectation": desc["expectation"],
            "stages": stages_summary,
        }
    print(json.dumps(summary, indent=2, sort_keys=True) if args.json else
          f"item329_air_render_fixtures: generated {len(selected)} sample bundle(s) in {out_root}")
    return 0


def cmd_import(args: argparse.Namespace) -> int:
    samples = load_samples()
    try:
        desc = _get_sample(samples, args.sample)
        src_bundle = pathlib.Path(args.bundle)
        if not src_bundle.is_absolute():
            src_bundle = (ROOT / src_bundle).resolve()
        bundle = load_static_bundle(samples, desc["id"], src_bundle)
        out_root = pathlib.Path(args.out_dir or (DEFAULT_OUT_ROOT / "imported"))
        if not out_root.is_absolute():
            out_root = (ROOT / out_root).resolve()
        dest = out_root / desc["id"]
        dest.mkdir(parents=True, exist_ok=True)
        for stage in STAGES:
            meta = bundle["stages"][stage]
            m = meta["manifest"]
            mdir = pathlib.Path(meta["manifest_dir"])
            for name in {m["source"]["file"], m["compile"]["output_air"],
                         m["artifact"]["file"], STAGE_MANIFEST[stage]}:
                shutil.copy2(mdir / name, dest / name)
            (dest / STAGE_SOURCE[stage]).write_bytes(desc["stages"][stage]["source_bytes"])
        receipt = {
            "schema": RECEIPT_SCHEMA,
            "status": "imported-unverified",
            "sample": desc["id"],
            "expectation": desc["expectation"],
            "compiler_verified": False,
            "real_air_acceptance": False,
            "note": "Offline-imported project-owned fixture bundle. Static provenance checked; "
                    "genuine Apple AIR provenance requires local Metal recompile in accept.",
            "provenance": bundle_provenance_summary(bundle),
        }
        (dest / "import_receipt.json").write_text(
            json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    except FixtureError as exc:
        print(f"item329_air_render_fixtures: REJECT: {exc}", file=sys.stderr)
        print("item329_air_render_fixtures: REJECTED (import provenance check failed)", file=sys.stderr)
        return 3
    payload = {
        "status": "imported-unverified",
        "sample": desc["id"],
        "dest": str(dest),
        "compiler_verified": False,
        "real_air_acceptance": False,
        "receipt": str(dest / "import_receipt.json"),
    }
    print(json.dumps(payload, indent=2, sort_keys=True) if args.json else
          f"item329_air_render_fixtures: IMPORTED (unverified, not acceptance) "
          f"{desc['id']} -> {dest}")
    return 0


def _load_bundle_or_reject(samples: dict[str, dict], args: argparse.Namespace):
    try:
        desc = _get_sample(samples, args.sample)
        bdir = pathlib.Path(args.bundle)
        if not bdir.is_absolute():
            bdir = (ROOT / bdir).resolve()
        bundle = load_static_bundle(samples, desc["id"], bdir)
    except Unavailable as exc:
        print(f"item329_air_render_fixtures: {exc}", file=sys.stderr)
        print("item329_air_render_fixtures: UNAVAILABLE (no real fixture input)", file=sys.stderr)
        return None, 2
    except FixtureError as exc:
        print(f"item329_air_render_fixtures: REJECT: {exc}", file=sys.stderr)
        print("item329_air_render_fixtures: REJECTED (static provenance check failed)", file=sys.stderr)
        return None, 3
    return bundle, 0


def _execute_verifiers(args: argparse.Namespace, samples: dict[str, dict], bundle: dict,
                       report: dict) -> int:
    desc = bundle["desc"]
    auto_workdir = not bool(args.work_dir)
    if args.work_dir:
        workdir = pathlib.Path(args.work_dir)
        if not workdir.is_absolute():
            workdir = (ROOT / workdir).resolve()
    else:
        workdir = pathlib.Path(
            tempfile.mkdtemp(prefix=f"item329-{desc['id']}-", dir=str(_ensure_build_root())))
    workdir.mkdir(parents=True, exist_ok=True)
    try:
        mesa_dir = args.mesa_dir or os.environ.get("MESA_DIR", "").strip()
        mesa_build = args.mesa_build or os.environ.get("MESA_BUILD", "").strip()
        ver = run_strict_verifiers(samples, desc["id"], bundle, workdir, mesa_dir, mesa_build)
        report["stages"] = ver
        report["evidence"] = ver["evidence"]
        report["work_dir"] = str(workdir)
        if desc["expectation"] == "first-incompatibility-expected":
            report["first_incompatibility"] = ver["strict_c"]["first_incompatibility"]
            if report.get("status") == "accepted":
                report["status"] = "accepted-first-incompatibility-recorded"
            else:
                report["status"] = "offline-first-incompatibility-recorded"
        return 0
    except Unavailable as exc:
        if auto_workdir:
            shutil.rmtree(workdir, ignore_errors=True)
        print(f"item329_air_render_fixtures: {exc}", file=sys.stderr)
        print("item329_air_render_fixtures: UNAVAILABLE (acceptance/validation NOT passed)", file=sys.stderr)
        return 2
    except VerifierRejection as exc:
        report["status"] = "rejected"
        report["error"] = str(exc)
        if exc.first_incompatibility:
            report["first_incompatibility"] = exc.first_incompatibility
        print(f"item329_air_render_fixtures: FAIL: {exc}", file=sys.stderr)
        return 3
    except (RuntimeError, FixtureError) as exc:
        report["status"] = "rejected"
        report["error"] = str(exc)
        inc = _parse_first_incompatibility(str(exc))
        if inc:
            report["first_incompatibility"] = inc
        print(f"item329_air_render_fixtures: FAIL: {exc}", file=sys.stderr)
        return 1


def _ensure_build_root() -> pathlib.Path:
    root = ROOT / "build"
    root.mkdir(parents=True, exist_ok=True)
    return root


def cmd_accept(args: argparse.Namespace) -> int:
    samples = load_samples()
    bundle, brc = _load_bundle_or_reject(samples, args)
    if bundle is None:
        return brc
    desc = bundle["desc"]
    report = {
        "schema": REPORT_SCHEMA,
        "status": "accepted",
        "sample": desc["id"],
        "expectation": desc["expectation"],
        "compiler_verified": False,
        "real_air_acceptance": True,
        "provenance": bundle_provenance_summary(bundle),
        "compiler_verification": {},
    }
    try:
        tool = load_2j()
        metal = tool.probe_metal()
        if not metal.get("metal_available"):
            detail = metal.get("metal_probe_output") or "xcrun --sdk macosx --find metal failed"
            raise Unavailable(
                "UNAVAILABLE: Apple Metal compiler is not installed on this host "
                f"({detail}); real-air provenance cannot be verified by local recompile and "
                "imported/static manifests alone are never accepted as genuine Apple AIR. "
                "No toolchain install was attempted.")
        for stage in STAGES:
            report["compiler_verification"][stage] = verify_compiler_rebuild_stage(
                samples, desc, stage, bundle["stages"][stage], metal)
        report["compiler_verified"] = True
    except Unavailable as exc:
        print(f"item329_air_render_fixtures: {exc}", file=sys.stderr)
        print("item329_air_render_fixtures: UNAVAILABLE (acceptance NOT passed; no hand-authored "
              "fixture fallback)", file=sys.stderr)
        return 2
    except FixtureError as exc:
        print(f"item329_air_render_fixtures: REJECT: {exc}", file=sys.stderr)
        print("item329_air_render_fixtures: REJECTED (provenance check failed)", file=sys.stderr)
        return 3

    rc = _execute_verifiers(args, samples, bundle, report)
    if rc == 0:
        if report["status"].startswith("accepted"):
            if args.json:
                print(json.dumps(report, indent=2, sort_keys=True))
            else:
                if report["status"] == "accepted":
                    print("item329_air_render_fixtures: ACCEPTED: genuine Apple AIR verified by "
                          "local Metal recompile; strict C/Mesa and production ObjC offline render "
                          f"capture match for sample {desc['id']}")
                else:
                    inc = report.get("first_incompatibility") or {}
                    print("item329_air_render_fixtures: ACCEPTED (first incompatibility recorded): "
                          "genuine Apple AIR verified by local Metal recompile; declared-unsupported "
                          f"sample {desc['id']} failed closed at stage={inc.get('stage')} "
                          f"guard={inc.get('guard_reason')} decode={inc.get('decode_status')}")
                print("item329_air_render_fixtures: no GPU submission performed; "
                      "CPU reference only, GPU pixels not proven")
        return 0
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    if report.get("first_incompatibility"):
        print("item329_air_render_fixtures: FIRST_INCOMPATIBILITY: "
              + json.dumps(report["first_incompatibility"], sort_keys=True), file=sys.stderr)
    if rc == 2:
        return 2
    return rc if rc else 3


def cmd_validate(args: argparse.Namespace) -> int:
    samples = load_samples()
    bundle, brc = _load_bundle_or_reject(samples, args)
    if bundle is None:
        return brc
    desc = bundle["desc"]
    report = {
        "schema": REPORT_SCHEMA,
        "status": "offline-validated-unverified",
        "sample": desc["id"],
        "expectation": desc["expectation"],
        "compiler_verified": False,
        "real_air_acceptance": False,
        "provenance": bundle_provenance_summary(bundle),
    }
    if not all((bundle["dir"] / STAGE_MANIFEST[s]).is_file() for s in STAGES):
        print("item329_air_render_fixtures: UNAVAILABLE: no project-owned fixture bundle input",
              file=sys.stderr)
        return 2
    rc = _execute_verifiers(args, samples, bundle, report)
    if rc == 0:
        if args.json:
            print(json.dumps(report, indent=2, sort_keys=True))
        else:
            print("item329_air_render_fixtures: OFFLINE VALIDATION ONLY (compiler_verified=false, "
                  f"real_air_acceptance=false) for sample {desc['id']}: strict C/Mesa and production "
                  "ObjC verifier status recorded; this is NOT genuine Apple AIR acceptance")
            if report.get("first_incompatibility"):
                print("item329_air_render_fixtures: FIRST_INCOMPATIBILITY: "
                      + json.dumps(report["first_incompatibility"], sort_keys=True))
        return 0
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    if report.get("first_incompatibility"):
        print("item329_air_render_fixtures: FIRST_INCOMPATIBILITY: "
              + json.dumps(report["first_incompatibility"], sort_keys=True), file=sys.stderr)
    if rc == 2:
        return 2
    return rc if rc else 3


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)

    sp = sub.add_parser("probe", help="report local Metal toolchain and fixture bundle availability")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_probe)

    sg = sub.add_parser("generate", help="compile committed MSL samples with local Apple Metal")
    sg.add_argument("--sample")
    sg.add_argument("--out-dir", default="build/item329-air-render/generated")
    sg.add_argument("--json", action="store_true")
    sg.set_defaults(func=cmd_generate)

    si = sub.add_parser("import", help="offline import an existing project-owned fixture bundle")
    si.add_argument("--sample", required=True)
    si.add_argument("--bundle", required=True)
    si.add_argument("--out-dir", default="build/item329-air-render/imported")
    si.add_argument("--json", action="store_true")
    si.set_defaults(func=cmd_import)

    sa = sub.add_parser("accept", help="strict real-AIR fixture acceptance (2J provenance gate)")
    sa.add_argument("--sample", required=True)
    sa.add_argument("--bundle", required=True)
    sa.add_argument("--mesa-dir")
    sa.add_argument("--mesa-build")
    sa.add_argument("--work-dir")
    sa.add_argument("--json", action="store_true")
    sa.set_defaults(func=cmd_accept)

    sv = sub.add_parser("validate", help="offline strict verifier/production validation without Apple toolchain")
    sv.add_argument("--sample", required=True)
    sv.add_argument("--bundle", required=True)
    sv.add_argument("--mesa-dir")
    sv.add_argument("--mesa-build")
    sv.add_argument("--work-dir")
    sv.add_argument("--json", action="store_true")
    sv.set_defaults(func=cmd_validate)

    args = ap.parse_args(argv)
    try:
        return int(args.func(args))
    except FixtureError as exc:
        print(f"item329_air_render_fixtures: REJECT: {exc}", file=sys.stderr)
        return 3
    except Unavailable as exc:
        print(f"item329_air_render_fixtures: {exc}", file=sys.stderr)
        return 2
    except (RuntimeError, OSError) as exc:
        print(f"item329_air_render_fixtures: FAIL: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
