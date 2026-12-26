#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 AgnoyZ / NullArc Contributors
"""Offline Wave 7 Staging Verification & Rollback Dry-Run Checker (P13-E / Item 209).

Validates an assembled Wave 7 (`v0.9.0`) staging directory 100% offline with
zero live system mutations:

1. ``WAVE7-STAGING-MANIFEST.txt`` integrity: verifies every declared staged
   Mach-O artifact's UUID, CDHash, and SHA-256 matches the actual staged file,
   plus the ``kext_build`` header contract (``36``).
2. User-land component ABI & bundle contracts (``--mode userland``):
   - ``NVMTLDriver.bundle`` presence and ``codesign --verify --deep --strict``.
   - ``libnullarc_air_nir.dylib``: exact 6 exported symbols + exact 3 ``/usr/lib``
     system dylibs (Phase 15/16 ABI preserved).
   - ``libphxvcnvt.dylib`` (and nested ``NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib``
     and ``libnvencvt.dylib``): exact 18 exported symbols including
     ``_PhxVcnVtCreateInstance``, plus byte-identical SHA-256 / CDHash parity
     across all three copies.
   - Optional ``PhxVcnVideoDecoder.bundle``: exact 5 default clear codecs
     (``avc1``, ``avc3``, ``hvc1``, ``hev1``, ``av01``), 0 DRM/FairPlay fourccs,
     ``vp09`` excluded from the default bundle, hardware-accelerated flag, and
     ``_PhxVcnVideoDecoder_CreateInstance`` export.
   - Optional ``libnvmtl_translate.dylib``: exact 19 exported symbols including
     ``_nvmtl_translate_set_vertex_amplification_count`` (B-36 / Wave 7B ABI).
   - ``NMTrustList.kext/Contents/Info.plist``: exact unique CDHash count (default
     ``9``), 0 duplicates, covers every staged **userspace** trust Mach-O. Kexts are
     AuxKC/codesign-trusted and are intentionally NOT part of this userspace trust set.
3. Full-mode additions (``--mode full``): staged ``PhxBringup.kext`` with
   ``kKextBuild == 36`` (manifest header + staged plist + repo source invariant)
   validated via kext contracts / ``codesign`` -- its CDHash is NOT required inside
   ``NMTrustList.kext`` (which holds userspace Mach-O CDHashes only), AuxKC 5-kext
   preservation, and a reboot rollback bundle
   (``reboot-rollback/rollback-reboot.sh`` + ``reboot-rollback/README.txt``).
4. ``apply-wave7.sh`` and ``rollback-wave7.sh`` static & dry-run verification:
   - ``bash -n`` syntax clean and ``set -euo pipefail``.
   - Default ``--dry-run`` (refuses mutation without ``--apply`` + root guard).
   - Atomic same-volume ``renamex_np(..., RENAME_SWAP)`` / ``atomic_swap``; never
     overwrites or runs ``codesign`` in-place on live ``NVMTLDriver.bundle``.
   - Preserves ``nvrm610.conf`` hardlink inode (never overwrites/unlinks/moves it).
   - Backs up live binaries before swap; rebuilds AuxKC via ``kmutil`` preserving
     all 5 required kexts; never auto-reboots and never mutates EFI, NVRAM, SIP,
     or AMFI. User-land mode scripts never reference EFI or ``PhxBringup.kext``.
   - Runs ``bash apply-wave7.sh --dry-run`` and ``bash rollback-wave7.sh --dry-run``
     and verifies exit 0 + zero file mutations in the staging directory.
5. ``--self-test`` builds synthetic user-land and full staging trees in a
   temporary directory (0 live system reads, 0 GPU calls) and verifies both
   positive and failure-injection cases (wrong CDHash count, extra AIR-NIR
   export, wrong ``kKextBuild=37``, missing rollback script, ``vp09`` in the
   default 5-codec bundle, VCN byte-parity mismatch, translator ABI mismatch,
   unsafe in-place scripts).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from typing import Any, Callable, Mapping, Sequence

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import build_release_bundle as brb  # noqa: E402

CHECKER_SCHEMA = "nullarc-wave7-staging-check/1"
MODES: tuple[str, ...] = ("userland", "full")
EXPECTED_TRUST_CDHASH_COUNT = brb.EXPECTED_TRUST_CDHASH_COUNT  # 9
EXPECTED_KEXT_BUILD = brb.EXPECTED_KEXT_BUILD  # 36
REQUIRED_AUXKC_KEXTS: tuple[str, ...] = (
    "AppleMobileDevice",
    "HighPointIOP",
    "HighPointRR",
    "PhxAccel",
    "NMTrustList",
)
UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")
CDHASH_RE = re.compile(r"^[0-9a-f]{40}$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
KEXT_BUILD_LINE_RE = re.compile(r"^#?\s*kext_build\s*=\s*(\d+)\s*$")
MANIFEST_NAME = "WAVE7-STAGING-MANIFEST.txt"

# Required staged paths for a complete Wave 7 user-land staging package.
REQUIRED_USERLAND_ARTIFACTS: tuple[str, ...] = (
    "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
    "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib",
    "NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib",
    "libnullarc_air_nir.dylib",
    "libphxvcnvt.dylib",
)

# Optional user-land artifacts validated when staged.
OPTIONAL_USERLAND_ARTIFACTS: tuple[str, ...] = (
    "NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib",
    "vcn-plugin-bundle/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder",
)

# Full-mode (Phase B) additions on top of user-land artifacts.
REQUIRED_FULL_ARTIFACTS: tuple[str, ...] = (
    "PhxBringup.kext/Contents/MacOS/PhxBringup",
)

REBOOT_ROLLBACK_SCRIPT = "reboot-rollback/rollback-reboot.sh"
REBOOT_ROLLBACK_README = "reboot-rollback/README.txt"
VIDEO_DECODER_BUNDLE_REL = "vcn-plugin-bundle/PhxVcnVideoDecoder.bundle"
TRANSLATOR_REL = "NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib"


class StagingCheckError(ValueError):
    """Raised when a staging invariant fails."""


def _sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _strip_shell_comments(text: str) -> str:
    """Return non-comment lines of a shell script for static command inspection."""
    out: list[str] = []
    for line in text.splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        out.append(line)
    return "\n".join(out)


def _safe_relpath(rel: str) -> bool:
    parts = pathlib.PurePosixPath(rel).parts
    return bool(parts) and parts[0] != "/" and ".." not in parts


# ---------------------------------------------------------------------------
# 1. WAVE7-STAGING-MANIFEST.txt parser & cross-checker
# ---------------------------------------------------------------------------

def parse_wave7_manifest(text: str) -> tuple[list[dict[str, str]], dict[str, Any]]:
    """Parse ``WAVE7-STAGING-MANIFEST.txt`` records and header metadata.

    Supported line formats (comments starting with ``#`` ignored except header
    metadata lines):
    - ``artifact=<relpath> uuid=<UUID> cdhash=<40hex> sha256=<64hex>``
    - Markdown table rows: ``| `relpath` | `UUID` | `cdhash` | `sha256` |``
    - Header metadata: ``# kext_build=36`` (also accepts a bare ``kext_build=36``).
    """
    records: list[dict[str, str]] = []
    meta: dict[str, Any] = {"kext_build": None}
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        m_build = KEXT_BUILD_LINE_RE.match(line)
        if m_build:
            meta["kext_build"] = int(m_build.group(1))
            continue
        if line.startswith("#"):
            continue
        if "artifact=" in line and "uuid=" in line and "cdhash=" in line and "sha256=" in line:
            kv = dict(re.findall(r"([a-z0-9_]+)=([^\s|]+)", line))
            if {"artifact", "uuid", "cdhash", "sha256"}.issubset(kv):
                records.append(
                    {
                        "artifact": kv["artifact"].strip("`"),
                        "uuid": kv["uuid"].strip("`").upper(),
                        "cdhash": kv["cdhash"].strip("`").lower(),
                        "sha256": kv["sha256"].strip("`").lower(),
                    }
                )
                continue
        if line.startswith("|") and line.endswith("|"):
            cells = [c.strip().strip("`") for c in line.strip("|").split("|")]
            if (
                len(cells) >= 4
                and UUID_RE.match(cells[1])
                and CDHASH_RE.match(cells[2].lower())
                and SHA256_RE.match(cells[3].lower())
            ):
                records.append(
                    {
                        "artifact": cells[0],
                        "uuid": cells[1].upper(),
                        "cdhash": cells[2].lower(),
                        "sha256": cells[3].lower(),
                    }
                )
    return records, meta


def _required_artifacts_for_mode(mode: str) -> tuple[str, ...]:
    if mode == "full":
        return REQUIRED_USERLAND_ARTIFACTS + REQUIRED_FULL_ARTIFACTS
    return REQUIRED_USERLAND_ARTIFACTS


def verify_wave7_manifest(
    stage_dir: pathlib.Path,
    mode: str,
    *,
    expect_kext_build: int = EXPECTED_KEXT_BUILD,
) -> tuple[list[dict[str, Any]], dict[str, Any], list[str]]:
    errors: list[str] = []
    manifest_path = stage_dir / MANIFEST_NAME
    if not manifest_path.is_file():
        return [], {}, [f"missing {MANIFEST_NAME} in staging directory"]
    text = manifest_path.read_text(encoding="utf-8")
    records, meta = parse_wave7_manifest(text)
    if not records:
        return [], meta, [f"{MANIFEST_NAME} contains no valid staged artifact records"]

    kext_build = meta.get("kext_build")
    if mode == "full" and kext_build is None:
        errors.append(f"{MANIFEST_NAME} missing required 'kext_build={expect_kext_build}' header for full mode")
    elif kext_build is not None and kext_build != expect_kext_build:
        errors.append(
            f"{MANIFEST_NAME} kKextBuild={kext_build} (must remain {expect_kext_build})"
        )

    seen_paths: set[str] = set()
    verified: list[dict[str, Any]] = []
    for rec in records:
        rel = rec["artifact"]
        if not _safe_relpath(rel):
            errors.append(f"manifest unsafe artifact path: {rel!r}")
            continue
        if rel in seen_paths:
            errors.append(f"manifest duplicate artifact entry: {rel}")
            continue
        seen_paths.add(rel)
        if not UUID_RE.match(rec["uuid"]):
            errors.append(f"manifest invalid UUID for {rel}: {rec['uuid']}")
        if not CDHASH_RE.match(rec["cdhash"]):
            errors.append(f"manifest invalid CDHash for {rel}: {rec['cdhash']}")
        if not SHA256_RE.match(rec["sha256"]):
            errors.append(f"manifest invalid SHA-256 for {rel}: {rec['sha256']}")

        target = stage_dir / rel
        if not target.is_file():
            errors.append(f"manifest artifact missing on disk: {rel}")
            continue
        actual_sha = _sha256_file(target)
        if actual_sha != rec["sha256"]:
            errors.append(f"SHA-256 mismatch for {rel}: manifest={rec['sha256']} actual={actual_sha}")
        try:
            info = brb.parse_macho_info(target)
        except Exception as exc:  # noqa: BLE001
            errors.append(f"failed to parse Mach-O {rel}: {exc}")
            continue
        if not info.is_macho:
            errors.append(f"artifact is not a valid Mach-O binary: {rel} ({info.error})")
            continue
        if (info.uuid or "").upper() != rec["uuid"]:
            errors.append(f"UUID mismatch for {rel}: manifest={rec['uuid']} actual={info.uuid}")
        if (info.cdhash20 or "").lower() != rec["cdhash"]:
            errors.append(f"CDHash mismatch for {rel}: manifest={rec['cdhash']} actual={info.cdhash20}")
        verified.append(
            {
                "artifact": rel,
                "uuid": info.uuid,
                "cdhash": info.cdhash20,
                "sha256": actual_sha,
            }
        )

    for req in _required_artifacts_for_mode(mode):
        if req not in seen_paths:
            errors.append(f"manifest missing required Wave 7 artifact: {req}")

    for opt in OPTIONAL_USERLAND_ARTIFACTS:
        if (stage_dir / opt).is_file() and opt not in seen_paths:
            errors.append(f"staged optional artifact missing from manifest: {opt}")

    return verified, meta, errors


# ---------------------------------------------------------------------------
# 2. Component ABI, Trust-List Parity & Full-Mode Kext Verification
# ---------------------------------------------------------------------------

def _verify_source_kext_build(repo_root: pathlib.Path, expect: int = EXPECTED_KEXT_BUILD) -> list[str]:
    errors: list[str] = []
    header = repo_root / brb.KEXT_BUILD_HEADER_REL
    if not header.is_file():
        return [f"missing source invariant file: {brb.KEXT_BUILD_HEADER_REL}"]
    match = re.search(r"\bkKextBuild\s*=\s*(\d+)\s*;", header.read_text(encoding="utf-8"))
    if not match:
        errors.append(f"kKextBuild declaration not found in {brb.KEXT_BUILD_HEADER_REL}")
    else:
        actual = int(match.group(1))
        if actual != expect:
            errors.append(f"source kKextBuild={actual} (must remain {expect})")
    return errors


def verify_staged_components(
    stage_dir: pathlib.Path,
    mode: str,
    *,
    expect_trust_cdhashes: int = EXPECTED_TRUST_CDHASH_COUNT,
    codesign_runner: Callable[[pathlib.Path], tuple[bool, str]] | None = None,
    repo_root: pathlib.Path | None = None,
) -> tuple[dict[str, Any], list[str]]:
    errors: list[str] = []
    summary: dict[str, Any] = {}

    # 2a. libnullarc_air_nir.dylib exact 6 exports + 3 /usr/lib deps (Phase 15/16 ABI).
    air_nir_path = stage_dir / "libnullarc_air_nir.dylib"
    if not air_nir_path.is_file():
        errors.append("missing staged libnullarc_air_nir.dylib")
    else:
        try:
            air_info = brb.parse_macho_info(air_nir_path)
            exports = sorted(set(air_info.exported_symbols))
            expected_exports = sorted(brb.EXPECTED_AIR_NIR_SYMBOLS)
            if exports != expected_exports:
                errors.append(
                    f"libnullarc_air_nir.dylib exports mismatch: got {len(exports)} ({exports}) "
                    f"expected {len(expected_exports)} ({expected_exports})"
                )
            deps = sorted(set(air_info.dylibs))
            expected_deps = sorted(brb.EXPECTED_AIR_NIR_SYSLIBS)
            if deps != expected_deps:
                errors.append(
                    f"libnullarc_air_nir.dylib linked dylibs mismatch: got {deps} expected {expected_deps}"
                )
            if air_info.dylib_id and air_info.dylib_id != "@rpath/libnullarc_air_nir.dylib":
                errors.append(
                    f"libnullarc_air_nir.dylib install name mismatch: {air_info.dylib_id!r}"
                )
            summary["air_nir"] = {
                "uuid": air_info.uuid,
                "cdhash": air_info.cdhash20,
                "export_count": len(exports),
                "syslib_count": len(deps),
            }
        except Exception as exc:  # noqa: BLE001
            errors.append(f"libnullarc_air_nir.dylib Mach-O inspection failed: {exc}")

    # 2b. libphxvcnvt.dylib + nested libnmxvt.dylib / libnvencvt.dylib
    vcn_paths = (
        ("libphxvcnvt.dylib", stage_dir / "libphxvcnvt.dylib"),
        ("NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib", stage_dir / "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib"),
        ("NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib", stage_dir / "NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib"),
    )
    vcn_cdhashes: dict[str, str | None] = {}
    vcn_sha256: dict[str, str] = {}
    for label, path in vcn_paths:
        if not path.is_file():
            errors.append(f"missing staged VCN library: {label}")
            continue
        try:
            info = brb.parse_macho_info(path)
            vcn_cdhashes[label] = info.cdhash20
            vcn_sha256[label] = _sha256_file(path)
            exports = set(info.exported_symbols)
            if exports != brb.EXPECTED_VCNVT_EXPORTS:
                errors.append(
                    f"{label} exports mismatch: count={len(exports)} expected={len(brb.EXPECTED_VCNVT_EXPORTS)}"
                )
            if "_PhxVcnVtCreateInstance" not in exports:
                errors.append(f"{label} missing _PhxVcnVtCreateInstance export")
        except Exception as exc:  # noqa: BLE001
            errors.append(f"{label} Mach-O inspection failed: {exc}")
    unique_vcn_cd = {v for v in vcn_cdhashes.values() if v}
    if len(vcn_cdhashes) == 3 and len(unique_vcn_cd) != 1:
        errors.append(f"VCN plugin CDHash mismatch across libphxvcnvt/libnmxvt/libnvencvt: {vcn_cdhashes}")
    unique_vcn_sha = set(vcn_sha256.values())
    if len(vcn_sha256) == 3 and len(unique_vcn_sha) != 1:
        errors.append(
            "VCN plugin byte parity FAILED: libphxvcnvt.dylib/libnmxvt.dylib/libnvencvt.dylib are not byte-identical"
        )
    summary["vcn"] = {
        "copies": len(vcn_cdhashes),
        "shared_cdhash": next(iter(unique_vcn_cd), None) if len(unique_vcn_cd) == 1 else None,
        "byte_identical": len(vcn_sha256) == 3 and len(unique_vcn_sha) == 1,
        "expected_exports": len(brb.EXPECTED_VCNVT_EXPORTS),
    }

    # 2c. Optional PhxVcnVideoDecoder.bundle (exact 5 default clear codecs, 0 DRM, no vp09).
    vdec_bundle = stage_dir / VIDEO_DECODER_BUNDLE_REL
    vdec_plist = vdec_bundle / "Contents/Info.plist"
    vdec_bin = vdec_bundle / "Contents/MacOS/PhxVcnVideoDecoder"
    if vdec_bundle.exists():
        if not vdec_plist.is_file() or not vdec_bin.is_file():
            errors.append(f"incomplete staged {VIDEO_DECODER_BUNDLE_REL} (Info.plist + binary required)")
        else:
            try:
                pl = plistlib.loads(vdec_plist.read_bytes())
                codec_list: list[str] = []
                encoder_codecs: list[str] = []
                impls = pl.get("CMClassImplementations")
                if isinstance(impls, list) and impls:
                    for idx, impl in enumerate(impls):
                        if not isinstance(impl, Mapping):
                            errors.append(
                                f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}] is not a dict"
                            )
                            continue
                        matching = impl.get("CMMatchingInfo")
                        if not isinstance(matching, Mapping):
                            errors.append(
                                f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}] missing CMMatchingInfo"
                            )
                            continue
                        ct = matching.get("VTCodecType")
                        if isinstance(ct, str) and ct:
                            if impl.get("CMClassID") == "com.apple.videotoolbox.videoencoder":
                                encoder_codecs.append(ct.lower())
                                if impl.get("CMFactoryFunction") != "PhxVcnVideoEncoder_CreateInstance":
                                    errors.append(
                                        f"PhxVcnVideoDecoder.bundle: encoder codec {ct!r} must use "
                                        "PhxVcnVideoEncoder_CreateInstance"
                                    )
                                if matching.get("VTIsHardwareAccelerated") is not True:
                                    errors.append(
                                        f"PhxVcnVideoDecoder.bundle: encoder codec {ct!r} must set "
                                        "VTIsHardwareAccelerated=true"
                                    )
                                continue
                            codec_list.append(ct.lower())
                            if matching.get("VTIsHardwareAccelerated") is not True:
                                errors.append(
                                    f"PhxVcnVideoDecoder.bundle: codec {ct!r} must set VTIsHardwareAccelerated=true"
                                )
                if encoder_codecs and sorted(encoder_codecs) != ["avc1", "hvc1"]:
                    errors.append(
                        "PhxVcnVideoDecoder.bundle: hardware encoder set must be exactly avc1, hvc1; "
                        f"got {sorted(encoder_codecs)}"
                    )
                if not codec_list:
                    codecs = pl.get("VideoDecoderSpecification") or pl.get("CodecTypes") or []
                    if isinstance(codecs, dict):
                        codec_list = [str(k).lower() for k in codecs.keys()]
                    elif isinstance(codecs, list):
                        codec_list = [str(x).lower() for x in codecs]
                if not codec_list and isinstance(pl.get("VideoDecoderList"), list):
                    codec_list = [
                        str(item.get("CodecType") or "").lower()
                        for item in pl["VideoDecoderList"]
                        if isinstance(item, Mapping) and item.get("CodecType")
                    ]
                drm_hits = [c for c in codec_list if c in brb.FORBIDDEN_DRM_FOURCCS]
                if drm_hits:
                    errors.append(f"PhxVcnVideoDecoder.bundle contains forbidden DRM fourccs: {drm_hits}")
                missing_clear = [c for c in brb.EXPECTED_DEFAULT_CODECS if c not in codec_list]
                if missing_clear:
                    errors.append(f"PhxVcnVideoDecoder.bundle missing default clear codecs: {missing_clear}")
                extra_codecs = sorted(set(codec_list) - set(brb.EXPECTED_DEFAULT_CODECS))
                if extra_codecs:
                    errors.append(
                        "PhxVcnVideoDecoder.bundle default 5-codec set violated; unexpected codec(s): "
                        + ", ".join(extra_codecs)
                    )
                vdec_info = brb.parse_macho_info(vdec_bin)
                if "_PhxVcnVideoDecoder_CreateInstance" not in set(vdec_info.exported_symbols):
                    errors.append("PhxVcnVideoDecoder missing _PhxVcnVideoDecoder_CreateInstance export")
                if encoder_codecs and "_PhxVcnVideoEncoder_CreateInstance" not in set(vdec_info.exported_symbols):
                    errors.append("PhxVcnVideoDecoder missing _PhxVcnVideoEncoder_CreateInstance export")
                summary["video_decoder"] = {
                    "staged": True,
                    "codecs": codec_list,
                    "encoder_codecs": sorted(encoder_codecs),
                    "drm_count": len(drm_hits),
                    "cdhash": vdec_info.cdhash20,
                }
            except Exception as exc:  # noqa: BLE001
                errors.append(f"PhxVcnVideoDecoder.bundle inspection failed: {exc}")
    else:
        summary["video_decoder"] = {"staged": False, "codecs": [], "drm_count": 0, "cdhash": None}

    # 2d. Optional libnvmtl_translate.dylib (exact 19-export B-36 ABI when staged).
    translator_path = stage_dir / TRANSLATOR_REL
    if translator_path.is_file():
        try:
            t_info = brb.parse_macho_info(translator_path)
            t_exports = set(t_info.exported_symbols)
            expected_t = set(brb.EXPECTED_TRANSLATOR_EXPORTS)
            if t_exports != expected_t:
                missing_t = sorted(expected_t - t_exports)
                extra_t = sorted(t_exports - expected_t)
                errors.append(
                    "libnvmtl_translate.dylib exports mismatch (expected exact 19 symbols incl. "
                    f"_nvmtl_translate_set_vertex_amplification_count): missing={missing_t} extra={extra_t}"
                )
            if "_nvmtl_translate_set_vertex_amplification_count" not in t_exports:
                errors.append(
                    "libnvmtl_translate.dylib missing _nvmtl_translate_set_vertex_amplification_count export"
                )
            if t_info.dylib_id and t_info.dylib_id != brb.TRANSLATOR_INSTALL_NAME:
                errors.append(
                    f"libnvmtl_translate.dylib install name mismatch: {t_info.dylib_id!r} "
                    f"(expected {brb.TRANSLATOR_INSTALL_NAME!r})"
                )
            summary["translator"] = {
                "staged": True,
                "export_count": len(t_exports),
                "cdhash": t_info.cdhash20,
            }
        except Exception as exc:  # noqa: BLE001
            errors.append(f"libnvmtl_translate.dylib Mach-O inspection failed: {exc}")
    else:
        summary["translator"] = {"staged": False, "export_count": 0, "cdhash": None}

    # 2e. NMTrustList.kext CDHash count + parity against every staged trust binary.
    trust_plist = stage_dir / "NMTrustList.kext/Contents/Info.plist"
    if not trust_plist.is_file():
        errors.append("missing staged NMTrustList.kext/Contents/Info.plist")
    else:
        try:
            tpl = plistlib.loads(trust_plist.read_bytes())
            pers = tpl.get("IOKitPersonalities", {})
            raw_list = None
            if isinstance(pers, Mapping):
                for pval in pers.values():
                    if isinstance(pval, Mapping) and "NMTrustCDHashes" in pval:
                        raw_list = pval["NMTrustCDHashes"]
                        break
            if raw_list is None:
                raw_list = tpl.get("NMTrustCDHashes")
            if not isinstance(raw_list, list):
                errors.append("NMTrustList.kext Info.plist missing NMTrustCDHashes array")
            else:
                norm_list: list[str] = []
                for entry in raw_list:
                    if isinstance(entry, bytes):
                        h = entry.hex().lower()
                    elif isinstance(entry, str):
                        h = entry.strip().lower()
                    else:
                        errors.append(f"NMTrustCDHashes has non-hex/bytes entry: {type(entry).__name__}")
                        continue
                    if not CDHASH_RE.match(h):
                        errors.append(f"NMTrustCDHashes invalid 40-hex entry: {h!r}")
                    norm_list.append(h)
                if len(norm_list) != len(set(norm_list)):
                    errors.append("NMTrustList.kext contains duplicate CDHashes")
                if len(set(norm_list)) != expect_trust_cdhashes:
                    errors.append(
                        f"NMTrustList.kext unique CDHash count={len(set(norm_list))} "
                        f"expected={expect_trust_cdhashes}"
                    )
                trust_set = set(norm_list)
                trust_images = list(REQUIRED_USERLAND_ARTIFACTS)
                for opt in OPTIONAL_USERLAND_ARTIFACTS:
                    if (stage_dir / opt).is_file():
                        trust_images.append(opt)
                # NMTrustList.kext holds ONLY userspace Mach-O CDHashes (exact 9 unique
                # across the 11 userspace trust images). Kexts such as PhxBringup.kext are
                # trusted via AuxKC + codesign + kKextBuild=36 and are validated in §2f;
                # their CDHashes are intentionally NOT part of the NMTrustList trust set.
                for rel in trust_images:
                    p = stage_dir / rel
                    if p.is_file():
                        cd = brb.parse_macho_info(p).cdhash20
                        if not cd or cd.lower() not in trust_set:
                            errors.append(f"staged Mach-O CDHash missing from NMTrustList.kext: {rel} ({cd})")
                summary["trust_list"] = {
                    "unique_cdhashes": len(trust_set),
                    "expected_cdhashes": expect_trust_cdhashes,
                }
        except Exception as exc:  # noqa: BLE001
            errors.append(f"NMTrustList.kext Info.plist parsing failed: {exc}")

    # 2f. Full mode: PhxBringup.kext kKextBuild=36 contract.
    if mode == "full":
        kext_plist = stage_dir / "PhxBringup.kext/Contents/Info.plist"
        kext_bin = stage_dir / "PhxBringup.kext/Contents/MacOS/PhxBringup"
        if not kext_plist.is_file() or not kext_bin.is_file():
            errors.append("full mode requires staged PhxBringup.kext (Info.plist + Contents/MacOS/PhxBringup)")
        else:
            try:
                kpl = plistlib.loads(kext_plist.read_bytes())
                if kpl.get("CFBundleExecutable") != "PhxBringup":
                    errors.append(
                        f"PhxBringup.kext: CFBundleExecutable must be 'PhxBringup' (got {kpl.get('CFBundleExecutable')!r})"
                    )
                if not kpl.get("CFBundleIdentifier"):
                    errors.append("PhxBringup.kext: missing CFBundleIdentifier")
                plist_build = kpl.get("NullArcKextBuild", kpl.get("PhxKextBuild"))
                if plist_build is not None and int(plist_build) != EXPECTED_KEXT_BUILD:
                    errors.append(
                        f"PhxBringup.kext plist kKextBuild={plist_build} (must remain {EXPECTED_KEXT_BUILD})"
                    )
                kinfo = brb.parse_macho_info(kext_bin)
                if not kinfo.is_macho:
                    errors.append("PhxBringup.kext binary is not a valid Mach-O")
                summary["phxbringup_kext"] = {
                    "staged": True,
                    "kext_build": EXPECTED_KEXT_BUILD,
                    "uuid": kinfo.uuid,
                    "cdhash": kinfo.cdhash20,
                }
            except Exception as exc:  # noqa: BLE001
                errors.append(f"PhxBringup.kext inspection failed: {exc}")
        source_root = repo_root if repo_root is not None else REPO_ROOT
        errors.extend(_verify_source_kext_build(source_root))

        if not (stage_dir / REBOOT_ROLLBACK_SCRIPT).is_file():
            errors.append(f"full mode missing reboot rollback bundle script: {REBOOT_ROLLBACK_SCRIPT}")
        rb_readme = stage_dir / REBOOT_ROLLBACK_README
        if not rb_readme.is_file() or not rb_readme.read_text(encoding="utf-8").strip():
            errors.append(f"full mode missing/empty reboot rollback bundle doc: {REBOOT_ROLLBACK_README}")

    # 2g. codesign --verify --deep --strict on staged bundles.
    bundle_targets = [
        stage_dir / "NVMTLDriver.bundle",
        stage_dir / "NMTrustList.kext",
    ]
    if vdec_bundle.exists():
        bundle_targets.append(vdec_bundle)
    if mode == "full":
        bundle_targets.append(stage_dir / "PhxBringup.kext")
    cs_results: dict[str, str] = {}
    for target in bundle_targets:
        if not target.exists():
            errors.append(f"missing bundle for codesign verification: {target.name}")
            continue
        if codesign_runner is not None:
            ok, msg = codesign_runner(target)
        else:
            ok, msg = _default_codesign_verify(target)
        cs_results[target.name] = "PASS" if ok else f"FAIL ({msg})"
        if not ok:
            errors.append(f"codesign --verify --deep --strict failed on {target.name}: {msg}")
    summary["codesign"] = cs_results

    return summary, errors


def _default_codesign_verify(target: pathlib.Path) -> tuple[bool, str]:
    codesign = shutil.which("codesign")
    if not codesign:
        return False, "codesign tool not found"
    proc = subprocess.run(
        [codesign, "--verify", "--deep", "--strict", str(target)],
        capture_output=True,
        text=True,
        timeout=30,
    )
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip().splitlines()
        return False, detail[0] if detail else f"rc={proc.returncode}"
    return True, "ok"


# ---------------------------------------------------------------------------
# 3. apply-wave7.sh / rollback-wave7.sh Static Contract & Dry-Run Verification
# ---------------------------------------------------------------------------

def verify_script_contract(
    script_path: pathlib.Path,
    *,
    role: str,
    mode: str,
    label: str | None = None,
    require_reboot_bundle_ref: bool = True,
) -> tuple[dict[str, Any], list[str]]:
    """Static safety & invariant check for Wave 7 apply/rollback scripts."""
    name = label or script_path.name
    errors: list[str] = []
    if not script_path.is_file():
        return {"exists": False}, [f"missing {name}"]

    text = script_path.read_text(encoding="utf-8")
    code = _strip_shell_comments(text)

    # 1. bash -n syntax check
    proc = subprocess.run(["bash", "-n", str(script_path)], capture_output=True, text=True, timeout=15)
    syntax_ok = proc.returncode == 0
    if not syntax_ok:
        errors.append(f"{name} failed bash -n: {(proc.stderr or proc.stdout).strip()}")

    # 2. Strict mode
    if "set -euo pipefail" not in code:
        errors.append(f"{name} missing 'set -euo pipefail'")

    # 3. Default dry-run + explicit --apply + root guard
    if "--dry-run" not in text or "--apply" not in text:
        errors.append(f"{name} must support --dry-run (default) and explicit --apply")
    if not re.search(r"(?:id\s+-u|EUID)", code):
        errors.append(f"{name} missing root UID check (id -u / EUID) before --apply")

    # 4. Atomic RENAME_SWAP / atomic_swap helper required
    if not re.search(r"\b(atomic_swap|RENAME_SWAP|renamex_np)\b", text):
        errors.append(f"{name} must use atomic RENAME_SWAP / atomic_swap helper")

    # 5. NEVER codesign or overwrite live NVMTLDriver.bundle in place
    if re.search(
        r"codesign\b[^\n]*(?:/System|/Library|/Users/Shared/PhxGPU|/Users/Shared/nvmtl)[^\n]*NVMTLDriver\.bundle",
        code,
    ):
        errors.append(f"{name} runs codesign in-place on live NVMTLDriver.bundle (forbidden: SIGBUS)")
    if re.search(r"\b(?:cp|ditto|rsync|install)\b[^\n]*NVMTLDriver\.bundle/?\s*$", code, flags=re.MULTILINE):
        errors.append(f"{name} appears to overwrite live NVMTLDriver.bundle in-place instead of atomic swap")

    # 6. Preserve nvrm610.conf inode (never mv/rm/cp/unlink over nvrm610.conf; must check inode)
    if re.search(r"\b(?:mv|rm|unlink|cp|ditto)\b[^\n]*nvrm610\.conf", code):
        errors.append(f"{name} mutates/replaces nvrm610.conf (must preserve hardlink inode)")
    if "nvrm610.conf" not in text or not re.search(r"\b(?:stat|inode)\b", text, flags=re.IGNORECASE):
        errors.append(f"{name} must verify nvrm610.conf hardlink inode preservation")

    # 7. Backup before swap (required in apply-wave7.sh)
    if role == "apply":
        if not re.search(r"\bbackup\b", text, flags=re.IGNORECASE):
            errors.append(f"{name} must back up current live bundles/AuxKC before swap")

    # 8. 5-kext AuxKC rebuild preservation
    if "kmutil" not in code:
        errors.append(f"{name} must rebuild AuxKC via kmutil")
    missing_kexts = [k for k in REQUIRED_AUXKC_KEXTS if k not in text]
    if missing_kexts:
        errors.append(f"{name} missing required AuxKC kext preservation checks: {missing_kexts}")

    # 9. Zero auto-reboot & zero EFI/NVRAM/SIP/AMFI mutation
    if re.search(r"(?:^|[;&|]\s*)(?:sudo\s+)?(?:/sbin/)?(?:reboot|shutdown|halt)\b", code, flags=re.MULTILINE):
        errors.append(f"{name} invokes reboot/shutdown (forbidden; reboot is owner-controlled)")
    if re.search(r"\b(?:nvram|csrutil|diskutil\s+mount\s+EFI)\b", code):
        errors.append(f"{name} mutates NVRAM/SIP/EFI (forbidden)")

    # 10. Mode-specific contracts
    if mode == "userland":
        if re.search(r"/Volumes/EFI|EFI/OC|PhxBringup\.kext", code):
            errors.append(f"{name} is user-land-only and must not touch EFI or PhxBringup.kext")
    elif mode == "full":
        if "PhxBringup.kext" not in text:
            errors.append(f"{name} full mode must reference staged PhxBringup.kext")
        if require_reboot_bundle_ref and "reboot-rollback" not in text:
            errors.append(f"{name} full mode must reference the reboot-rollback bundle")

    return {
        "exists": True,
        "bash_syntax_ok": syntax_ok,
        "role": role,
        "mode": mode,
    }, errors


def _dir_fingerprint(root: pathlib.Path) -> dict[str, str]:
    fp: dict[str, str] = {}
    for p in sorted(root.rglob("*")):
        rel = p.relative_to(root).as_posix()
        if p.is_file():
            fp[rel] = _sha256_file(p)
        elif p.is_dir():
            fp[rel + "/"] = "DIR"
    return fp


def verify_scripts_dry_run(stage_dir: pathlib.Path) -> tuple[dict[str, Any], list[str]]:
    """Run ``apply-wave7.sh --dry-run`` and ``rollback-wave7.sh --dry-run`` offline and confirm 0 mutations."""
    errors: list[str] = []
    results: dict[str, Any] = {}
    before_fp = _dir_fingerprint(stage_dir)
    nvrm_path = stage_dir / "nvrm610.conf"
    nvrm_before = _sha256_file(nvrm_path) if nvrm_path.is_file() else None

    for name in ("apply-wave7.sh", "rollback-wave7.sh"):
        script = stage_dir / name
        if not script.is_file():
            errors.append(f"cannot dry-run missing {name}")
            continue
        proc = subprocess.run(
            ["bash", str(script), "--dry-run"],
            cwd=str(stage_dir),
            capture_output=True,
            text=True,
            timeout=30,
        )
        ok = proc.returncode == 0
        results[name] = {
            "returncode": proc.returncode,
            "ok": ok,
            "stdout_lines": len(proc.stdout.splitlines()),
        }
        if not ok:
            tail = (proc.stderr or proc.stdout or "").strip().splitlines()[-3:]
            errors.append(f"{name} --dry-run failed (rc={proc.returncode}): {' | '.join(tail)}")

    after_fp = _dir_fingerprint(stage_dir)
    if before_fp != after_fp:
        errors.append("dry-run execution mutated files inside the staging directory")
    results["staging_dir_unchanged"] = before_fp == after_fp
    if nvrm_path.is_file():
        nvrm_after = _sha256_file(nvrm_path)
        results["nvrm610_conf_untouched"] = nvrm_before == nvrm_after
        if nvrm_before != nvrm_after:
            errors.append("dry-run execution mutated staged nvrm610.conf")
    else:
        results["nvrm610_conf_untouched"] = None
    return results, errors


# ---------------------------------------------------------------------------
# 4. Top-level Staging Directory Verifier
# ---------------------------------------------------------------------------

def verify_wave7_staging(
    stage_dir: str | pathlib.Path,
    *,
    mode: str = "userland",
    expect_trust_cdhashes: int = EXPECTED_TRUST_CDHASH_COUNT,
    run_dry_run_scripts: bool = True,
    codesign_runner: Callable[[pathlib.Path], tuple[bool, str]] | None = None,
    repo_root: str | pathlib.Path | None = None,
) -> dict[str, Any]:
    if mode not in MODES:
        raise StagingCheckError(f"invalid mode {mode!r}; expected one of {MODES}")
    root = pathlib.Path(stage_dir).resolve()
    errors: list[str] = []
    if not root.is_dir():
        return {
            "schema": CHECKER_SCHEMA,
            "mode": mode,
            "passed": False,
            "errors": [f"staging directory does not exist: {root.name}"],
        }

    manifest_records, manifest_meta, manifest_errs = verify_wave7_manifest(root, mode)
    errors.extend(manifest_errs)

    comp_summary, comp_errs = verify_staged_components(
        root,
        mode,
        expect_trust_cdhashes=expect_trust_cdhashes,
        codesign_runner=codesign_runner,
        repo_root=pathlib.Path(repo_root).resolve() if repo_root else None,
    )
    errors.extend(comp_errs)

    apply_info, apply_errs = verify_script_contract(root / "apply-wave7.sh", role="apply", mode=mode)
    rollback_info, rollback_errs = verify_script_contract(
        root / "rollback-wave7.sh", role="rollback", mode=mode
    )
    errors.extend(apply_errs)
    errors.extend(rollback_errs)

    reboot_rb_info: dict[str, Any] = {}
    if mode == "full" and (root / REBOOT_ROLLBACK_SCRIPT).is_file():
        reboot_rb_info, rb_errs = verify_script_contract(
            root / REBOOT_ROLLBACK_SCRIPT,
            role="rollback",
            mode="full",
            label=REBOOT_ROLLBACK_SCRIPT,
            require_reboot_bundle_ref=False,
        )
        errors.extend(rb_errs)

    dry_run_info: dict[str, Any] = {}
    if run_dry_run_scripts:
        dry_run_info, dry_errs = verify_scripts_dry_run(root)
        errors.extend(dry_errs)

    return {
        "schema": CHECKER_SCHEMA,
        "mode": mode,
        "passed": len(errors) == 0,
        "manifest_record_count": len(manifest_records),
        "manifest_records": manifest_records,
        "manifest_kext_build": manifest_meta.get("kext_build"),
        "components": comp_summary,
        "scripts": {
            "apply": apply_info,
            "rollback": rollback_info,
            "reboot_rollback": reboot_rb_info,
            "dry_run": dry_run_info,
        },
        "errors": errors,
    }


# ---------------------------------------------------------------------------
# 5. Synthetic Offline Wave 7 Staging Fixture Builder (Zero Live Mutations)
# ---------------------------------------------------------------------------

def _make_synthetic_script(role: str, mode: str) -> str:
    verb = "apply" if role == "apply" else "rollback"
    backup_block = (
        '  echo "[dry-run] backup live NVMTLDriver.bundle, libnullarc_air_nir.dylib, '
        'libphxvcnvt.dylib, NMTrustList.kext, AuxiliaryKernelExtensions.kc"\n'
        if role == "apply"
        else '  echo "[dry-run] restore backed-up live binaries and NMTrustList.kext"\n'
    )
    full_block = (
        '  echo "[dry-run] full mode: stage PhxBringup.kext + reboot-rollback/rollback-reboot.sh (manual owner-controlled reboot)"\n'
        if mode == "full"
        else ""
    )
    return f"""#!/usr/bin/env bash
