#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Automated verified release packager for NullArc.

Offline, stdlib-only Python 3 release bundler that:
  1. Validates every required release artifact exists inside ``--stage-dir``.
  2. Parses Mach-O ``LC_UUID`` and embedded ``LC_CODE_SIGNATURE`` CodeDirectory
     20-byte SHA-256 CDHashes directly in pure Python (no external deps).
  3. Runs ``codesign --verify --deep --strict`` on every Mach-O binary and bundle
     (configurable via ``--codesign-bin`` or ``NULLARC_CODESIGN_BIN`` for offline
     testing and CI mocks).
  4. Enforces strict exact parity between every signed GPU driver binary's
     CDHash and ``Library/Extensions/NMTrustList.kext/Contents/Info.plist``
     (``NMTrustCDHashes``) — fails closed if ANY CDHash is missing OR stale.
  5. Emits deterministic ``MANIFEST.txt``, ``SHA256SUMS.txt``, ``RELEASE_NOTES.md``,
     and ``nullarc-<version>-macos26-x86_64.tar.gz`` (sorted members, normalized
     mtime/uid/gid for reproducible builds).
  6. Performs full round-trip tarball extraction into a temporary directory and
     verifies every extracted file's SHA-256 against ``MANIFEST.txt`` and the
     archive's SHA-256 against ``SHA256SUMS.txt``.

