#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 AgnoyZ / NullArc Contributors
"""Offline Wave 6 Final Staging Verification & Rollback Dry-Run Checker.

Validates an assembled Wave 6 Final user-space staging directory (as documented
in ``docs/WAVE6-AIR-TEX-STAGING.md`` and ``docs/WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md``)
100% offline with zero live system mutations:

1. ``WAVE6-STAGING-MANIFEST.txt`` integrity: verifies every declared staged
   Mach-O artifact's UUID, CDHash, and SHA-256 matches the actual staged file.
2. Component ABI & bundle contracts:
   - ``libnullarc_air_nir.dylib``: exact 6 exported symbols + exact 3 ``/usr/lib``
     system dylibs.
   - ``libphxvcnvt.dylib`` (and nested ``NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib``
     and ``libnvencvt.dylib``): exact 18 exported symbols including
     ``_PhxVcnVtCreateInstance``, plus byte/CDHash parity across all three copies.
   - ``PhxVcnVideoDecoder.bundle``: 5 clear codecs, 0 DRM/FairPlay fourccs,
     hardware-accelerated flag, ``_PhxVcnVideoDecoder_CreateInstance`` export.
3. ``NMTrustList.kext/Contents/Info.plist``: exact unique CDHash count (default
   9 across 11 trust images), 0 duplicates, covers every staged trust Mach-O.
4. ``codesign --verify --deep --strict`` check (injectable/synthetic offline).
5. ``apply-wave6.sh`` and ``rollback-wave6.sh`` static & dry-run verification:
   - ``bash -n`` syntax clean and ``set -euo pipefail``.
   - Default ``--dry-run`` (refuses mutation without ``--apply`` + root guard).
   - Atomic same-volume ``renamex_np(..., RENAME_SWAP)`` / ``atomic_swap``; never
     overwrites or runs ``codesign`` in-place on live ``NVMTLDriver.bundle``.
   - Preserves ``nvrm610.conf`` hardlink inode (never overwrites/unlinks/moves it).
   - ``apply-wave6.sh`` performs backup before swap.
   - Rebuilds AuxKC with ``kmutil`` preserving all 5 required kexts
     (``AppleMobileDevice``, ``HighPointIOP``, ``HighPointRR``, ``PhxAccel``,
     ``NMTrustList``).
   - Never auto-reboots and never mutates EFI, NVRAM, SIP, or AMFI.
   - Runs ``bash apply-wave6.sh --dry-run`` and ``bash rollback-wave6.sh --dry-run``
     and verifies exit 0 + zero file mutations in the staging directory.

Use ``--synthetic-fixture --dry-run --json`` to run a full end-to-end offline
self-verification against a freshly generated synthetic staging tree.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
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

CHECKER_SCHEMA = "nullarc-wave6-staging-check/1"
EXPECTED_TRUST_CDHASH_COUNT = brb.EXPECTED_TRUST_CDHASH_COUNT  # 9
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

# Required staged paths for a complete Wave 6 Final user-space staging package.
REQUIRED_STAGED_ARTIFACTS: tuple[str, ...] = (
    "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
    "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib",
    "NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib",
    "libnullarc_air_nir.dylib",
    "libphxvcnvt.dylib",
    "vcn-plugin-bundle/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder",
)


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


# ---------------------------------------------------------------------------
# 1. WAVE6-STAGING-MANIFEST.txt parser & cross-checker
# ---------------------------------------------------------------------------

def parse_wave6_manifest(text: str) -> list[dict[str, str]]:
    """Parse ``WAVE6-STAGING-MANIFEST.txt`` staged artifact records.

    Supported line formats (comments starting with ``#`` ignored):
    - Pipe-separated key/value or column lines:
      ``artifact=<relpath> uuid=<UUID> cdhash=<40hex> sha256=<64hex>``
      or Markdown table rows:
      ``| `relpath` | `UUID` | `cdhash` | `sha256` |``
    """
    records: list[dict[str, str]] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        # Key=value record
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
        # Markdown table row: | `path` | `UUID` | `cdhash` | `sha256` |
        if line.startswith("|") and line.endswith("|"):
            cells = [c.strip().strip("`") for c in line.strip("|").split("|")]
            if len(cells) >= 4 and UUID_RE.match(cells[1]) and CDHASH_RE.match(cells[2].lower()) and SHA256_RE.match(cells[3].lower()):
                records.append(
                    {
                        "artifact": cells[0],
                        "uuid": cells[1].upper(),
                        "cdhash": cells[2].lower(),
                        "sha256": cells[3].lower(),
                    }
                )
    return records


def verify_wave6_manifest(stage_dir: pathlib.Path) -> tuple[list[dict[str, Any]], list[str]]:
    errors: list[str] = []
    manifest_path = stage_dir / "WAVE6-STAGING-MANIFEST.txt"
    if not manifest_path.is_file():
        return [], ["missing WAVE6-STAGING-MANIFEST.txt in staging directory"]
    text = manifest_path.read_text(encoding="utf-8")
    records = parse_wave6_manifest(text)
    if not records:
        return [], ["WAVE6-STAGING-MANIFEST.txt contains no valid staged artifact records"]

    seen_paths: set[str] = set()
    verified: list[dict[str, Any]] = []
    for rec in records:
        rel = rec["artifact"]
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

    for req in REQUIRED_STAGED_ARTIFACTS:
        if req not in seen_paths:
            errors.append(f"manifest missing required Wave 6 artifact: {req}")

    return verified, errors


# ---------------------------------------------------------------------------
# 2. Component ABI & Trust-List Parity Verification
# ---------------------------------------------------------------------------

def verify_staged_components(
    stage_dir: pathlib.Path,
    *,
    expect_trust_cdhashes: int = EXPECTED_TRUST_CDHASH_COUNT,
    codesign_runner: Callable[[pathlib.Path], tuple[bool, str]] | None = None,
) -> tuple[dict[str, Any], list[str]]:
    errors: list[str] = []
    summary: dict[str, Any] = {}

    # 2a. libnullarc_air_nir.dylib exact 6 exports + 3 /usr/lib deps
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
            summary["air_nir"] = {
                "uuid": air_info.uuid,
                "cdhash": air_info.cdhash20,
                "export_count": len(exports),
                "syslib_count": len(deps),
            }
        except Exception as exc:  # noqa: BLE001
            errors.append(f"libnullarc_air_nir.dylib Mach-O inspection failed: {exc}")

    # 2b. libphxvcnvt.dylib + nested libnmxvt.dylib / libnvencvt.dylib
    vcn_path = stage_dir / "libphxvcnvt.dylib"
    nmxvt_path = stage_dir / "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib"
    nvencvt_path = stage_dir / "NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib"
    vcn_cdhashes: dict[str, str | None] = {}
    for label, path in (
        ("libphxvcnvt.dylib", vcn_path),
        ("NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib", nmxvt_path),
        ("NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib", nvencvt_path),
    ):
        if not path.is_file():
            errors.append(f"missing staged VCN library: {label}")
            continue
        try:
            info = brb.parse_macho_info(path)
            vcn_cdhashes[label] = info.cdhash20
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
    summary["vcn"] = {
        "copies": len(vcn_cdhashes),
        "shared_cdhash": next(iter(unique_vcn_cd), None) if len(unique_vcn_cd) == 1 else None,
        "expected_exports": len(brb.EXPECTED_VCNVT_EXPORTS),
    }

    # 2c. PhxVcnVideoDecoder.bundle (5 clear codecs, 0 DRM)
    vdec_bundle = stage_dir / "vcn-plugin-bundle/PhxVcnVideoDecoder.bundle"
    vdec_plist = vdec_bundle / "Contents/Info.plist"
    vdec_bin = vdec_bundle / "Contents/MacOS/PhxVcnVideoDecoder"
    if not vdec_plist.is_file() or not vdec_bin.is_file():
        errors.append("missing staged vcn-plugin-bundle/PhxVcnVideoDecoder.bundle")
    else:
        try:
            pl = plistlib.loads(vdec_plist.read_bytes())
            codec_list: list[str] = []
            encoder_codecs: list[str] = []
            impls = pl.get("CMClassImplementations")
            if isinstance(impls, list) and impls:
                for idx, impl in enumerate(impls):
                    if not isinstance(impl, Mapping):
                        errors.append(f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}] is not a dict")
                        continue
                    matching = impl.get("CMMatchingInfo")
                    if not isinstance(matching, Mapping):
                        errors.append(f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}] missing CMMatchingInfo")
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
            # Also support legacy synthetic VideoDecoderList format if present.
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
            vdec_info = brb.parse_macho_info(vdec_bin)
            if "_PhxVcnVideoDecoder_CreateInstance" not in set(vdec_info.exported_symbols):
                errors.append("PhxVcnVideoDecoder missing _PhxVcnVideoDecoder_CreateInstance export")
            if encoder_codecs and "_PhxVcnVideoEncoder_CreateInstance" not in set(vdec_info.exported_symbols):
                errors.append("PhxVcnVideoDecoder missing _PhxVcnVideoEncoder_CreateInstance export")
            summary["video_decoder"] = {
                "codecs": codec_list,
                "encoder_codecs": sorted(encoder_codecs),
                "drm_count": len(drm_hits),
                "cdhash": vdec_info.cdhash20,
            }
        except Exception as exc:  # noqa: BLE001
            errors.append(f"PhxVcnVideoDecoder.bundle inspection failed: {exc}")

    # 2d. NMTrustList.kext CDHash count + parity against every staged trust binary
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
                # Every staged trust Mach-O CDHash must be listed.
                for rel in REQUIRED_STAGED_ARTIFACTS:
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

    # 2e. codesign --verify --deep --strict on staged NVMTLDriver.bundle & NMTrustList.kext
    bundle_targets = [
        stage_dir / "NVMTLDriver.bundle",
        stage_dir / "NMTrustList.kext",
    ]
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
# 3. apply-wave6.sh & rollback-wave6.sh Static Contract & Dry-Run Verification
# ---------------------------------------------------------------------------

def verify_script_contract(script_path: pathlib.Path, *, role: str) -> tuple[dict[str, Any], list[str]]:
    """Static safety & invariant check for apply-wave6.sh / rollback-wave6.sh."""
    errors: list[str] = []
    if not script_path.is_file():
        return {"exists": False}, [f"missing {script_path.name}"]

    text = script_path.read_text(encoding="utf-8")
    code = _strip_shell_comments(text)

    # 1. bash -n syntax check
    proc = subprocess.run(["bash", "-n", str(script_path)], capture_output=True, text=True, timeout=15)
    syntax_ok = proc.returncode == 0
    if not syntax_ok:
        errors.append(f"{script_path.name} failed bash -n: {(proc.stderr or proc.stdout).strip()}")

    # 2. Strict mode
    if "set -euo pipefail" not in code:
        errors.append(f"{script_path.name} missing 'set -euo pipefail'")

    # 3. Default dry-run + explicit --apply + root guard
    if "--dry-run" not in text or "--apply" not in text:
        errors.append(f"{script_path.name} must support --dry-run (default) and explicit --apply")
    if not re.search(r"(?:id\s+-u|EUID)", code):
        errors.append(f"{script_path.name} missing root UID check (id -u / EUID) before --apply")

    # 4. Atomic RENAME_SWAP / atomic_swap helper required
    if not re.search(r"\b(atomic_swap|RENAME_SWAP|renamex_np)\b", text):
        errors.append(f"{script_path.name} must use atomic RENAME_SWAP / atomic_swap helper")

    # 5. NEVER codesign or overwrite live NVMTLDriver.bundle in place
    if re.search(r"codesign\b[^\n]*(?:/System|/Library|/Users/Shared/PhxGPU|/Users/Shared/nvmtl)[^\n]*NVMTLDriver\.bundle", code):
        errors.append(f"{script_path.name} runs codesign in-place on live NVMTLDriver.bundle (forbidden: SIGBUS)")
    if re.search(r"\b(?:cp|ditto|rsync|install)\b[^\n]*NVMTLDriver\.bundle/?\s*$", code, flags=re.MULTILINE):
        errors.append(f"{script_path.name} appears to overwrite live NVMTLDriver.bundle in-place instead of atomic swap")

    # 6. Preserve nvrm610.conf inode (never mv/rm/cp/unlink over nvrm610.conf; must check inode)
    if re.search(r"\b(?:mv|rm|unlink|cp|ditto)\b[^\n]*nvrm610\.conf", code):
        errors.append(f"{script_path.name} mutates/replaces nvrm610.conf (must preserve hardlink inode)")
    if "nvrm610.conf" not in text or not re.search(r"\b(?:stat|inode)\b", text, flags=re.IGNORECASE):
        errors.append(f"{script_path.name} must verify nvrm610.conf hardlink inode preservation")

    # 7. Backup before swap (required in apply-wave6.sh)
    if role == "apply":
        if not re.search(r"\bbackup\b", text, flags=re.IGNORECASE):
            errors.append(f"{script_path.name} must back up current live bundles/AuxKC before swap")

    # 8. 5-kext AuxKC rebuild preservation
    if "kmutil" not in code:
        errors.append(f"{script_path.name} must rebuild AuxKC via kmutil")
    missing_kexts = [k for k in REQUIRED_AUXKC_KEXTS if k not in text]
    if missing_kexts:
        errors.append(f"{script_path.name} missing required AuxKC kext preservation checks: {missing_kexts}")

    # 9. Zero auto-reboot & zero EFI/NVRAM/SIP/AMFI mutation
    if re.search(r"(?:^|[;&|]\s*)(?:sudo\s+)?(?:/sbin/)?(?:reboot|shutdown|halt)\b", code, flags=re.MULTILINE):
        errors.append(f"{script_path.name} invokes reboot/shutdown (forbidden)")
    if re.search(r"\b(?:nvram|csrutil|diskutil\s+mount\s+EFI)\b", code):
        errors.append(f"{script_path.name} mutates NVRAM/SIP/EFI (forbidden)")

    return {
        "exists": True,
        "bash_syntax_ok": syntax_ok,
        "role": role,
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
    """Run ``apply-wave6.sh --dry-run`` and ``rollback-wave6.sh --dry-run`` offline and confirm 0 mutations."""
    errors: list[str] = []
    results: dict[str, Any] = {}
    before_fp = _dir_fingerprint(stage_dir)

    for name in ("apply-wave6.sh", "rollback-wave6.sh"):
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
    return results, errors


# ---------------------------------------------------------------------------
# 4. Top-level Staging Directory Verifier
# ---------------------------------------------------------------------------

def verify_wave6_staging(
    stage_dir: str | pathlib.Path,
    *,
    expect_trust_cdhashes: int = EXPECTED_TRUST_CDHASH_COUNT,
    run_dry_run_scripts: bool = True,
    codesign_runner: Callable[[pathlib.Path], tuple[bool, str]] | None = None,
) -> dict[str, Any]:
    root = pathlib.Path(stage_dir).resolve()
    errors: list[str] = []
    if not root.is_dir():
        return {
            "schema": CHECKER_SCHEMA,
            "passed": False,
            "errors": [f"staging directory does not exist: {root.name}"],
        }

    manifest_records, manifest_errs = verify_wave6_manifest(root)
    errors.extend(manifest_errs)

    comp_summary, comp_errs = verify_staged_components(
        root,
        expect_trust_cdhashes=expect_trust_cdhashes,
        codesign_runner=codesign_runner,
    )
    errors.extend(comp_errs)

    apply_info, apply_errs = verify_script_contract(root / "apply-wave6.sh", role="apply")
    rollback_info, rollback_errs = verify_script_contract(root / "rollback-wave6.sh", role="rollback")
    errors.extend(apply_errs)
    errors.extend(rollback_errs)

    dry_run_info: dict[str, Any] = {}
    if run_dry_run_scripts:
        dry_run_info, dry_errs = verify_scripts_dry_run(root)
        errors.extend(dry_errs)

    return {
        "schema": CHECKER_SCHEMA,
        "passed": len(errors) == 0,
        "manifest_record_count": len(manifest_records),
        "manifest_records": manifest_records,
        "components": comp_summary,
        "scripts": {
            "apply": apply_info,
            "rollback": rollback_info,
            "dry_run": dry_run_info,
        },
        "errors": errors,
    }


# ---------------------------------------------------------------------------
# 5. Synthetic Offline Wave 6 Staging Fixture Builder (Zero Live Mutations)
# ---------------------------------------------------------------------------

def _make_synthetic_script(role: str) -> str:
    verb = "apply" if role == "apply" else "rollback"
    backup_block = (
        '  echo "[dry-run] backup live NVMTLDriver.bundle, libnullarc_air_nir.dylib, '
        'libphxvcnvt.dylib, NMTrustList.kext, AuxiliaryKernelExtensions.kc"\n'
        if role == "apply"
        else '  echo "[dry-run] restore backed-up live binaries and NMTrustList.kext"\n'
    )
    return f"""#!/usr/bin/env bash
set -euo pipefail
# NullArc Wave 6 Final {verb} script (synthetic offline fixture)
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
  echo "[dry-run] {verb}-wave6.sh: zero live mutations"
{backup_block}  echo "[dry-run] verify nvrm610.conf inode unchanged via stat -f %i"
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


def build_synthetic_wave6_staging(stage_dir: pathlib.Path) -> pathlib.Path:
    """Create a complete synthetic Wave 6 Final staging tree (100% offline, 0 live touches)."""
    stage_dir.mkdir(parents=True, exist_ok=True)

    # 1. Synthetic Mach-O binaries with valid UUIDs, CDHashes, exports, and dylib deps.
    driver_path = stage_dir / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
    driver_path.parent.mkdir(parents=True, exist_ok=True)
    driver_bytes, _, _ = brb.build_synthetic_macho(
        b"wave6-nvmtl-driver",
        uuid_bytes=bytes.fromhex("11111111222233334444555566660001"),
        dylibs=["/usr/lib/libSystem.B.dylib"],
        exported_symbols=["_NVMTLCreateDevice"],
    )
    driver_path.write_bytes(driver_bytes)
    (stage_dir / "NVMTLDriver.bundle/Contents/Info.plist").write_bytes(
        plistlib.dumps({"CFBundleIdentifier": "com.nullmoth.NVMTLDriver", "CFBundleExecutable": "NVMTLDriver"})
    )

    air_nir_path = stage_dir / "libnullarc_air_nir.dylib"
    air_nir_bytes, _, _ = brb.build_synthetic_macho(
        b"wave6-air-nir",
        uuid_bytes=bytes.fromhex("11111111222233334444555566660002"),
        dylib_id="@rpath/libnullarc_air_nir.dylib",
        dylibs=list(brb.EXPECTED_AIR_NIR_SYSLIBS),
        exported_symbols=list(brb.EXPECTED_AIR_NIR_SYMBOLS),
    )
    air_nir_path.write_bytes(air_nir_bytes)

    # Shared VCN plugin bytes across libphxvcnvt.dylib + nested libnmxvt.dylib + libnvencvt.dylib
    vcn_bytes, _, _ = brb.build_synthetic_macho(
        b"wave6-phxvcnvt",
        uuid_bytes=bytes.fromhex("11111111222233334444555566660003"),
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

    # PhxVcnVideoDecoder.bundle (5 clear codecs, 0 DRM; matches real CMClassImplementations plist)
    vdec_bin = stage_dir / "vcn-plugin-bundle/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder"
    vdec_bin.parent.mkdir(parents=True, exist_ok=True)
    vdec_bytes, _, _ = brb.build_synthetic_macho(
        b"wave6-video-decoder",
        uuid_bytes=bytes.fromhex("11111111222233334444555566660004"),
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

    # 2. NMTrustList.kext preview with exact 9 unique CDHashes (4 staged + 5 unchanged live baseline).
    staged_cdhashes: list[str] = []
    manifest_lines = [
        "# WAVE6-STAGING-MANIFEST.txt (synthetic offline fixture)",
        "# artifact | uuid | cdhash | sha256",
    ]
    for rel in REQUIRED_STAGED_ARTIFACTS:
        p = stage_dir / rel
        info = brb.parse_macho_info(p)
        assert info.uuid and info.cdhash20
        if info.cdhash20 not in staged_cdhashes:
            staged_cdhashes.append(info.cdhash20)
        manifest_lines.append(
            f"artifact={rel} uuid={info.uuid} cdhash={info.cdhash20} sha256={_sha256_file(p)}"
        )
    # Add 5 unchanged baseline CDHashes (translate, libLLVM, libzstd, libvulkan, libvulkan_radeon) -> total 9.
    unchanged_cdhashes = [f"{i:040x}" for i in range(0xA1, 0xA6)]
    all_9_cdhashes = staged_cdhashes + unchanged_cdhashes
    assert len(set(all_9_cdhashes)) == EXPECTED_TRUST_CDHASH_COUNT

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

    (stage_dir / "WAVE6-STAGING-MANIFEST.txt").write_text("\n".join(manifest_lines) + "\n", encoding="utf-8")

    # 3. Synthetic atomic_swap placeholder + apply-wave6.sh / rollback-wave6.sh
    swap_bin = stage_dir / "bin/atomic_swap"
    swap_bin.parent.mkdir(parents=True, exist_ok=True)
    swap_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    swap_bin.chmod(swap_bin.stat().st_mode | stat.S_IXUSR)

    for role, fname in (("apply", "apply-wave6.sh"), ("rollback", "rollback-wave6.sh")):
        sp = stage_dir / fname
        sp.write_text(_make_synthetic_script(role), encoding="utf-8")
        sp.chmod(sp.stat().st_mode | stat.S_IXUSR)

    return stage_dir


# ---------------------------------------------------------------------------
# 6. CLI Entry Point
# ---------------------------------------------------------------------------

def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="verify_wave6_staging.py",
        description="Offline Wave 6 Final Staging Verification & Rollback Dry-Run Checker (zero live mutations).",
    )
    p.add_argument("--stage-dir", default=None, help="Path to Wave 6 staging directory to verify.")
    p.add_argument(
        "--synthetic-fixture",
        action="store_true",
        help="Build a synthetic Wave 6 staging tree in a temporary directory and verify it 100% offline.",
    )
    p.add_argument(
        "--dry-run",
        action="store_true",
        help="Confirm offline dry-run mode (this tool is always offline and never mutates live system paths).",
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
        help="Skip live codesign CLI invocation (implied automatically for --synthetic-fixture).",
    )
    p.add_argument("--json", action="store_true", help="Emit JSON summary to stdout.")
    return p


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if not args.synthetic_fixture and not args.stage_dir:
        parser.error("either --stage-dir or --synthetic-fixture is required")
    if args.synthetic_fixture and args.stage_dir:
        parser.error("--stage-dir and --synthetic-fixture are mutually exclusive")

    synthetic_cs: Callable[[pathlib.Path], tuple[bool, str]] | None = None
    if args.synthetic_fixture or args.skip_codesign:
        synthetic_cs = lambda p: (True, "synthetic-offline-verified")  # noqa: E731

    if args.synthetic_fixture:
        with tempfile.TemporaryDirectory(prefix="nullarc-wave6-staging-fixture-") as td:
            stage = build_synthetic_wave6_staging(pathlib.Path(td) / "wave6-stage")
            report = verify_wave6_staging(
                stage,
                expect_trust_cdhashes=args.expect_trust_cdhashes,
                run_dry_run_scripts=True,
                codesign_runner=synthetic_cs,
            )
            report["synthetic_fixture"] = True
    else:
        report = verify_wave6_staging(
            args.stage_dir,
            expect_trust_cdhashes=args.expect_trust_cdhashes,
            run_dry_run_scripts=True,
            codesign_runner=synthetic_cs,
        )
        report["synthetic_fixture"] = False

    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        verdict = "PASS" if report["passed"] else "FAIL"
        print(f"verify_wave6_staging: {verdict} (records={report.get('manifest_record_count', 0)}, errors={len(report.get('errors', []))})")
        for err in report.get("errors", []):
            print(f"  ERROR: {err}")

    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