set -euo pipefail
# NullArc Wave 7 {mode} {verb} script (synthetic offline fixture)
MODE="dry-run"
for arg in "$@"; do
  case "$arg" in
    --dry-run) MODE="dry-run" ;;
    --apply) MODE="apply" ;;
    *) echo "unknown arg: $arg" >&2; exit 2 ;;
  esac
done

REQUIRED_KEXTS=(AppleMobileDevice HighPointIOP HighPointRR PhxAccel NMTrustList)
NVRM_CONF="/Users/Shared/nvmtl/nvrm610.conf"

if [[ "$MODE" == "dry-run" ]]; then
  echo "[dry-run] {verb}-wave7.sh ({mode}): zero live mutations"
{backup_block}{full_block}  echo "[dry-run] verify nvrm610.conf inode unchanged via stat -f %i"
  echo "[dry-run] atomic_swap (renamex_np RENAME_SWAP) NVMTLDriver.bundle, libnullarc_air_nir.dylib, libphxvcnvt.dylib, NMTrustList.kext"
  echo "[dry-run] kmutil create preserving: ${{REQUIRED_KEXTS[*]}}"
  exit 0
fi

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERROR: --apply requires root" >&2
  exit 1
fi

INODE_BEFORE="$(stat -f %i "$NVRM_CONF")"
./bin/atomic_swap --verify-only NVMTLDriver.bundle /Library/GPUBundles/NVMTLDriver.bundle
kmutil create --help >/dev/null
INODE_AFTER="$(stat -f %i "$NVRM_CONF")"
[[ "$INODE_BEFORE" == "$INODE_AFTER" ]]
"""


def _make_synthetic_reboot_rollback_script() -> str:
    return """#!/usr/bin/env bash