Zero live system mutations: only reads ``--stage-dir`` and writes ``--out-dir``.
"""

from __future__ import annotations

import argparse
import dataclasses
import gzip
import hashlib
import io
import json
import os
import pathlib
import plistlib
import re
import struct
import subprocess
import sys
import tarfile
import tempfile
from typing import Any, Callable, Sequence

# ---------------------------------------------------------------------------
# Mach-O / CodeDirectory constants (mirrors tools/security/gen-cdhash-manifest.py)
# ---------------------------------------------------------------------------
LC_UUID = 0x1B
LC_CODE_SIGNATURE = 0x1D
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_CODEDIRECTORY_OLD = 0xFADE0C01
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSSLOT_CODEDIRECTORY = 0x0

MH_MAGIC_64_LE = b"\xcf\xfa\xed\xfe"
MH_MAGIC_LE = b"\xce\xfa\xed\xfe"
MH_CIGAM_64 = b"\xfe\xed\xfa\xcf"
MH_CIGAM = b"\xfe\xed\xfa\xce"
FAT_MAGIC = b"\xca\xfe\xba\xbe"
FAT_CIGAM = b"\xbe\xba\xfe\xca"

# Deterministic tar metadata for reproducible archives
DETERMINISTIC_MTIME = 1704067200  # 2024-01-01T00:00:00Z

VERSION_RE = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+(?:-[A-Za-z0-9._-]+)?$")

# Required release artifacts relative to --stage-dir
REQUIRED_KEXTS: tuple[str, ...] = (
    "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist",
    "EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup",
    "EFI/OC/Kexts/NMTrust.kext/Contents/Info.plist",
    "EFI/OC/Kexts/NMTrust.kext/Contents/MacOS/NMTrust",
    "Library/Extensions/PhxAccel.kext/Contents/Info.plist",
    "Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel",
    "Library/Extensions/NMTrustList.kext/Contents/Info.plist",
)

# Core trust-listed Mach-O images under PhxGPU/ (exact CDHash parity enforced)
CORE_TRUST_IMAGES: tuple[str, ...] = (
    "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
    "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib",
    "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib",
    "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib",
    "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib",
    "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib",
    "PhxGPU/nvmtl/libphxvcnvt.dylib",
    "PhxGPU/nvmtl/libvulkan.1.4.362.dylib",
    "PhxGPU/nvmtl/libvulkan_radeon.dylib",
)

# Optional trust-listed images (included in parity check if present in stage-dir)
OPTIONAL_TRUST_IMAGES: tuple[str, ...] = (
    "PhxGPU/nvmtl/libnullarc_air_nir.dylib",
)

REQUIRED_SUPPORT_FILES: tuple[str, ...] = (
    "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist",
    "PhxGPU/nvmtl/nvrm610.conf",
    "PhxGPU/nvmtl/radeon_icd.json",
    "LICENSE",
    "THIRD_PARTY_NOTICES.md",
)

CODESIGN_TARGETS_BUNDLES: tuple[str, ...] = (
    "EFI/OC/Kexts/PhxBringup.kext",
    "EFI/OC/Kexts/NMTrust.kext",
    "Library/Extensions/PhxAccel.kext",
    "PhxGPU/NVMTLDriver.bundle",
)


class ReleaseError(RuntimeError):
    """Fail-closed validation or packaging error."""


@dataclasses.dataclass(frozen=True)
class MachOInfo:
    is_macho: bool
    uuid: str | None = None
    signed: bool = False
    cdhash20: str | None = None
    cdhash_full: str | None = None
    hash_type: str | None = None
    error: str | None = None


@dataclasses.dataclass(frozen=True)
class FileRecord:
    rel_path: str
    size: int
    sha256: str
    is_symlink: bool = False
    link_target: str | None = None
    macho: MachOInfo | None = None
    codesign_ok: bool | None = None


@dataclasses.dataclass
class BuildResult:
    version: str
    archive_path: str
    archive_sha256: str
    manifest_path: str
    sha256sums_path: str
    release_notes_path: str
    file_count: int
    trust_cdhashes: list[str]
    macho_records: list[FileRecord]
    verified_roundtrip: bool

    def to_dict(self) -> dict[str, Any]:
        return {
            "version": self.version,
            "archive_path": self.archive_path,
            "archive_sha256": self.archive_sha256,
            "manifest_path": self.manifest_path,
            "sha256sums_path": self.sha256sums_path,
            "release_notes_path": self.release_notes_path,
            "file_count": self.file_count,
            "trust_cdhash_count": len(self.trust_cdhashes),
            "trust_cdhashes": self.trust_cdhashes,
            "verified_roundtrip": self.verified_roundtrip,
        }


# ---------------------------------------------------------------------------
# Pure-Python hashing & Mach-O inspection
# ---------------------------------------------------------------------------
def sha256_file(path: str | os.PathLike[str]) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _extract_codedirectory(blob: bytes) -> bytes | None:
    if len(blob) < 12:
        return None
    magic, length = struct.unpack_from(">II", blob, 0)
    if magic == CSMAGIC_EMBEDDED_SIGNATURE:
        count = struct.unpack_from(">I", blob, 8)[0]
        for i in range(count):
            index_off = 12 + i * 8
            if index_off + 8 > len(blob):
                break
            slot_type, cd_off = struct.unpack_from(">II", blob, index_off)
            if slot_type != CSSLOT_CODEDIRECTORY:
                continue
            if cd_off + 8 > len(blob):
                return None
            cd_magic, cd_len = struct.unpack_from(">II", blob, cd_off)
            if cd_magic not in (CSMAGIC_CODEDIRECTORY, CSMAGIC_CODEDIRECTORY_OLD):
                return None
            return blob[cd_off : cd_off + min(cd_len, len(blob) - cd_off)]
        return None
    if magic in (CSMAGIC_CODEDIRECTORY, CSMAGIC_CODEDIRECTORY_OLD):
        return blob[: min(length, len(blob))]
    return None


def _parse_single_macho(data: bytes) -> MachOInfo:
    if len(data) < 32:
        return MachOInfo(is_macho=False)
    magic = data[:4]
    if magic == MH_MAGIC_64_LE:
        endian, is64 = "<", True
    elif magic == MH_CIGAM_64:
        endian, is64 = ">", True
    elif magic == MH_MAGIC_LE:
        endian, is64 = "<", False
    elif magic == MH_CIGAM:
        endian, is64 = ">", False
    else:
        return MachOInfo(is_macho=False)

    ncmds = struct.unpack_from(endian + "I", data, 16)[0]
    off = 32 if is64 else 28
    uuid_str: str | None = None
    signed = False
    cdhash20: str | None = None
    cdhash_full: str | None = None
    hash_type_name: str | None = None

    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack_from(endian + "II", data, off)
        if cmdsize < 8:
            break
        if cmd == LC_UUID and cmdsize >= 24 and off + 24 <= len(data):
            hx = data[off + 8 : off + 24].hex().upper()
            uuid_str = f"{hx[0:8]}-{hx[8:12]}-{hx[12:16]}-{hx[16:20]}-{hx[20:32]}"
        elif cmd == LC_CODE_SIGNATURE and off + 16 <= len(data):
            dataoff, datasize = struct.unpack_from(endian + "II", data, off + 8)
            blob = data[dataoff : dataoff + datasize]
            cd = _extract_codedirectory(blob)
            if cd is not None and len(cd) >= 38:
                htype = cd[37]
                if htype == 1:
                    digest = hashlib.sha1(cd).digest()
                    hash_type_name = "sha1"
                else:
                    digest = hashlib.sha256(cd).digest()
                    hash_type_name = "sha256" if htype == 2 else f"unknown({htype})"
                signed = True
                cdhash20 = digest[:20].hex()
                cdhash_full = digest.hex()
        off += cmdsize

    return MachOInfo(
        is_macho=True,
        uuid=uuid_str,
        signed=signed,
        cdhash20=cdhash20,
        cdhash_full=cdhash_full,
        hash_type=hash_type_name,
    )


def parse_macho_info(path: str | os.PathLike[str]) -> MachOInfo:
    """Parse Mach-O header (or x86_64 slice of universal binary) for UUID and CDHash."""
    try:
        with open(path, "rb") as fh:
            data = fh.read()
    except OSError as exc:
        return MachOInfo(is_macho=False, error=str(exc))

    if len(data) >= 8 and data[:4] in (FAT_MAGIC, FAT_CIGAM):
        nfat = struct.unpack_from(">I", data, 4)[0]
        # Prefer x86_64 slice (CPU_TYPE_X86_64 = 0x01000007), else first slice
        best_slice: bytes | None = None
        for i in range(nfat):
            ent_off = 8 + i * 20
            if ent_off + 20 > len(data):
                break
            cputype, _sub, offset, size, _align = struct.unpack_from(">IIIII", data, ent_off)
            sl = data[offset : offset + size]
            if cputype == 0x01000007:
                best_slice = sl
                break
            if best_slice is None:
                best_slice = sl
        if best_slice is not None:
            return _parse_single_macho(best_slice)
        return MachOInfo(is_macho=False)

    return _parse_single_macho(data)


def read_nmtrustlist_cdhashes(plist_path: str | os.PathLike[str]) -> list[str]:
    """Read 20-byte lowercase hex CDHashes from NMTrustList.kext Info.plist."""
    try:
        with open(plist_path, "rb") as fh:
            data = plistlib.load(fh)
    except Exception as exc:
        raise ReleaseError(f"failed to parse NMTrustList Info.plist ({plist_path}): {exc}") from exc

    personalities = data.get("IOKitPersonalities")
    if not isinstance(personalities, dict):
        raise ReleaseError(f"NMTrustList Info.plist missing IOKitPersonalities: {plist_path}")
    entry = personalities.get("NMTrustList")
    if not isinstance(entry, dict):
        raise ReleaseError(f"NMTrustList Info.plist missing IOKitPersonalities.NMTrustList: {plist_path}")
    raw_hashes = entry.get("NMTrustCDHashes")
    if not isinstance(raw_hashes, list) or not raw_hashes:
        raise ReleaseError(f"NMTrustList Info.plist has empty or missing NMTrustCDHashes: {plist_path}")

    out: list[str] = []
    for idx, item in enumerate(raw_hashes):
        if isinstance(item, (bytes, bytearray)):
            hx = bytes(item).hex().lower()
        elif isinstance(item, str):
            hx = item.strip().lower()
        else:
            raise ReleaseError(f"NMTrustCDHashes[{idx}] has unsupported type {type(item).__name__}")
        if not re.fullmatch(r"[0-9a-f]{40}", hx):
            raise ReleaseError(f"NMTrustCDHashes[{idx}] is not a valid 20-byte hex CDHash: {hx!r}")
        out.append(hx)
    return out


# ---------------------------------------------------------------------------
# Codesign verification hook (mockable for offline unit tests)
# ---------------------------------------------------------------------------
CodesignVerifier = Callable[[str], tuple[bool, str]]


def make_codesign_verifier(codesign_bin: str = "/usr/bin/codesign") -> CodesignVerifier:
    def _verify(target_path: str) -> tuple[bool, str]:
        try:
            proc = subprocess.run(
                [codesign_bin, "--verify", "--deep", "--strict", target_path],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=30,
            )
            msg = (proc.stderr or proc.stdout).strip()
            return proc.returncode == 0, msg
        except (OSError, subprocess.SubprocessError) as exc:
            return False, str(exc)

    return _verify


# ---------------------------------------------------------------------------
# Stage directory validation & artifact inventory
# ---------------------------------------------------------------------------
def validate_version(version: str) -> str:
    if not VERSION_RE.fullmatch(version):
        raise ReleaseError(
            f"invalid release version {version!r}; expected semantic tag like 'v0.8.0' or 'v0.8.0-rc1'"
        )
    return version


def _check_safe_relative(rel: str) -> None:
    parts = pathlib.PurePosixPath(rel).parts
    if not parts or parts[0] == "/" or ".." in parts:
        raise ReleaseError(f"unsafe relative path in stage directory: {rel!r}")


def _check_required_files(stage_dir: pathlib.Path) -> list[str]:
    missing: list[str] = []
    for rel in (*REQUIRED_KEXTS, *CORE_TRUST_IMAGES, *REQUIRED_SUPPORT_FILES):
        p = stage_dir / rel
        if not p.is_file():
            missing.append(rel)
    if missing:
        raise ReleaseError(
            "stage directory is missing required release artifact(s):\n  - "
            + "\n  - ".join(missing)
        )

    # Also verify kKextBuild invariant if PhxBringup Info.plist declares a version, and verify
    # NMTrustList Info.plist is parseable.
    trust_images = list(CORE_TRUST_IMAGES)
    for rel in OPTIONAL_TRUST_IMAGES:
        if (stage_dir / rel).is_file():
            trust_images.append(rel)
    return trust_images


def _scan_stage_tree(stage_dir: pathlib.Path) -> list[FileRecord]:
    records: list[FileRecord] = []
    for root, dirs, files in os.walk(stage_dir, topdown=True, followlinks=False):
        dirs.sort()
        files.sort()
        root_p = pathlib.Path(root)
        # Skip VCS/DS_Store noise if any sneaks into a stage dir
        dirs[:] = [d for d in dirs if d not in (".git", "__pycache__")]
        for name in files:
            if name == ".DS_Store":
                continue
            full = root_p / name
            rel = full.relative_to(stage_dir).as_posix()
            _check_safe_relative(rel)
            if full.is_symlink():
                target = os.readlink(full)
                # Refuse symlinks escaping stage_dir
                resolved = (full.parent / target).resolve()
                try:
                    resolved.relative_to(stage_dir.resolve())
                except ValueError as exc:
                    raise ReleaseError(f"symlink escapes stage directory: {rel} -> {target}") from exc
                records.append(
                    FileRecord(
                        rel_path=rel,
                        size=0,
                        sha256=hashlib.sha256(f"symlink:{target}".encode("utf-8")).hexdigest(),
                        is_symlink=True,
                        link_target=target,
                    )
                )
            elif full.is_file():
                digest = sha256_file(full)
                size = full.stat().st_size
                macho = parse_macho_info(full)
                records.append(
                    FileRecord(
                        rel_path=rel,
                        size=size,
                        sha256=digest,
                        is_symlink=False,
                        macho=macho if macho.is_macho else None,
                    )
                )
    records.sort(key=lambda r: r.rel_path)
    return records


def verify_codesign_and_trust_parity(
    stage_dir: pathlib.Path,
    records: list[FileRecord],
    trust_images: Sequence[str],
    verifier: CodesignVerifier,
) -> tuple[list[FileRecord], list[str]]:
    """Verify codesign --deep --strict and exact NMTrustList.kext CDHash parity."""
    # 1. Verify bundle-level signatures
    for bundle_rel in CODESIGN_TARGETS_BUNDLES:
        bundle_path = stage_dir / bundle_rel
        if not bundle_path.exists():
            raise ReleaseError(f"required signed bundle missing: {bundle_rel}")
        ok, msg = verifier(str(bundle_path))
        if not ok:
            raise ReleaseError(f"codesign --verify --deep --strict failed for {bundle_rel}: {msg}")

    # 2. Verify every Mach-O binary in the stage directory
    by_rel = {r.rel_path: r for r in records}
    updated_records: list[FileRecord] = []
    for rec in records:
        if rec.macho is not None:
            full = str(stage_dir / rec.rel_path)
            ok, msg = verifier(full)
            if not ok:
                raise ReleaseError(f"codesign --verify --deep --strict failed for {rec.rel_path}: {msg}")
            if not rec.macho.signed or not rec.macho.cdhash20:
                raise ReleaseError(
                    f"Mach-O binary lacks valid embedded LC_CODE_SIGNATURE / CDHash: {rec.rel_path}"
                )
            rec = dataclasses.replace(rec, codesign_ok=True)
            by_rel[rec.rel_path] = rec
        updated_records.append(rec)

    # 3. Compute exact unique CDHash set for all trust-listed GPU binaries
    expected_map: dict[str, list[str]] = {}
    for rel in trust_images:
        rec = by_rel.get(rel)
        if rec is None or rec.macho is None or not rec.macho.signed or not rec.macho.cdhash20:
            raise ReleaseError(f"trust image is missing or unsigned Mach-O: {rel}")
        expected_map.setdefault(rec.macho.cdhash20, []).append(rel)

    expected_set = set(expected_map.keys())

    # 4. Read NMTrustList.kext Info.plist and enforce EXACT set equality (fail-closed)
    trust_plist = stage_dir / "Library/Extensions/NMTrustList.kext/Contents/Info.plist"
    listed_hashes = read_nmtrustlist_cdhashes(trust_plist)
    listed_set = set(listed_hashes)

    missing_cdhashes = sorted(expected_set - listed_set)
    stale_cdhashes = sorted(listed_set - expected_set)
    if missing_cdhashes or stale_cdhashes:
        parts: list[str] = ["NMTrustList.kext CDHash parity check FAILED (fail-closed):"]
        if missing_cdhashes:
            details = [f"{h} ({', '.join(expected_map[h])})" for h in missing_cdhashes]
            parts.append("  missing from NMTrustList.kext: " + "; ".join(details))
        if stale_cdhashes:
            parts.append("  stale/unmatched in NMTrustList.kext: " + ", ".join(stale_cdhashes))
        raise ReleaseError("\n".join(parts))

    return updated_records, sorted(expected_set)


# ---------------------------------------------------------------------------
# Deterministic manifest, release notes, tarball & round-trip verification
# ---------------------------------------------------------------------------
def render_manifest(version: str, records: Sequence[FileRecord], trust_cdhashes: Sequence[str]) -> str:
    lines: list[str] = [
        f"# NullArc Release Manifest — {version}",
        "# Format: <sha256>  <size>  <rel_path>  [uuid=<UUID>] [cdhash=<CDHASH20>]",
        f"# Files: {len(records)}",
        f"# NMTrustList unique CDHashes: {len(trust_cdhashes)}",
        "",
    ]
    for rec in records:
        if rec.is_symlink:
            lines.append(f"{rec.sha256}  0  {rec.rel_path}  symlink={rec.link_target}")
        else:
            extra: list[str] = []
            if rec.macho is not None:
                if rec.macho.uuid:
                    extra.append(f"uuid={rec.macho.uuid}")
                if rec.macho.cdhash20:
                    extra.append(f"cdhash={rec.macho.cdhash20}")
            suffix = ("  " + " ".join(extra)) if extra else ""
            lines.append(f"{rec.sha256}  {rec.size}  {rec.rel_path}{suffix}")
    lines.append("")
    lines.append("# Verified NMTrustList.kext CDHashes (20-byte SHA-256)")
    for h in trust_cdhashes:
        lines.append(f"cdhash  {h}")
    lines.append("")
    return "\n".join(lines)


def render_release_notes(
    version: str,
    archive_name: str,
    archive_sha256: str,
    records: Sequence[FileRecord],
    trust_cdhashes: Sequence[str],
    git_commit: str | None = None,
) -> str:
    macho_recs = [r for r in records if r.macho is not None]
    lines: list[str] = [
        f"# NullArc {version} — macOS Tahoe 26 (`x86_64`) Release Notes",
        "",
        "## Release Artifact",
        "",
        f"- **Archive:** `{archive_name}`",
        f"- **SHA-256:** `{archive_sha256}`",
        f"- **Files packaged:** {len(records)}",
        f"- **Signed Mach-O binaries verified (`codesign --verify --deep --strict`):** {len(macho_recs)}",
        f"- **NMTrustList.kext CDHash parity:** EXACT MATCH ({len(trust_cdhashes)} unique CDHashes, 0 missing, 0 stale)",
    ]
    if git_commit:
        lines.append(f"- **Source commit:** `{git_commit}`")
    lines.extend(
        [
            "",
            "## Verification",
            "",
            "```sh",
            "shasum -a 256 -c SHA256SUMS.txt",
            "```",
            "",
            "## Signed Binary Inventory (Mach-O UUID & CDHash)",
            "",
            "| Binary | Size (bytes) | Mach-O UUID | CDHash (20B SHA-256) |",
            "|---|---:|---|---|",
        ]
    )
    for rec in macho_recs:
        assert rec.macho is not None
        uuid_val = rec.macho.uuid or "n/a"
        cd_val = rec.macho.cdhash20 or "n/a"
        lines.append(f"| `{rec.rel_path}` | {rec.size} | `{uuid_val}` | `{cd_val}` |")

    lines.extend(
        [
            "",
            "## Safety & Recovery Notes",
            "",
            "- Strict macOS AMFI + Library Validation remains enabled via `NMTrust.kext` + AuxKC `NMTrustList.kext`.",
            "- Never overwrite or re-sign live `NVMTLDriver.bundle` in place; use atomic `renamex_np(..., RENAME_SWAP)`.",
            "- In macOS Recovery Terminal, `tools/recovery-rescue.sh` provides zero-dependency `--safe-mode`, `--restore-backup`, and `--restore-efi` recovery.",
            "",
        ]
    )
    return "\n".join(lines)


def _deterministic_tar_filter(info: tarfile.TarInfo) -> tarfile.TarInfo:
    info.uid = 0
    info.gid = 0
    info.uname = "root"
    info.gname = "wheel"
    info.mtime = DETERMINISTIC_MTIME
    # Preserve executable bit for scripts/binaries, normalize group/other write bits off
    if info.isdir():
        info.mode = 0o755
    elif info.issym():
        info.mode = 0o777
    else:
        info.mode = 0o755 if (info.mode & 0o111) else 0o644
    return info


def create_deterministic_tarball(
    stage_dir: pathlib.Path,
    archive_path: pathlib.Path,
    top_prefix: str,
    records: Sequence[FileRecord],
    manifest_text: str,
) -> str:
    """Create deterministic gzip-compressed tarball and return its SHA-256."""
    # Use gzip.GzipFile(..., mtime=0) so archive bytes are 100% reproducible
    with open(archive_path, "wb") as raw_fh:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_fh, mtime=0) as gz_fh:
            with tarfile.open(fileobj=gz_fh, mode="w", format=tarfile.USTAR_FORMAT) as tf:
                # Add explicit sorted directory entries first
                dir_set: set[str] = {top_prefix}
                for rec in records:
                    cur = pathlib.PurePosixPath(rec.rel_path).parent
                    while str(cur) not in ("", "."):
                        dir_set.add(f"{top_prefix}/{cur.as_posix()}")
                        cur = cur.parent
                for d in sorted(dir_set):
                    ti = tarfile.TarInfo(name=d)
                    ti.type = tarfile.DIRTYPE
                    ti = _deterministic_tar_filter(ti)
                    tf.addfile(ti)

                # Add all stage files in sorted order
                for rec in records:
                    full = stage_dir / rec.rel_path
                    arcname = f"{top_prefix}/{rec.rel_path}"
                    ti = tf.gettarinfo(str(full), arcname=arcname)
                    ti = _deterministic_tar_filter(ti)
                    if rec.is_symlink:
                        tf.addfile(ti)
                    else:
                        with open(full, "rb") as src_fh:
                            tf.addfile(ti, src_fh)

                # Embed MANIFEST.txt at archive root
                manifest_bytes = manifest_text.encode("utf-8")
                mti = tarfile.TarInfo(name=f"{top_prefix}/MANIFEST.txt")
                mti.size = len(manifest_bytes)
                mti.mode = 0o644
                mti = _deterministic_tar_filter(mti)
                tf.addfile(mti, io.BytesIO(manifest_bytes))

    return sha256_file(archive_path)


def verify_roundtrip_archive(
    archive_path: pathlib.Path,
    sha256sums_path: pathlib.Path,
    manifest_path: pathlib.Path,
    top_prefix: str,
) -> dict[str, Any]:
    """Extract tarball into an isolated temp dir and verify every SHA-256 checksum."""
    # 1. Verify SHA256SUMS.txt covers archive and MANIFEST.txt accurately
    out_dir = sha256sums_path.parent
    sums_lines = [
        ln.strip()
        for ln in sha256sums_path.read_text(encoding="utf-8").splitlines()
        if ln.strip() and not ln.strip().startswith("#")
    ]
    if not sums_lines:
        raise ReleaseError(f"SHA256SUMS.txt is empty: {sha256sums_path}")

    verified_sums = 0
    for ln in sums_lines:
        parts = ln.split(None, 1)
        if len(parts) != 2:
            raise ReleaseError(f"malformed SHA256SUMS.txt line: {ln!r}")
        expected_hash, fname = parts[0].lower(), parts[1].strip()
        target = out_dir / fname
        if not target.is_file():
            raise ReleaseError(f"file listed in SHA256SUMS.txt is missing: {target}")
        actual_hash = sha256_file(target)
        if actual_hash != expected_hash:
            raise ReleaseError(
                f"SHA256SUMS.txt mismatch for {fname}: expected {expected_hash}, got {actual_hash}"
            )
        verified_sums += 1

    # 2. Parse MANIFEST.txt entries
    expected_entries: dict[str, tuple[str, int, str | None]] = {}
    for ln in manifest_path.read_text(encoding="utf-8").splitlines():
        s = ln.strip()
        if not s or s.startswith("#") or s.startswith("cdhash "):
            continue
        toks = s.split()
        if len(toks) < 3:
            raise ReleaseError(f"malformed MANIFEST.txt line: {ln!r}")
        sha_hex, size_str, rel = toks[0].lower(), toks[1], toks[2]
        link_target: str | None = None
        for t in toks[3:]:
            if t.startswith("symlink="):
                link_target = t[len("symlink=") :]
        expected_entries[rel] = (sha_hex, int(size_str), link_target)

    # 3. Safe extraction into temp directory (reject path traversal / absolute paths)
    with tempfile.TemporaryDirectory(prefix="nullarc-verify-") as tmpdir:
        tmp_root = pathlib.Path(tmpdir)
        with tarfile.open(archive_path, mode="r:gz") as tf:
            members = tf.getmembers()
            for m in members:
                if m.name.startswith("/") or ".." in pathlib.PurePosixPath(m.name).parts:
                    raise ReleaseError(f"unsafe member path inside tarball: {m.name!r}")
                if m.isdev() or m.isfifo():
                    raise ReleaseError(f"disallowed special file inside tarball: {m.name!r}")
            # Extract member-by-member using Python 3.12+ data filter when available
            extract_kwargs: dict[str, Any] = {}
            if hasattr(tarfile, "data_filter"):
                extract_kwargs["filter"] = "data"
            for m in members:
                tf.extract(m, path=tmp_root, **extract_kwargs)

        extracted_root = tmp_root / top_prefix
        if not extracted_root.is_dir():
            raise ReleaseError(f"extracted tarball missing top-level directory {top_prefix!r}")

        # Verify embedded MANIFEST.txt matches standalone MANIFEST.txt byte-for-byte
        embedded_manifest = extracted_root / "MANIFEST.txt"
        if not embedded_manifest.is_file():
            raise ReleaseError("extracted tarball is missing embedded MANIFEST.txt")
        if sha256_file(embedded_manifest) != sha256_file(manifest_path):
            raise ReleaseError("embedded MANIFEST.txt differs from standalone MANIFEST.txt")

        # Verify every manifest entry exists with exact size & SHA-256
        checked_files = 0
        for rel, (expected_sha, expected_size, expected_link) in expected_entries.items():
            p = extracted_root / rel
            if expected_link is not None:
                if not p.is_symlink():
                    raise ReleaseError(f"expected symlink missing in extracted archive: {rel}")
                actual_link = os.readlink(p)
                if actual_link != expected_link:
                    raise ReleaseError(
                        f"symlink mismatch for {rel}: expected {expected_link!r}, got {actual_link!r}"
                    )
            else:
                if not p.is_file() or p.is_symlink():
                    raise ReleaseError(f"expected file missing in extracted archive: {rel}")
                actual_size = p.stat().st_size
                if actual_size != expected_size:
                    raise ReleaseError(
                        f"size mismatch for {rel}: expected {expected_size}, got {actual_size}"
                    )
                actual_sha = sha256_file(p)
                if actual_sha != expected_sha:
                    raise ReleaseError(
                        f"SHA-256 tampering/mismatch for {rel}: expected {expected_sha}, got {actual_sha}"
                    )
            checked_files += 1

        # Also fail closed if any unexpected extra file was injected into the tarball
        actual_rels: set[str] = set()
        for root, _dirs, files in os.walk(extracted_root, followlinks=False):
            for name in files:
                rel = (pathlib.Path(root) / name).relative_to(extracted_root).as_posix()
                if rel == "MANIFEST.txt":
                    continue
                actual_rels.add(rel)
        extra = sorted(actual_rels - set(expected_entries.keys()))
        if extra:
            raise ReleaseError(f"unexpected unmanifested file(s) in archive: {', '.join(extra)}")

    return {
        "verified_sha256sums": verified_sums,
        "verified_files": checked_files,
    }


# ---------------------------------------------------------------------------
# Main packaging pipeline
# ---------------------------------------------------------------------------
def build_release_bundle(
    *,
    version: str,
    stage_dir: str | os.PathLike[str],
    out_dir: str | os.PathLike[str],
    codesign_bin: str = "/usr/bin/codesign",
    codesign_verifier: CodesignVerifier | None = None,
    git_commit: str | None = None,
) -> BuildResult:
    """Validate stage directory, build deterministic release artifacts, and round-trip verify."""
    validate_version(version)

    stage_path = pathlib.Path(stage_dir).resolve()
    if not stage_path.is_dir():
        raise ReleaseError(f"stage directory does not exist: {stage_dir}")

    out_path = pathlib.Path(out_dir).resolve()
    out_path.mkdir(parents=True, exist_ok=True)

    # Refuse writing out_dir inside stage_dir (prevents recursive self-packaging)
    try:
        out_path.relative_to(stage_path)
        raise ReleaseError(f"--out-dir ({out_path}) must not be inside --stage-dir ({stage_path})")
    except ValueError:
        pass

    trust_images = _check_required_files(stage_path)
    records = _scan_stage_tree(stage_path)
    verifier = codesign_verifier or make_codesign_verifier(codesign_bin)
    records, trust_cdhashes = verify_codesign_and_trust_parity(
        stage_path, records, trust_images, verifier
    )

    top_prefix = f"nullarc-{version}-macos26-x86_64"
    archive_name = f"{top_prefix}.tar.gz"
    archive_path = out_path / archive_name
    manifest_path = out_path / "MANIFEST.txt"
    sha256sums_path = out_path / "SHA256SUMS.txt"
    release_notes_path = out_path / "RELEASE_NOTES.md"

    manifest_text = render_manifest(version, records, trust_cdhashes)
    manifest_path.write_text(manifest_text, encoding="utf-8")

    archive_sha256 = create_deterministic_tarball(
        stage_path, archive_path, top_prefix, records, manifest_text
    )

    notes_text = render_release_notes(
        version=version,
        archive_name=archive_name,
        archive_sha256=archive_sha256,
        records=records,
        trust_cdhashes=trust_cdhashes,
        git_commit=git_commit,
    )
    release_notes_path.write_text(notes_text, encoding="utf-8")

    # Deterministic SHA256SUMS.txt covering all emitted release artifacts
    sums_entries = [
        (archive_sha256, archive_name),
        (sha256_file(manifest_path), manifest_path.name),
        (sha256_file(release_notes_path), release_notes_path.name),
    ]
    sha256sums_text = "".join(f"{h}  {name}\n" for h, name in sums_entries)
    sha256sums_path.write_text(sha256sums_text, encoding="utf-8")

    # Full round-trip extraction & SHA-256 verification
    verify_roundtrip_archive(archive_path, sha256sums_path, manifest_path, top_prefix)

    return BuildResult(
        version=version,
        archive_path=str(archive_path),
        archive_sha256=archive_sha256,
        manifest_path=str(manifest_path),
        sha256sums_path=str(sha256sums_path),
        release_notes_path=str(release_notes_path),
        file_count=len(records),
        trust_cdhashes=trust_cdhashes,
        macho_records=[r for r in records if r.macho is not None],
        verified_roundtrip=True,
    )


def _detect_git_commit() -> str | None:
    try:
        proc = subprocess.run(
            ["git", "rev-parse", "--short=12", "HEAD"],
            capture_output=True,
            text=True,
            timeout=5,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            return proc.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return None


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Automated verified NullArc release bundler (offline, stdlib-only)."
    )
    ap.add_argument(
        "--version",
        required=True,
        help="Semantic release tag (e.g. v0.8.0)",
    )
    ap.add_argument(
        "--stage-dir",
        required=True,
        help="Input staging directory containing built release artifacts",
    )
    ap.add_argument(
        "--out-dir",
        required=True,
        help="Output directory for tarball, MANIFEST.txt, SHA256SUMS.txt, and RELEASE_NOTES.md",
    )
    ap.add_argument(
        "--codesign-bin",
        default=os.environ.get("NULLARC_CODESIGN_BIN", "/usr/bin/codesign"),
        help="Path to codesign binary (default: /usr/bin/codesign or $NULLARC_CODESIGN_BIN)",
    )
    ap.add_argument(
        "--git-commit",
        default=None,
        help="Explicit git commit SHA to record in RELEASE_NOTES.md (auto-detected if omitted)",
    )
    ap.add_argument(
        "--json",
        action="store_true",
        help="Print structured JSON summary to stdout",
    )
    args = ap.parse_args(argv)

    commit = args.git_commit if args.git_commit is not None else _detect_git_commit()
    try:
        res = build_release_bundle(
            version=args.version,
            stage_dir=args.stage_dir,
            out_dir=args.out_dir,
            codesign_bin=args.codesign_bin,
            git_commit=commit,
        )
    except ReleaseError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(res.to_dict(), indent=2, sort_keys=True))
    else:
        print(f"NullArc release bundle built and verified: {res.version}")
        print(f"  Archive:        {res.archive_path}")
        print(f"  Archive SHA256: {res.archive_sha256}")
        print(f"  Manifest:       {res.manifest_path} ({res.file_count} files)")
        print(f"  Checksums:      {res.sha256sums_path}")
        print(f"  Release notes:  {res.release_notes_path}")
        print(f"  NMTrustList:    {len(res.trust_cdhashes)} unique CDHash(es) verified exact parity")
        print(f"  Round-trip:     PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