set -euo pipefail
# NullArc Wave 7 full-mode reboot rollback bundle (synthetic offline fixture)
MODE="dry-run"
for arg in "$@"; do
  case "$arg" in
    --dry-run) MODE="dry-run" ;;
    --apply) MODE="apply" ;;
    *) echo "unknown arg: $arg" >&2; exit 2 ;;
  esac
done

REQUIRED_KEXTS=(AppleMobileDevice HighPointIOP HighPointRR PhxAccel NMTrustList)
NVRM_CONF="/Users/Shared/nvmtl/nvrm610.conf"

if [[ "$MODE" == "dry-run" ]]; then
  echo "[dry-run] rollback-reboot.sh: restore previous PhxBringup.kext, NMTrustList.kext and AuxKC, zero live mutations"
  echo "[dry-run] backup restore plan for PhxBringup.kext and NMTrustList.kext"
  echo "[dry-run] verify nvrm610.conf inode unchanged via stat -f %i"
  echo "[dry-run] atomic_swap (renamex_np RENAME_SWAP) previous binaries"
  echo "[dry-run] kmutil create preserving: ${REQUIRED_KEXTS[*]}"
  exit 0
fi

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERROR: --apply requires root" >&2
  exit 1
fi

INODE_BEFORE="$(stat -f %i "$NVRM_CONF")"
./bin/atomic_swap --verify-only PhxBringup.kext /Library/Extensions/PhxBringup.kext
kmutil create --help >/dev/null
INODE_AFTER="$(stat -f %i "$NVRM_CONF")"
[[ "$INODE_BEFORE" == "$INODE_AFTER" ]]
"""


def build_synthetic_wave7_staging(
    stage_dir: pathlib.Path,
    *,
    mode: str = "userland",
    repo_root: pathlib.Path | None = None,
) -> pathlib.Path:
    """Create a complete synthetic Wave 7 staging tree (100% offline, 0 live touches)."""
    if mode not in MODES:
        raise StagingCheckError(f"invalid mode {mode!r}")
    stage_dir.mkdir(parents=True, exist_ok=True)

    # 1. Synthetic Mach-O binaries with valid UUIDs, CDHashes, exports, and dylib deps.
    driver_path = stage_dir / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
    driver_path.parent.mkdir(parents=True, exist_ok=True)
    driver_bytes, _, _ = brb.build_synthetic_macho(
        b"wave7-nvmtl-driver",
        uuid_bytes=bytes.fromhex("11111111222233334444555566670001"),
        dylibs=["/usr/lib/libSystem.B.dylib"],
        exported_symbols=["_NVMTLCreateDevice"],
    )
    driver_path.write_bytes(driver_bytes)
    (stage_dir / "NVMTLDriver.bundle/Contents/Info.plist").write_bytes(
        plistlib.dumps({"CFBundleIdentifier": "com.nullmoth.NVMTLDriver", "CFBundleExecutable": "NVMTLDriver"})
    )

    air_nir_path = stage_dir / "libnullarc_air_nir.dylib"
    air_nir_bytes, _, _ = brb.build_synthetic_macho(
        b"wave7-air-nir",
        uuid_bytes=bytes.fromhex("11111111222233334444555566670002"),
        dylib_id="@rpath/libnullarc_air_nir.dylib",
        dylibs=list(brb.EXPECTED_AIR_NIR_SYSLIBS),
        exported_symbols=list(brb.EXPECTED_AIR_NIR_SYMBOLS),
    )
    air_nir_path.write_bytes(air_nir_bytes)

    # Shared VCN plugin bytes across libphxvcnvt.dylib + nested libnmxvt.dylib + libnvencvt.dylib
    vcn_bytes, _, _ = brb.build_synthetic_macho(
        b"wave7-phxvcnvt",
        uuid_bytes=bytes.fromhex("11111111222233334444555566670003"),
        dylib_id="@rpath/libphxvcnvt.dylib",
        dylibs=["/usr/lib/libSystem.B.dylib"],
        exported_symbols=sorted(brb.EXPECTED_VCNVT_EXPORTS),
    )
    for rel in (
        "libphxvcnvt.dylib",
        "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib",
        "NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib",
    ):
        p = stage_dir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(vcn_bytes)

    # Optional translator dylib (19-export B-36 ABI).
    translator_path = stage_dir / TRANSLATOR_REL
    translator_bytes, _, _ = brb.build_synthetic_macho(
        b"wave7-nvmtl-translate",
        uuid_bytes=bytes.fromhex("11111111222233334444555566670005"),
        dylib_id=brb.TRANSLATOR_INSTALL_NAME,
        dylibs=["/usr/lib/libSystem.B.dylib"],
        exported_symbols=sorted(brb.EXPECTED_TRANSLATOR_EXPORTS),
    )
    translator_path.write_bytes(translator_bytes)

    # Optional PhxVcnVideoDecoder.bundle (exact 5 default clear codecs, 0 DRM).
    vdec_bin = stage_dir / f"{VIDEO_DECODER_BUNDLE_REL}/Contents/MacOS/PhxVcnVideoDecoder"
    vdec_bin.parent.mkdir(parents=True, exist_ok=True)
    vdec_bytes, _, _ = brb.build_synthetic_macho(
        b"wave7-video-decoder",
        uuid_bytes=bytes.fromhex("11111111222233334444555566670004"),
        dylibs=["/usr/lib/libSystem.B.dylib"],
        exported_symbols=[
            "_PhxVcnVideoDecoder_CreateInstance",
            "_PhxVcnVideoDecoder_EnsureRegistered",
            "_PhxVcnPluginProcessAllowed",
            "_PhxVcnPluginPathIsRootOwnedSafe",
            "_PhxVcnPluginEvaluateGateWithConf",
        ],
    )
    vdec_bin.write_bytes(vdec_bytes)
    (vdec_bin.parents[1] / "Info.plist").write_bytes(
        plistlib.dumps(
            {
                "CFBundleIdentifier": "org.nullarc.PhxVcnVideoDecoder",
                "CFBundleExecutable": "PhxVcnVideoDecoder",
                "CMClassImplementations": [
                    {
                        "CMClassID": "com.apple.videotoolbox.videodecoder",
                        "CMClassImplementationID": f"org.nullarc.phxvcnvt.plugin.{c}",
                        "CMFactoryFunction": "PhxVcnVideoDecoder_CreateInstance",
                        "CMMatchingInfo": {
                            "VTCodecType": c,
                            "VTIsHardwareAccelerated": True,
                            "VTRating": 1100,
                        },
                    }
                    for c in brb.EXPECTED_DEFAULT_CODECS
                ],
            }
        )
    )

    # Full-mode PhxBringup.kext (kKextBuild=36).
    manifest_artifacts: list[str] = list(REQUIRED_USERLAND_ARTIFACTS)
    if (stage_dir / OPTIONAL_USERLAND_ARTIFACTS[0]).is_file():
        manifest_artifacts.append(OPTIONAL_USERLAND_ARTIFACTS[0])
    if (stage_dir / OPTIONAL_USERLAND_ARTIFACTS[1]).is_file():
        manifest_artifacts.append(OPTIONAL_USERLAND_ARTIFACTS[1])
    if mode == "full":
        kext_bin = stage_dir / "PhxBringup.kext/Contents/MacOS/PhxBringup"
        kext_bin.parent.mkdir(parents=True, exist_ok=True)
        kext_bytes, _, _ = brb.build_synthetic_macho(
            b"wave7-phxbringup-kext",
            uuid_bytes=bytes.fromhex("11111111222233334444555566670006"),
            dylibs=["/usr/lib/libSystem.B.dylib"],
            exported_symbols=["_PhxBringupStart"],
        )
        kext_bin.write_bytes(kext_bytes)
        (stage_dir / "PhxBringup.kext/Contents/Info.plist").write_bytes(
            plistlib.dumps(
                {
                    "CFBundleIdentifier": "com.nullarc.PhxBringup",
                    "CFBundleExecutable": "PhxBringup",
                    "CFBundlePackageType": "KEXT",
                    "NullArcKextBuild": EXPECTED_KEXT_BUILD,
                }
            )
        )
        manifest_artifacts.append(REQUIRED_FULL_ARTIFACTS[0])

    # 2. NMTrustList.kext preview: exact 9 unique USERSPACE CDHashes only.
    # Kexts (PhxBringup.kext) are AuxKC/codesign-trusted and must NOT appear here.
    kext_cdhashes: list[str] = []
    staged_cdhashes: list[str] = []
    manifest_lines = [
        "# WAVE7-STAGING-MANIFEST.txt (synthetic offline fixture)",
        f"# kext_build={EXPECTED_KEXT_BUILD}",
        "# artifact | uuid | cdhash | sha256",
    ]
    for rel in manifest_artifacts:
        p = stage_dir / rel
        info = brb.parse_macho_info(p)
        assert info.uuid and info.cdhash20
        if rel in REQUIRED_FULL_ARTIFACTS:
            # Kext binary: recorded in the manifest but deliberately excluded from the
            # userspace-only NMTrustList trust set (AuxKC + codesign trust it instead).
            kext_cdhashes.append(info.cdhash20)
        elif info.cdhash20 not in staged_cdhashes:
            staged_cdhashes.append(info.cdhash20)
        manifest_lines.append(
            f"artifact={rel} uuid={info.uuid} cdhash={info.cdhash20} sha256={_sha256_file(p)}"
        )
    # 5 staged userspace unique CDHashes (driver, air_nir, shared vcn, video decoder,
    # translator) + unchanged-baseline placeholders = exact 9 unique userspace total.
    baseline_needed = EXPECTED_TRUST_CDHASH_COUNT - len(staged_cdhashes)
    assert baseline_needed >= 0, f"too many staged unique userspace CDHashes: {len(staged_cdhashes)}"
    unchanged_cdhashes = [f"{i:040x}" for i in range(0xB1, 0xB1 + baseline_needed)]
    all_9_cdhashes = staged_cdhashes + unchanged_cdhashes
    assert len(set(all_9_cdhashes)) == EXPECTED_TRUST_CDHASH_COUNT
    assert all(k not in all_9_cdhashes for k in kext_cdhashes), (
        "synthetic kext CDHash must not appear in the userspace-only NMTrustList"
    )

    trust_plist = stage_dir / "NMTrustList.kext/Contents/Info.plist"
    trust_plist.parent.mkdir(parents=True, exist_ok=True)
    trust_plist.write_bytes(
        plistlib.dumps(
            {
                "CFBundleIdentifier": "com.nullarc.NMTrustList",
                "IOKitPersonalities": {
                    "NMTrustList": {
                        "CFBundleIdentifier": "com.nullarc.NMTrustList",
                        "NMTrustCDHashes": all_9_cdhashes,
                    }
                },
            }
        )
    )

    (stage_dir / MANIFEST_NAME).write_text("\n".join(manifest_lines) + "\n", encoding="utf-8")

    # 3. Staged nvrm610.conf (must remain untouched by dry-run).
    (stage_dir / "nvrm610.conf").write_text(
        "NVMTL_COMPUTE_WAVE_SIZE=32\n"
        "NVMTL_ALLOW_NN=Preview,qlmanage,QuickLookUIService\n"
        "NVMTL_AIR_COMPILER_TEX=0\n",
        encoding="utf-8",
    )

    # 4. Synthetic atomic_swap placeholder + apply-wave7.sh / rollback-wave7.sh
    swap_bin = stage_dir / "bin/atomic_swap"
    swap_bin.parent.mkdir(parents=True, exist_ok=True)
    swap_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    swap_bin.chmod(swap_bin.stat().st_mode | stat.S_IXUSR)

    for role, fname in (("apply", "apply-wave7.sh"), ("rollback", "rollback-wave7.sh")):
        sp = stage_dir / fname
        sp.write_text(_make_synthetic_script(role, mode), encoding="utf-8")
        sp.chmod(sp.stat().st_mode | stat.S_IXUSR)

    # 5. Full-mode reboot rollback bundle.
    if mode == "full":
        rb_script = stage_dir / REBOOT_ROLLBACK_SCRIPT
        rb_script.parent.mkdir(parents=True, exist_ok=True)
        rb_script.write_text(_make_synthetic_reboot_rollback_script(), encoding="utf-8")
        rb_script.chmod(rb_script.stat().st_mode | stat.S_IXUSR)
        (stage_dir / REBOOT_ROLLBACK_README).write_text(
            "# Wave 7 reboot rollback bundle (synthetic offline fixture)\n"
            "Restore the backed-up PhxBringup.kext and NMTrustList.kext/AuxKC from Recovery if needed.\n",
            encoding="utf-8",
        )

    return stage_dir


# ---------------------------------------------------------------------------
# 6. Offline Self-Test (positive + failure injection, zero live reads)
# ---------------------------------------------------------------------------

def _ok_codesign(_path: pathlib.Path) -> tuple[bool, str]:
    return True, "synthetic-offline-verified"


def run_self_test(repo_root: pathlib.Path | None = None) -> dict[str, Any]:
    checks: list[dict[str, Any]] = []

    def _record(name: str, passed: bool, detail: str = "") -> None:
        checks.append({"name": name, "passed": passed, "detail": detail})

    with tempfile.TemporaryDirectory(prefix="nullarc-wave7-staging-selftest-") as td:
        base = pathlib.Path(td)

        # Positive: user-land and full synthetic trees pass.
        ul = build_synthetic_wave7_staging(base / "userland", mode="userland", repo_root=repo_root)
        res_ul = verify_wave7_staging(
            ul, mode="userland", codesign_runner=_ok_codesign, repo_root=repo_root
        )
        _record(
            "userland_positive",
            res_ul["passed"],
            "" if res_ul["passed"] else "; ".join(res_ul["errors"]),
        )

        full = build_synthetic_wave7_staging(base / "full", mode="full", repo_root=repo_root)
        res_full = verify_wave7_staging(
            full, mode="full", codesign_runner=_ok_codesign, repo_root=repo_root
        )
        _record(
            "full_positive",
            res_full["passed"],
            "" if res_full["passed"] else "; ".join(res_full["errors"]),
        )

        # Regression: full-mode NMTrustList must be a userspace-only 9-CDHash set and
        # must NOT be required to contain the PhxBringup.kext CDHash (AuxKC-trusted).
        with open(full / "NMTrustList.kext/Contents/Info.plist", "rb") as _fh:
            _tpl = plistlib.load(_fh)
        _trust = {
            (h.hex() if isinstance(h, (bytes, bytearray)) else h)
            for h in _tpl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"]
        }
        _kext_cd = brb.parse_macho_info(full / "PhxBringup.kext/Contents/MacOS/PhxBringup").cdhash20
        _record(
            "full_kext_cdhash_not_in_nmtrust",
            res_full["passed"] and len(_trust) == EXPECTED_TRUST_CDHASH_COUNT and (_kext_cd not in _trust),
            f"trust={len(_trust)} kext_cd_in_trust={_kext_cd in _trust} passed={res_full['passed']}",
        )

        def _inject(
            name: str,
            src: pathlib.Path,
            mode: str,
            mutate: Callable[[pathlib.Path], None],
            needle: str,
        ) -> None:
            dst = base / f"neg-{name}"
            shutil.copytree(src, dst)
            mutate(dst)
            res = verify_wave7_staging(
                dst, mode=mode, codesign_runner=_ok_codesign, repo_root=repo_root
            )
            ok = (not res["passed"]) and any(needle in e for e in res["errors"])
            detail = "" if ok else f"expected failure containing {needle!r}; errors={res['errors']}"
            _record(f"reject_{name}", ok, detail)

        def _drop_trust_hash(stage: pathlib.Path) -> None:
            p = stage / "NMTrustList.kext/Contents/Info.plist"
            pl = plistlib.loads(p.read_bytes())
            hashes = pl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"]
            pl["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"] = hashes[:-1]
            p.write_bytes(plistlib.dumps(pl))

        _inject("wrong_cdhash_count", ul, "userland", _drop_trust_hash, "unique CDHash count=8 expected=9")

        def _extra_air_nir_export(stage: pathlib.Path) -> None:
            raw, _, _ = brb.build_synthetic_macho(
                b"wave7-air-nir-bad",
                uuid_bytes=bytes.fromhex("11111111222233334444555566670002"),
                dylib_id="@rpath/libnullarc_air_nir.dylib",
                dylibs=list(brb.EXPECTED_AIR_NIR_SYSLIBS),
                exported_symbols=list(brb.EXPECTED_AIR_NIR_SYMBOLS) + ["_extra_export"],
            )
            (stage / "libnullarc_air_nir.dylib").write_bytes(raw)

        _inject("extra_air_nir_export", ul, "userland", _extra_air_nir_export, "libnullarc_air_nir.dylib exports mismatch")

        def _wrong_kext_build(stage: pathlib.Path) -> None:
            p = stage / MANIFEST_NAME
            p.write_text(
                p.read_text(encoding="utf-8").replace(
                    f"# kext_build={EXPECTED_KEXT_BUILD}", "# kext_build=37", 1
                ),
                encoding="utf-8",
            )

        _inject("wrong_kkext_build_37", full, "full", _wrong_kext_build, "kKextBuild=37 (must remain 36)")

        _inject(
            "missing_rollback_script",
            ul,
            "userland",
            lambda s: (s / "rollback-wave7.sh").unlink(),
            "missing rollback-wave7.sh",
        )

        def _add_vp09(stage: pathlib.Path) -> None:
            p = stage / f"{VIDEO_DECODER_BUNDLE_REL}/Contents/Info.plist"
            pl = plistlib.loads(p.read_bytes())
            pl["CMClassImplementations"].append(
                {
                    "CMClassID": "com.apple.videotoolbox.videodecoder",
                    "CMFactoryFunction": "PhxVcnVideoDecoder_CreateInstance",
                    "CMMatchingInfo": {
                        "VTCodecType": "vp09",
                        "VTIsHardwareAccelerated": True,
                        "VTRating": 1100,
                    },
                }
            )
            p.write_bytes(plistlib.dumps(pl))

        _inject("vp09_in_default_bundle", ul, "userland", _add_vp09, "vp09")

        def _break_vcn_byte_parity(stage: pathlib.Path) -> None:
            raw, _, _ = brb.build_synthetic_macho(
                b"wave7-phxvcnvt-different",
                uuid_bytes=bytes.fromhex("11111111222233334444555566670003"),
                dylib_id="@rpath/libphxvcnvt.dylib",
                dylibs=["/usr/lib/libSystem.B.dylib"],
                exported_symbols=sorted(brb.EXPECTED_VCNVT_EXPORTS),
            )
            (stage / "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib").write_bytes(raw)

        _inject("vcn_byte_parity", ul, "userland", _break_vcn_byte_parity, "byte parity")

        def _break_translator_exports(stage: pathlib.Path) -> None:
            raw, _, _ = brb.build_synthetic_macho(
                b"wave7-nvmtl-translate-bad",
                uuid_bytes=bytes.fromhex("11111111222233334444555566670005"),
                dylib_id=brb.TRANSLATOR_INSTALL_NAME,
                dylibs=["/usr/lib/libSystem.B.dylib"],
                exported_symbols=sorted(brb.EXPECTED_TRANSLATOR_EXPORTS)[:-1],
            )
            (stage / TRANSLATOR_REL).write_bytes(raw)

        _inject("translator_export_count", ul, "userland", _break_translator_exports, "libnvmtl_translate.dylib exports mismatch")

        def _unsafe_inplace_codesign(stage: pathlib.Path) -> None:
            p = stage / "apply-wave7.sh"
            p.write_text(
                p.read_text(encoding="utf-8")
                + "\ncodesign -s - /Users/Shared/PhxGPU/NVMTLDriver.bundle\n",
                encoding="utf-8",
            )

        _inject("inplace_codesign", ul, "userland", _unsafe_inplace_codesign, "codesign in-place")

        def _mutate_nvrm(stage: pathlib.Path) -> None:
            p = stage / "rollback-wave7.sh"
            p.write_text(
                p.read_text(encoding="utf-8")
                + "\ncp new.conf /Users/Shared/nvmtl/nvrm610.conf\n",
                encoding="utf-8",
            )

        _inject("nvrm610_mutation", ul, "userland", _mutate_nvrm, "nvrm610.conf")

        def _reboot(stage: pathlib.Path) -> None:
            p = stage / "apply-wave7.sh"
            p.write_text(
                p.read_text(encoding="utf-8") + "\nsudo reboot\n", encoding="utf-8"
            )

        _inject("auto_reboot", ul, "userland", _reboot, "reboot")

        # Userland mode must pass without full-mode kext/reboot artifacts.
        _record(
            "userland_does_not_require_kext",
            not (ul / "PhxBringup.kext").exists()
            and not (ul / REBOOT_ROLLBACK_SCRIPT).exists()
            and res_ul["passed"],
            "",
        )

    failed = [c for c in checks if not c["passed"]]
    return {
        "schema": CHECKER_SCHEMA,
        "self_test": True,
        "passed": len(failed) == 0,
        "checks_total": len(checks),
        "checks_passed": len(checks) - len(failed),
        "checks": checks,
    }


# ---------------------------------------------------------------------------
# 7. CLI Entry Point
# ---------------------------------------------------------------------------

def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="verify_wave7_staging.py",
        description="Offline Wave 7 Staging Verification & Rollback Dry-Run Checker (zero live mutations).",
    )
    p.add_argument("--stage-dir", default=None, help="Path to Wave 7 staging directory to verify.")
    p.add_argument(
        "--mode",
        choices=MODES,
        default="userland",
        help="userland (Phase A atomic user-land swap) or full (user-land + PhxBringup.kext/AuxKC/reboot rollback).",
    )
    p.add_argument(
        "--self-test",
        action="store_true",
        help="Run offline synthetic-tree positive + failure-injection verification (0 live system reads).",
    )
    p.add_argument(
        "--expect-trust-cdhashes",
        type=int,
        default=EXPECTED_TRUST_CDHASH_COUNT,
        help=f"Expected unique CDHash count in NMTrustList.kext (default: {EXPECTED_TRUST_CDHASH_COUNT}).",
    )
    p.add_argument(
        "--skip-codesign",
        action="store_true",
        help="Skip live codesign CLI invocation (implied automatically for --self-test).",
    )
    p.add_argument("--json", action="store_true", help="Emit JSON summary to stdout.")
    return p


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.self_test:
        report = run_self_test()
        if args.json:
            print(json.dumps(report, indent=2, sort_keys=True))
        else:
            verdict = "PASS" if report["passed"] else "FAIL"
            print(
                f"verify_wave7_staging --self-test: {verdict} "
                f"({report['checks_passed']}/{report['checks_total']} checks)"
            )
            for c in report["checks"]:
                if not c["passed"]:
                    print(f"  FAIL {c['name']}: {c['detail']}")
        return 0 if report["passed"] else 1

    if not args.stage_dir:
        parser.error("--stage-dir or --self-test is required")

    synthetic_cs: Callable[[pathlib.Path], tuple[bool, str]] | None = None
    if args.skip_codesign:
        synthetic_cs = lambda p: (True, "synthetic-offline-verified")  # noqa: E731

    report = verify_wave7_staging(
        args.stage_dir,
        mode=args.mode,
        expect_trust_cdhashes=args.expect_trust_cdhashes,
        run_dry_run_scripts=True,
        codesign_runner=synthetic_cs,
    )
    report["synthetic_fixture"] = False

    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        verdict = "PASS" if report["passed"] else "FAIL"
        print(
            f"verify_wave7_staging ({args.mode}): {verdict} "
            f"(records={report.get('manifest_record_count', 0)}, errors={len(report.get('errors', []))})"
        )
        for err in report.get("errors", []):
            print(f"  ERROR: {err}")

    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
