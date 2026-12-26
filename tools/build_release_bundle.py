#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Automated verified release packager for NullArc (v0.8.0 Wave 4-6 artifacts, v0.9.0 Wave 7,
v0.12.0 Waves 10-14E, v0.13.0 Waves 15-18A).

Offline, stdlib-only Python 3 release bundler that:
  1. Enforces source invariants: ``kKextBuild == 36`` in
     ``src/phxbringup/v2/PhxV2Tables.h``, the SMCPhxSensor contract (11 core
     CPU/GPU AppleSMC keys; v0.12.0+ also enforces the 15 read-only fan keys +
     ``1.2.1`` version), PhxAccel ``debug.phxfb_bl_gamma``, and the Stage 3
     AIR-NIR Graphics ABI v2 surface (6 exported symbols, ``NVMTL_AIR_COMPILER_TEX``
     opt-in gate). v0.13.0+ additionally enforces the PhxBringup 12 KiB log ring
     (``kSlotBytes = 192``, ``PHXN_LOG_RING_MAX_INLINE_ENTRIES 21u``), the nine
     read-only SMU13 STT sysctls, the ``phx_log_dump`` selector-114 reader, and
     the Wave 18A G2 point-sprite/POS-format + FC/GFX_TEX_EXT source gates.
  2. Validates every required release artifact exists inside ``--stage-dir``
     (PhxBringup v2, NMTrust, SMCPhxSensor, PhxAccel, NMTrustList, NVMTLDriver,
     libnullarc_air_nir.dylib, libphxvcnvt.dylib, PhxVcnVideoDecoder.bundle,
     phx_boot_bringup, SSDT-DYTC-50W.aml, tools/recovery-rescue.sh, install/).
  3. Verifies PCI ID matches for staged PhxBringup.kext and PhxAccel.kext
     against the checked-out source plists (4 supported RDNA 3 / 3.5 IDs).
  4. Parses Mach-O ``LC_UUID``, ``LC_CODE_SIGNATURE`` CodeDirectory CDHashes,
     ``LC_SYMTAB`` exported symbols, and ``LC_LOAD_DYLIB`` dependencies directly
     in pure Python (no external deps).
  5. Enforces the exact v0.8.0 ABI gates: ``libnullarc_air_nir.dylib`` exports
     exactly 6 symbols and links exactly 3 ``/usr/lib`` system dylibs;
     ``libphxvcnvt.dylib`` exports the exact 19-symbol VCN factory surface
     including ``_PhxVcnVtCreateInstance`` and ``_PhxVcnVtCreateEncoderInstance``;
     ``PhxVcnVideoDecoder.bundle``
     declares the 5 clear default codecs and zero DRM/FairPlay fourccs.
  6. Runs ``codesign --verify --deep --strict`` on every Mach-O binary and bundle
     (configurable via ``--codesign-bin`` or ``NULLARC_CODESIGN_BIN`` for offline
     testing and CI mocks).
  7. Enforces strict exact parity between every signed GPU trust image's CDHash
     and ``Library/Extensions/NMTrustList.kext/Contents/Info.plist``
     (``NMTrustCDHashes``) with an exact 9-CDHash gate, zero duplicates, zero
     missing, zero stale, and zero unlisted Mach-O images under ``PhxGPU/``.
  8. Emits deterministic ``MANIFEST.txt`` (schema
     ``nullarc-release-manifest/2``), ``SHA256SUMS.txt``, ``RELEASE_NOTES.md``,
     and ``nullarc-<version>-macos26-x86_64.tar.gz`` (sorted members, normalized
     mtime/uid/gid for reproducible builds).
  9. Performs full round-trip tarball extraction into a temporary directory,
     validates MANIFEST schema, and verifies every extracted file's SHA-256
     against ``MANIFEST.txt`` and the archive's SHA-256 against
     ``SHA256SUMS.txt``.

Zero live system mutations: only reads ``--stage-dir`` (plus checked-out source
invariants) and writes ``--out-dir`` unless ``--dry-run`` is requested. The
``--synthetic-fixture`` mode builds a complete synthetic v0.8.0 stage and runs
every gate 100% offline without root, live EFI access, or ``codesign``.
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
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from typing import Any, Callable, Sequence

DEFAULT_REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]

# ---------------------------------------------------------------------------
# Mach-O / CodeDirectory constants (mirrors tools/security/gen-cdhash-manifest.py)
# ---------------------------------------------------------------------------
LC_SYMTAB = 0x02
LC_LOAD_DYLIB = 0x0C
LC_ID_DYLIB = 0x0D
LC_UUID = 0x1B
LC_CODE_SIGNATURE = 0x1D
LC_LOAD_WEAK_DYLIB = 0x80000018
LC_REEXPORT_DYLIB = 0x8000001F
LC_LAZY_LOAD_DYLIB = 0x20
LC_LOAD_UPWARD_DYLIB = 0x80000023
DYLIB_LOAD_COMMANDS = frozenset(
    {
        LC_LOAD_DYLIB,
        LC_LOAD_WEAK_DYLIB,
        LC_REEXPORT_DYLIB,
        LC_LAZY_LOAD_DYLIB,
        LC_LOAD_UPWARD_DYLIB,
    }
)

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
MANIFEST_SCHEMA = "nullarc-release-manifest/2"
EXPECTED_KEXT_BUILD = 36
EXPECTED_TRUST_CDHASH_COUNT = 9

EXPECTED_PCI_MATCH_TOKENS: tuple[str, ...] = (
    "0x15bf1002",
    "0x15c81002",
    "0x164e1002",
    "0x19001002",
)

EXPECTED_AIR_NIR_SYMBOLS: tuple[str, ...] = (
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
)

EXPECTED_AIR_NIR_SYSLIBS: tuple[str, ...] = (
    "/usr/lib/libSystem.B.dylib",
    "/usr/lib/libc++.1.dylib",
    "/usr/lib/libz.1.dylib",
)

EXPECTED_VCNVT_EXPORTS: frozenset[str] = frozenset(
    {
        "_NMXVT_Register",
        "_NVEncVT_Register",
        "_PhxVcnVtCreateEncoderInstance",
        "_PhxVcnVtCreateInstance",
        "_PhxVcnVtDecoderAbiAvailable",
        "_PhxVcnVtEncoderAbiAvailable",
        "_PhxVcnVtEncoderFactoryCalls",
        "_PhxVcnVtFactoryCalls",
        "_PhxVcnVtIsEncoderRegistered",
        "_PhxVcnVtIsRegistered",
        "_PhxVcnVtLastDeclineReason",
        "_PhxVcnVtLiveDecoderObjects",
        "_PhxVcnVtLiveEncoderObjects",
        "_PhxVcnVtProfileSupported",
        "_PhxVcnVtResetDiagnostics",
        "_PhxVcnVtResetEncoderDiagnostics",
        "_PhxVcnVtSetTestEncodeTransport",
        "_PhxVcnVtSetTestTransport",
        "_PhxVcnVtSupportedCodecCalls",
    }
)

EXPECTED_TRANSLATOR_EXPORTS: frozenset[str] = frozenset(
    {
        "_nvmtl_link_externs",
        "_nvmtl_link_runtime",
        "_nvmtl_link_visible",
        "_nvmtl_lower_buffer_addresses",
        "_nvmtl_lower_buffer_addresses_ex",
        "_nvmtl_lower_buffer_addresses_g2",
        "_nvmtl_lower_mesh",
        "_nvmtl_lower_mesh2",
        "_nvmtl_reflect",
        "_nvmtl_reflect_fc",
        "_nvmtl_translate",
        "_nvmtl_translate_fc",
        "_nvmtl_translate_free",
        "_nvmtl_translate_samplers",
        "_nvmtl_translate_set_caps",
        "_nvmtl_translate_set_raster_sample_count",
        "_nvmtl_translate_set_threadgroup_lengths",
        "_nvmtl_translate_set_vertex_amplification_count",
        "_nvmtl_visible_refs",
    }
)
TRANSLATOR_INSTALL_NAME = "@rpath/libnvmtl_translate.dylib"
TRANSLATOR_DYLIB_REL = "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib"

# Release profiles: v0.8.0 keeps the original Wave 6 Final gates; v0.9.0 adds
# Wave 7 runbook/release-notes inventory, strict 5-codec default video bundle,
# Phase 15 AIR-NIR source gate, and optional staged translator 19-export ABI.
# v0.12.0 (Waves 10-14E) inherits every v0.9.0 gate and adds the SMCPhxSensor
# 1.2.1 26-key contract (11 CPU/GPU telemetry keys + 15 read-only EC fan keys).
# v0.13.0 (Waves 15-18A) inherits every v0.12.0 gate and adds the PhxBringup
# 12 KiB log ring / SMU13 STT telemetry source gates, the clean 355-byte
# SSDT-DYTC-50W.aml check, and the v0.13.0 release-notes inventory.
RELEASE_PROFILE_V080 = "v0.8.0"
RELEASE_PROFILE_V090 = "v0.9.0"
RELEASE_PROFILE_V0120 = "v0.12.0"
RELEASE_PROFILE_V0130 = "v0.13.0"
RELEASE_PROFILES: tuple[str, ...] = (
    RELEASE_PROFILE_V080,
    RELEASE_PROFILE_V090,
    RELEASE_PROFILE_V0120,
    RELEASE_PROFILE_V0130,
)


def profile_includes_wave7_gates(profile: str) -> bool:
    """v0.9.0+ profiles enforce the Wave 7 gates and strict 5-codec video bundle."""
    return profile in (
        RELEASE_PROFILE_V090,
        RELEASE_PROFILE_V0120,
        RELEASE_PROFILE_V0130,
    )


def profile_includes_v0120_smc_contract(profile: str) -> bool:
    """v0.12.0+ profiles enforce the SMCPhxSensor 1.2.1 26-key contract."""
    return profile in (RELEASE_PROFILE_V0120, RELEASE_PROFILE_V0130)


# v0.13.0 (Waves 15-18A) source gates. Each tuple is (repo-relative path, token).
V0130_SOURCE_GATES: tuple[tuple[str, str], ...] = (
    ("src/phxbringup/core/phx_log_ring.h", "kSlotBytes = 192"),
    ("src/phxbringup/PhxNativeABI.h", "PHXN_LOG_RING_MAX_INLINE_ENTRIES 21u"),
    ("src/phxbringup/v2/PhxBringupService.cpp", "registerPmSttTelemetrySysctls"),
    ("src/phxbringup/v2/PhxBringupService.cpp", "phx_pm_avg_socket_mw"),
    ("tools/phx-log-dump/phx_log_dump.c", "PHXN_SEL_DBG_FAULT"),
    ("src/nmplugin/nvmtl_native_render_g2_runtime.c", "G2 SPI_SHADER_POS_FORMAT"),
    ("src/nmplugin/nvmtl_air_nir_loader.c", "NVMTL_AIR_COMPILER_FC"),
    ("src/nmplugin/nvmtl_air_nir_loader.c", "NVMTL_AIR_COMPILER_GFX_TEX_EXT"),
)

V0130_RELEASE_NOTES_REL = "docs/RELEASE-v0.13.0.md"
V0130_RELEASE_NOTES_TOKENS: tuple[str, ...] = (
    "v0.13.0",
    "Wave 18A",
    "31D420D2",
    "fb901c0e",
    "E9C202C9",
    "adc8e082",
    "2B1E2E5B",
    "kKextBuild=36",
    "9-CDHash",
    "Wave 15",
    "Wave 16",
    "Wave 17",
)
EXPECTED_V0130_SSDT_LENGTH = 355

WAVE7_RUNBOOK_REL = "docs/WAVE7-ACCEPTANCE-RUNBOOK.md"
WAVE7_RELEASE_DRAFT_REL = "docs/RELEASE-v0.9.0-DRAFT.md"
WAVE7_ROADMAP_REL = "docs/roadmap.md"

WAVE7_SOURCE_GATES: tuple[tuple[str, str], ...] = (
    ("src/nmplugin/nvmtl_ws_hotpath.h", "NVMTL_WS_HOTPATH_OPT"),
    ("src/nmplugin/nvmtl_native_render_shadow_diff.h", "NVMTL_RENDER_SHADOW_DIFF"),
    ("src/nmplugin/nvmtl_air_nir_loader.h", "NVMTL_AIR_COMPILER_PHASE15"),
    ("src/vcn/phx_vcn_zerocopy.h", "PHX_VCN_ZEROCOPY_OUT"),
    ("src/nmplugin/nvmtl_native_metal_bus.h", "NVMTL_BACKEND"),
)

WAVE7_DOC_TOKENS: dict[str, tuple[str, ...]] = {
    WAVE7_RUNBOOK_REL: (
        "Phase A",
        "Phase B",
        "verify_wave7_staging.py",
        "NVMTL_WS_HOTPATH_OPT",
        "PHX_VCN_ZEROCOPY_OUT",
        "NVMTL_AIR_COMPILER_PHASE15",
        "NVMTL_RENDER_SHADOW_DIFF",
        "compute_metal_e2e",
        "NVMTL_BACKEND=native",
        "phx_gfxoff_soak.sh",
        "debug.phx_vcn_gpuvm=1",
    ),
    WAVE7_RELEASE_DRAFT_REL: (
        "DRAFT",
        "v0.9.0",
        "Wave 7",
        "PR #156",
        "PR #162",
        "pending",
        "kKextBuild=36",
    ),
}

EXPECTED_SMC_KEYS: tuple[str, ...] = (
    "PCPC",
    "PCPG",
    "PCPT",
    "PG0R",
    "PSTR",
    "TC0D",
    "TC0E",
    "TC0F",
    "TC0P",
    "TG0D",
    "TG0P",
)

# SMCPhxSensor 1.2.1 (Item 252 / 255) read-only ThinkBook EC fan contract
# (FNum + per-fan F0*/F1*). Enforced by the v0.12.0+ release profile.
EXPECTED_SMC_FAN_KEYS: tuple[str, ...] = (
    "F0Ac",
    "F0ID",
    "F0Md",
    "F0Mn",
    "F0Mx",
    "F0Sf",
    "F0Tg",
    "F1Ac",
    "F1ID",
    "F1Md",
    "F1Mn",
    "F1Mx",
    "F1Sf",
    "F1Tg",
    "FNum",
)

EXPECTED_SMC_LIBRARIES: tuple[str, ...] = (
    "as.vit9696.Lilu",
    "as.vit9696.VirtualSMC",
    "com.apple.iokit.IOPCIFamily",
)

EXPECTED_DEFAULT_CODECS: tuple[str, ...] = ("avc1", "avc3", "hvc1", "hev1", "av01")
EXPECTED_DEFAULT_ENCODER_CODECS: tuple[str, ...] = ("avc1", "hvc1")
ALLOWED_EXTRA_CODECS: frozenset[str] = frozenset({"vp09"})
FORBIDDEN_DRM_FOURCCS: frozenset[str] = frozenset(
    {"drmi", "zavc", "cavc", "qavc", "qhvc", "chvc", "ohvc", "qvp9", "qav1"}
)

# Required release artifacts relative to --stage-dir
REQUIRED_KEXTS: tuple[str, ...] = (
    "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist",
    "EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup",
    "EFI/OC/Kexts/NMTrust.kext/Contents/Info.plist",
    "EFI/OC/Kexts/NMTrust.kext/Contents/MacOS/NMTrust",
    "EFI/OC/Kexts/SMCPhxSensor.kext/Contents/Info.plist",
    "EFI/OC/Kexts/SMCPhxSensor.kext/Contents/MacOS/SMCPhxSensor",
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

# v0.8.0 required trust-listed userspace images: Stage 3 AIR->NIR compiler dylib
# and the cold-start CoreMedia video plugin binary (strict AMFI allow-list).
REQUIRED_TRUST_IMAGES: tuple[str, ...] = (
    "PhxGPU/nvmtl/libnullarc_air_nir.dylib",
    "Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder",
)

# Backwards-compatible alias for the libnullarc_air_nir.dylib trust image.
OPTIONAL_TRUST_IMAGES: tuple[str, ...] = ("PhxGPU/nvmtl/libnullarc_air_nir.dylib",)

REQUIRED_SUPPORT_FILES: tuple[str, ...] = (
    "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist",
    "PhxGPU/nvmtl/nvrm610.conf",
    "PhxGPU/nvmtl/radeon_icd.json",
    "Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/Info.plist",
    "gpu/phxctl/phx_boot_bringup",
    "install/install.sh",
    "install/uninstall.sh",
    "LICENSE",
    "THIRD_PARTY_NOTICES.md",
)

# Self-contained release CLI files bundled at the archive root (no repo checkout needed).
BUNDLED_CLI_WRAPPER_REL = "nullarc-ctl"
BUNDLED_CLI_INSTALL_SH_REL = "install.sh"
BUNDLED_CLI_PACKAGE_REL = "tools/nullarc_ctl"
BUNDLED_CLI_GEN_CDHASH_REL = "tools/security/gen-cdhash-manifest.py"
BUNDLED_CLI_ROOT_INSTALL_SH = """#!/bin/sh
# SPDX-License-Identifier: MIT
# NullArc self-contained release bootstrap wrapper.
# Thin convenience wrapper for: ./nullarc-ctl setup "$@"
# Every mutating setup action still defaults strictly to --dry-run; pass
# --apply explicitly after reviewing the dry-run plan.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec "$HERE/nullarc-ctl" setup "$@"
"""

# Candidate groups: at least one path in each group must exist in the stage.
REQUIRED_ONE_OF: tuple[tuple[str, ...], ...] = (
    (
        "extras/firebat-u6c/SSDT-DYTC-50W.aml",
        "EFI/OC/ACPI/SSDT-DYTC-50W.aml",
        "hardware/acpi/SSDT-DYTC-50W.aml",
    ),
    (
        "tools/recovery-rescue.sh",
        "tools/recovery/recovery-rescue.sh",
    ),
)

CODESIGN_TARGETS_BUNDLES: tuple[str, ...] = (
    "EFI/OC/Kexts/PhxBringup.kext",
    "EFI/OC/Kexts/NMTrust.kext",
    "EFI/OC/Kexts/SMCPhxSensor.kext",
    "Library/Extensions/PhxAccel.kext",
    "Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle",
    "PhxGPU/NVMTLDriver.bundle",
)

EXPECTED_BUNDLE_IDS: dict[str, str] = {
    "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist": "org.drip.PhxBringup",
    "EFI/OC/Kexts/NMTrust.kext/Contents/Info.plist": "com.nullarc.NMTrust",
    "EFI/OC/Kexts/SMCPhxSensor.kext/Contents/Info.plist": "com.nullarc.SMCPhxSensor",
    "Library/Extensions/PhxAccel.kext/Contents/Info.plist": "com.luuumi.PhxAccel",
    "Library/Extensions/NMTrustList.kext/Contents/Info.plist": "com.nullarc.NMTrustList",
    "Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/Info.plist": "org.nullarc.PhxVcnVideoDecoder",
    "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist": "com.nullmoth.NVMTLDriver",
}

VIDEO_PLUGIN_INFO_PLIST = (
    "Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/Info.plist"
)
VIDEO_PLUGIN_BINARY = (
    "Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder"
)
PHXVCNVT_DYLIB_REL = "PhxGPU/nvmtl/libphxvcnvt.dylib"
AIR_NIR_DYLIB_REL = "PhxGPU/nvmtl/libnullarc_air_nir.dylib"
KEXT_BUILD_HEADER_REL = "src/phxbringup/v2/PhxV2Tables.h"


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
    filetype: int | None = None
    exported_symbols: tuple[str, ...] = ()
    dylibs: tuple[str, ...] = ()
    dylib_id: str | None = None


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
    dry_run: bool = False
    kext_build: int = EXPECTED_KEXT_BUILD
    git_commit: str | None = None
    bundled_cli_files: list[str] = dataclasses.field(default_factory=list)
    verification: dict[str, Any] = dataclasses.field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        return {
            "version": self.version,
            "manifest_schema": MANIFEST_SCHEMA,
            "dry_run": self.dry_run,
            "kext_build": self.kext_build,
            "git_commit": self.git_commit,
            "archive_path": self.archive_path,
            "archive_sha256": self.archive_sha256,
            "manifest_path": self.manifest_path,
            "sha256sums_path": self.sha256sums_path,
            "release_notes_path": self.release_notes_path,
            "file_count": self.file_count,
            "trust_cdhash_count": len(self.trust_cdhashes),
            "trust_cdhashes": self.trust_cdhashes,
            "verified_roundtrip": self.verified_roundtrip,
            "bundled_cli_files": self.bundled_cli_files,
            "verification": self.verification,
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


def _read_lc_string(data: bytes, cmd_off: int, cmdsize: int, str_offset: int) -> str | None:
    """Read an lc_str: offset is relative to the load command start."""
    if str_offset <= 0 or str_offset >= cmdsize:
        return None
    start = cmd_off + str_offset
    limit = min(cmd_off + cmdsize, len(data))
    if start >= limit:
        return None
    end = data.find(b"\x00", start, limit)
    if end == -1:
        end = limit
    try:
        return data[start:end].decode("utf-8", errors="replace")
    except UnicodeDecodeError:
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

    filetype = struct.unpack_from(endian + "I", data, 12)[0]
    ncmds = struct.unpack_from(endian + "I", data, 16)[0]
    off = 32 if is64 else 28
    uuid_str: str | None = None
    signed = False
    cdhash20: str | None = None
    cdhash_full: str | None = None
    hash_type_name: str | None = None
    exported_symbols: list[str] = []
    dylibs: list[str] = []
    dylib_id: str | None = None

    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack_from(endian + "II", data, off)
        if cmdsize < 8 or off + cmdsize > len(data):
            break
        if cmd == LC_UUID and cmdsize >= 24:
            hx = data[off + 8 : off + 24].hex().upper()
            uuid_str = f"{hx[0:8]}-{hx[8:12]}-{hx[12:16]}-{hx[16:20]}-{hx[20:32]}"
        elif cmd == LC_CODE_SIGNATURE and cmdsize >= 16:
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
        elif cmd == LC_SYMTAB and cmdsize >= 24:
            symoff, nsyms, stroff, strsize = struct.unpack_from(
                endian + "IIII", data, off + 8
            )
            entry_size = 16 if is64 else 12
            if (
                symoff + nsyms * entry_size <= len(data)
                and stroff + strsize <= len(data)
            ):
                symtab = data[symoff : symoff + nsyms * entry_size]
                strtab = data[stroff : stroff + strsize]
                for i in range(nsyms):
                    base = i * entry_size
                    n_strx = struct.unpack_from(endian + "I", symtab, base)[0]
                    n_type = symtab[base + 4]
                    # nm -gU: external defined symbols (skip stabs and undefined)
                    if (n_type & 0x01) == 0 or (n_type & 0xE0) != 0:
                        continue
                    if (n_type & 0x0E) == 0:
                        continue
                    if n_strx == 0 or n_strx >= len(strtab):
                        continue
                    end = strtab.find(b"\x00", n_strx)
                    if end == -1:
                        end = len(strtab)
                    name = strtab[n_strx:end].decode("utf-8", errors="replace")
                    if name:
                        exported_symbols.append(name)
        elif cmd in DYLIB_LOAD_COMMANDS and cmdsize >= 24:
            name_off = struct.unpack_from(endian + "I", data, off + 8)[0]
            s = _read_lc_string(data, off, cmdsize, name_off)
            if s:
                dylibs.append(s)
        elif cmd == LC_ID_DYLIB and cmdsize >= 24:
            name_off = struct.unpack_from(endian + "I", data, off + 8)[0]
            s = _read_lc_string(data, off, cmdsize, name_off)
            if s:
                dylib_id = s
        off += cmdsize

    return MachOInfo(
        is_macho=True,
        uuid=uuid_str,
        signed=signed,
        cdhash20=cdhash20,
        cdhash_full=cdhash_full,
        hash_type=hash_type_name,
        filetype=filetype,
        exported_symbols=tuple(sorted(set(exported_symbols))),
        dylibs=tuple(sorted(set(dylibs))),
        dylib_id=dylib_id,
    )


def parse_macho_info(path: str | os.PathLike[str]) -> MachOInfo:
    """Parse Mach-O header (or x86_64 slice of universal binary) for UUID, CDHash,
    exported symbols, and linked dylibs."""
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


def build_synthetic_macho(
    seed: bytes,
    *,
    uuid_bytes: bytes | None = None,
    include_signature: bool = True,
    hash_type: int = 2,
    exported_symbols: Sequence[str] = (),
    dylibs: Sequence[str] = (),
    dylib_id: str | None = None,
    filetype: int = 6,
) -> tuple[bytes, str | None, str | None]:
    """Build a deterministic 64-bit little-endian Mach-O fixture (offline tests/CI).

    Emits LC_UUID, optional LC_ID_DYLIB, LC_LOAD_DYLIB entries, LC_SYMTAB
    (external defined nlist_64 symbols), and an embedded LC_CODE_SIGNATURE
    SuperBlob whose CodeDirectory hash derives from ``seed``. Returns
    ``(binary_bytes, uuid_str, cdhash20_hex)``.
    """
    if uuid_bytes is None:
        uuid_bytes = hashlib.sha256(b"uuid:" + seed).digest()[:16]
    hx = uuid_bytes.hex().upper()
    uuid_str = f"{hx[0:8]}-{hx[8:12]}-{hx[12:16]}-{hx[16:20]}-{hx[20:32]}"

    payload = b"NULLARC_SYNTHETIC_MACH_O_PAYLOAD:" + seed

    # Symbol string table (starts with NUL) and nlist_64 entries
    strtab_parts: list[bytes] = [b"\x00"]
    sym_entries: list[tuple[int, str]] = []
    str_off = 1
    for name in exported_symbols:
        sym_entries.append((str_off, name))
        raw_name = name.encode("utf-8") + b"\x00"
        strtab_parts.append(raw_name)
        str_off += len(raw_name)
    strtab = b"".join(strtab_parts)
    nsyms = len(sym_entries)
    symtab = b"".join(
        struct.pack("<IBBHQ", strx, 0x0F, 1, 0, 0x1000 + idx * 16)
        for idx, (strx, _name) in enumerate(sym_entries)
    )

    def _dylib_cmd(cmd: int, path: str) -> bytes:
        raw = path.encode("utf-8") + b"\x00"
        cmdsize = (24 + len(raw) + 7) & ~7
        pad = cmdsize - 24 - len(raw)
        return struct.pack("<IIIIII", cmd, cmdsize, 24, 0, 0, 0) + raw + (b"\x00" * pad)

    dylib_cmds: list[bytes] = []
    if dylib_id:
        dylib_cmds.append(_dylib_cmd(LC_ID_DYLIB, dylib_id))
    for dep in dylibs:
        dylib_cmds.append(_dylib_cmd(LC_LOAD_DYLIB, dep))

    lc_uuid = struct.pack("<II", LC_UUID, 24) + uuid_bytes
    lc_symtab_size = 24
    lc_sig_size = 16 if include_signature else 0
    ncmds = 1 + len(dylib_cmds) + 1 + (1 if include_signature else 0)
    sizeofcmds = 24 + sum(len(c) for c in dylib_cmds) + lc_symtab_size + lc_sig_size

    header_size = 32
    symoff = header_size + sizeofcmds + len(payload)
    sym_pad = (-symoff) % 8
    symoff += sym_pad
    stroff = symoff + len(symtab)
    sigoff = stroff + len(strtab)
    sig_pad = (-sigoff) % 8
    sigoff += sig_pad

    sig_blob = b""
    expected_cdhash20: str | None = None
    if include_signature:
        cd_body = bytearray(64)
        struct.pack_into(">II", cd_body, 0, CSMAGIC_CODEDIRECTORY, len(cd_body))
        struct.pack_into(">I", cd_body, 8, 0x20400)
        cd_body[36] = 32 if hash_type == 2 else 20
        cd_body[37] = hash_type
        seed_hash = hashlib.sha256(b"cd:" + seed).digest()
        cd_body[40:64] = seed_hash[:24]
        cd_bytes = bytes(cd_body)
        if hash_type == 1:
            expected_cdhash20 = hashlib.sha1(cd_bytes).digest()[:20].hex()
        else:
            expected_cdhash20 = hashlib.sha256(cd_bytes).digest()[:20].hex()
        cd_offset = 20
        sb_len = cd_offset + len(cd_bytes)
        sig_blob = (
            struct.pack(">III", CSMAGIC_EMBEDDED_SIGNATURE, sb_len, 1)
            + struct.pack(">II", CSSLOT_CODEDIRECTORY, cd_offset)
            + cd_bytes
        )

    lc_symtab = struct.pack("<IIIIII", LC_SYMTAB, 24, symoff, nsyms, stroff, len(strtab))
    lc_sig = (
        struct.pack("<IIII", LC_CODE_SIGNATURE, 16, sigoff, len(sig_blob))
        if include_signature
        else b""
    )
    cmds_bytes = lc_uuid + b"".join(dylib_cmds) + lc_symtab + lc_sig
    if len(cmds_bytes) != sizeofcmds:
        raise ReleaseError(
            f"internal synthetic Mach-O layout error: cmds={len(cmds_bytes)} expected={sizeofcmds}"
        )

    header = struct.pack(
        "<IIIIIIII",
        0xFEEDFACF,  # MH_MAGIC_64
        0x01000007,  # CPU_TYPE_X86_64
        3,  # CPU_SUBTYPE_X86_64_ALL
        filetype,
        ncmds,
        sizeofcmds,
        0,
        0,
    )
    out = bytearray(header + cmds_bytes + payload)
    out.extend(b"\x00" * sym_pad)
    out.extend(symtab)
    out.extend(strtab)
    out.extend(b"\x00" * (sigoff - len(out)))
    out.extend(sig_blob)
    return bytes(out), uuid_str, expected_cdhash20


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


def synthetic_codesign_verifier() -> CodesignVerifier:
    """Offline verifier for synthetic fixtures (no external codesign call)."""
    return lambda _path: (True, "synthetic fixture (offline)")


# ---------------------------------------------------------------------------
# Source invariants (offline, read-only)
# ---------------------------------------------------------------------------
def _read_repo_text(repo_root: pathlib.Path, rel: str) -> str:
    path = repo_root / rel
    if not path.is_file():
        raise ReleaseError(
            f"source invariant check failed: missing source file {rel} under repo root"
        )
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ReleaseError(
            f"source invariant check failed: cannot read {rel}: {exc}"
        ) from exc


def verify_source_invariants(
    repo_root: str | os.PathLike[str] | None = None,
    *,
    profile: str = RELEASE_PROFILE_V080,
) -> dict[str, Any]:
    """Verify the non-negotiable source invariants before packaging.

    ``profile`` selects the release gate set: ``v0.8.0`` preserves the original
    Wave 6 Final checks, while ``v0.9.0`` additionally enforces the Wave 7 source
    opt-in gates (hot-path, zero-copy, shadow diff, Phase 15, native bus).
    """
    if profile not in RELEASE_PROFILES:
        raise ReleaseError(f"unknown release profile {profile!r}; expected one of {RELEASE_PROFILES}")
    root = pathlib.Path(repo_root).resolve() if repo_root else DEFAULT_REPO_ROOT

    tables = _read_repo_text(root, KEXT_BUILD_HEADER_REL)
    match = re.search(r"\bkKextBuild\s*=\s*(\d+)\s*;", tables)
    if not match:
        raise ReleaseError(
            f"source invariant check failed: kKextBuild declaration not found in {KEXT_BUILD_HEADER_REL}"
        )
    kext_build = int(match.group(1))
    if kext_build != EXPECTED_KEXT_BUILD:
        raise ReleaseError(
            f"source invariant check failed: kKextBuild={kext_build} (must remain {EXPECTED_KEXT_BUILD})"
        )

    smc = _read_repo_text(root, "src/smcphx/SMCPhxSensor.cpp")
    missing_smc_keys: list[str] = []
    for key in EXPECTED_SMC_KEYS:
        pattern = (
            r"SMC_MAKE_IDENTIFIER\(\s*"
            + r"\s*,\s*".join("'" + ch + "'" for ch in key)
            + r"\s*\)"
        )
        if not re.search(pattern, smc):
            missing_smc_keys.append(key)
    if missing_smc_keys:
        raise ReleaseError(
            "source invariant check failed: SMCPhxSensor.cpp missing SMC key(s): "
            + ", ".join(missing_smc_keys)
        )

    smc_fan_keys: list[str] = []
    if profile_includes_v0120_smc_contract(profile):
        missing_fan_keys: list[str] = []
        for key in EXPECTED_SMC_FAN_KEYS:
            pattern = (
                r"SMC_MAKE_IDENTIFIER\(\s*"
                + r"\s*,\s*".join("'" + ch + "'" for ch in key)
                + r"\s*\)"
            )
            if not re.search(pattern, smc):
                missing_fan_keys.append(key)
        if missing_fan_keys:
            raise ReleaseError(
                "source invariant check failed: SMCPhxSensor.cpp missing SMC fan key(s): "
                + ", ".join(missing_fan_keys)
            )
        smc_fan_keys = list(EXPECTED_SMC_FAN_KEYS)
        if "1.2.1" not in _read_repo_text(root, "src/smcphx/Info.plist"):
            raise ReleaseError(
                "source invariant check failed: src/smcphx/Info.plist must declare "
                "SMCPhxSensor 1.2.1 for the v0.12.0+ profile"
            )

    fb = _read_repo_text(root, "src/phxaccel/accel/phxfb.cpp")
    if "phxfb_bl_gamma" not in fb:
        raise ReleaseError(
            "source invariant check failed: PhxAccel phxfb.cpp missing debug.phxfb_bl_gamma sysctl"
        )

    abi = _read_repo_text(root, "src/nmplugin/nvmtl_air_nir_abi.h")
    if not re.search(r"#define\s+NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION\s+2u\b", abi):
        raise ReleaseError(
            "source invariant check failed: NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION must be 2u"
        )
    indexed_symbols: list[str] = []
    for symbol in EXPECTED_AIR_NIR_SYMBOLS:
        cname = symbol[1:] if symbol.startswith("_") else symbol
        if not re.search(r"\b" + re.escape(cname) + r"\s*\(", abi):
            raise ReleaseError(
                f"source invariant check failed: nvmtl_air_nir_abi.h missing declaration for {cname}"
            )
        indexed_symbols.append(symbol)

    loader = _read_repo_text(root, "src/nmplugin/nvmtl_air_nir_loader.h")
    if "NVMTL_AIR_COMPILER_TEX" not in loader:
        raise ReleaseError(
            "source invariant check failed: nvmtl_air_nir_loader.h missing NVMTL_AIR_COMPILER_TEX gate"
        )

    # Wave 6 Final (PR #124-#129) source invariants:
    # - PR #128: tessellation factor sanitization & patch-draw bounds headers
    # - PR #127: Native Render G1 opt-in runtime gate
    # - PR #129: Native Render G2 3D opt-in runtime gate (independent from G1)
    tess_synth_path = root / "src/nmplugin/nvmtl_tess_synth.h"
    tess_draw_path = root / "src/nmplugin/nvmtl_tess_draw.h"
    tess_hardened = False
    if tess_synth_path.is_file() or tess_draw_path.is_file():
        if not tess_synth_path.is_file() or not tess_draw_path.is_file():
            raise ReleaseError(
                "source invariant check failed: nvmtl_tess_synth.h and nvmtl_tess_draw.h must both be present"
            )
        tess_draw = _read_repo_text(root, "src/nmplugin/nvmtl_tess_draw.h")
        if "nvmtl_tess_draw_bounds_check" not in tess_draw or "nvmtl_tess_direct_draw_ok" not in tess_draw:
            raise ReleaseError(
                "source invariant check failed: nvmtl_tess_draw.h missing patch-draw bounds/direct validators"
            )
        tess_hardened = True

    g1_rt_path = root / "src/nmplugin/nvmtl_native_render_g1_runtime.h"
    g1_optin_wired = False
    if g1_rt_path.is_file():
        g1_rt = _read_repo_text(root, "src/nmplugin/nvmtl_native_render_g1_runtime.h")
        for token in ("NVMTL_RENDER_BACKEND", "NVMTL_RENDER_ALLOW_PROC", "NVMTL_NO_NATIVE_RENDER"):
            if token not in g1_rt:
                raise ReleaseError(
                    f"source invariant check failed: nvmtl_native_render_g1_runtime.h missing {token}"
                )
        g1_optin_wired = True

    g2_rt_path = root / "src/nmplugin/nvmtl_native_render_g2_runtime.h"
    g2_optin_wired = False
    if g2_rt_path.is_file():
        g2_rt = _read_repo_text(root, "src/nmplugin/nvmtl_native_render_g2_runtime.h")
        for token in ("NVMTL_RENDER_G2", "NVMTL_RENDER_G2_ENABLE"):
            if token not in g2_rt:
                raise ReleaseError(
                    f"source invariant check failed: nvmtl_native_render_g2_runtime.h missing {token}"
                )
        g2_optin_wired = True

    wave7_gates: dict[str, bool] = {}
    wave7_missing: list[str] = []
    wave7_enforced = profile_includes_wave7_gates(profile)
    for rel, token in WAVE7_SOURCE_GATES:
        p = root / rel
        if not p.is_file():
            wave7_gates[token] = False
            if wave7_enforced:
                wave7_missing.append(f"{rel} missing (expected {token})")
            continue
        ok = token in p.read_text(encoding="utf-8")
        wave7_gates[token] = ok
        if wave7_enforced and not ok:
            wave7_missing.append(f"{rel} missing {token}")
    if wave7_missing:
        raise ReleaseError(
            f"source invariant check failed ({profile} Wave 7 gates): " + "; ".join(wave7_missing)
        )

    v0130_gates: dict[str, bool] = {}
    if profile == RELEASE_PROFILE_V0130:
        v0130_missing: list[str] = []
        for rel, token in V0130_SOURCE_GATES:
            p = root / rel
            if not p.is_file():
                v0130_gates[token] = False
                v0130_missing.append(f"{rel} missing (expected {token})")
                continue
            ok = token in p.read_text(encoding="utf-8")
            v0130_gates[token] = ok
            if not ok:
                v0130_missing.append(f"{rel} missing {token}")
        if v0130_missing:
            raise ReleaseError(
                f"source invariant check failed ({profile} Wave 15-18A gates): "
                + "; ".join(v0130_missing)
            )

    return {
        "kkext_build": kext_build,
        "release_profile": profile,
        "smc_keys": list(EXPECTED_SMC_KEYS),
        "smc_key_count": len(EXPECTED_SMC_KEYS),
        "smc_fan_keys": smc_fan_keys,
        "smc_fan_key_count": len(smc_fan_keys),
        "smc_total_key_count": len(EXPECTED_SMC_KEYS) + len(smc_fan_keys),
        "phxfb_bl_gamma": True,
        "air_nir_graphics_abi": 2,
        "air_nir_exports_declared": indexed_symbols,
        "air_nir_texture_env": "NVMTL_AIR_COMPILER_TEX",
        "air_nir_phase15_env": wave7_gates.get("NVMTL_AIR_COMPILER_PHASE15", False),
        "tessellation_hardened": tess_hardened,
        "native_render_g1_optin": g1_optin_wired,
        "native_render_g2_optin": g2_optin_wired,
        "wave7_gates": wave7_gates,
        "v0130_gates": v0130_gates,
        "v0130_gates_checked": profile == RELEASE_PROFILE_V0130,
    }


def release_profile_for_version(version: str) -> str:
    """Map a semantic release tag to its gate profile (v0.13.0+ adds Waves 15-18A gates)."""
    validate_version(version)
    match = re.match(r"^v(\d+)\.(\d+)\.", version)
    if not match:
        raise ReleaseError(f"invalid release version {version!r}")
    major, minor = int(match.group(1)), int(match.group(2))
    if (major, minor) >= (0, 13):
        return RELEASE_PROFILE_V0130
    if (major, minor) >= (0, 12):
        return RELEASE_PROFILE_V0120
    if (major, minor) >= (0, 9):
        return RELEASE_PROFILE_V090
    return RELEASE_PROFILE_V080


def verify_wave7_doc_inventory(
    repo_root: str | os.PathLike[str] | None = None,
    *,
    profile: str = RELEASE_PROFILE_V080,
) -> dict[str, Any]:
    """Validate the Wave 7 runbook/release-notes/roadmap inventory for v0.9.0."""
    if profile not in RELEASE_PROFILES:
        raise ReleaseError(f"unknown release profile {profile!r}")
    root = pathlib.Path(repo_root).resolve() if repo_root else DEFAULT_REPO_ROOT
    if not profile_includes_wave7_gates(profile):
        return {"profile": profile, "checked": False, "docs": {}}

    docs_info: dict[str, Any] = {}
    problems: list[str] = []
    for rel, tokens in WAVE7_DOC_TOKENS.items():
        p = root / rel
        if not p.is_file():
            problems.append(f"missing {rel}")
            continue
        text = p.read_text(encoding="utf-8")
        missing = [t for t in tokens if t not in text]
        if missing:
            problems.append(f"{rel} missing token(s): {', '.join(missing)}")
        docs_info[rel] = {
            "sha256": hashlib.sha256(text.encode("utf-8")).hexdigest(),
            "tokens_verified": len(tokens) - len(missing),
            "tokens_expected": len(tokens),
        }

    roadmap = root / WAVE7_ROADMAP_REL
    if not roadmap.is_file():
        problems.append(f"missing {WAVE7_ROADMAP_REL}")
    else:
        roadmap_text = roadmap.read_text(encoding="utf-8")
        for token in ("Wave 7C", "P13-E"):
            if token not in roadmap_text:
                problems.append(f"{WAVE7_ROADMAP_REL} missing token: {token}")
        docs_info[WAVE7_ROADMAP_REL] = {
            "sha256": hashlib.sha256(roadmap_text.encode("utf-8")).hexdigest(),
            "tokens_verified": 2,
            "tokens_expected": 2,
        }

    if profile == RELEASE_PROFILE_V0130:
        p = root / V0130_RELEASE_NOTES_REL
        if not p.is_file():
            problems.append(f"missing {V0130_RELEASE_NOTES_REL}")
        else:
            text = p.read_text(encoding="utf-8")
            missing = [t for t in V0130_RELEASE_NOTES_TOKENS if t not in text]
            if missing:
                problems.append(
                    f"{V0130_RELEASE_NOTES_REL} missing token(s): {', '.join(missing)}"
                )
            docs_info[V0130_RELEASE_NOTES_REL] = {
                "sha256": hashlib.sha256(text.encode("utf-8")).hexdigest(),
                "tokens_verified": len(V0130_RELEASE_NOTES_TOKENS) - len(missing),
                "tokens_expected": len(V0130_RELEASE_NOTES_TOKENS),
            }

    if problems:
        raise ReleaseError(
            f"Wave 7 documentation inventory gate FAILED ({profile} profile):\n  - "
            + "\n  - ".join(problems)
        )
    return {"profile": profile, "checked": True, "docs": docs_info}


# ---------------------------------------------------------------------------
# Stage directory validation, PCI match, kext & ABI contracts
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
    required_paths = (
        *REQUIRED_KEXTS,
        *CORE_TRUST_IMAGES,
        *REQUIRED_TRUST_IMAGES,
        *REQUIRED_SUPPORT_FILES,
    )
    for rel in required_paths:
        if not (stage_dir / rel).is_file():
            missing.append(rel)
    for candidates in REQUIRED_ONE_OF:
        if not any((stage_dir / rel).is_file() for rel in candidates):
            missing.append("one of: " + " | ".join(candidates))
    if missing:
        raise ReleaseError(
            "stage directory is missing required release artifact(s):\n  - "
            + "\n  - ".join(missing)
        )
    return [*CORE_TRUST_IMAGES, *REQUIRED_TRUST_IMAGES]


def _load_plist(path: str | os.PathLike[str], label: str) -> dict[str, Any]:
    try:
        with open(path, "rb") as fh:
            data = plistlib.load(fh)
    except Exception as exc:
        raise ReleaseError(f"failed to parse {label} Info.plist: {exc}") from exc
    if not isinstance(data, dict):
        raise ReleaseError(f"{label} Info.plist root is not a dictionary")
    return data


def _pci_matches_from_plist(
    path: str | os.PathLike[str], label: str
) -> dict[str, tuple[str, ...]]:
    data = _load_plist(path, label)
    personalities = data.get("IOKitPersonalities")
    if not isinstance(personalities, dict):
        raise ReleaseError(f"PCI plist {label} missing IOKitPersonalities")
    out: dict[str, tuple[str, ...]] = {}
    for name, personality in personalities.items():
        if not isinstance(personality, dict):
            raise ReleaseError(f"PCI plist {label} personality {name!r} is not a dictionary")
        if personality.get("IOProviderClass") != "IOPCIDevice":
            continue
        raw = personality.get("IOPCIMatch") or personality.get("IOPCIPrimaryMatch", "")
        if not isinstance(raw, str):
            raise ReleaseError(
                f"PCI plist {label} personality {name!r} has non-string IOPCIMatch"
            )
        out[str(name)] = tuple(sorted(raw.lower().split()))
    return out


def verify_pci_matches(
    stage_dir: pathlib.Path,
    repo_root: str | os.PathLike[str] | None = None,
) -> dict[str, Any]:
    """Verify staged PhxBringup/PhxAccel PCI match tables against source plists."""
    root = pathlib.Path(repo_root).resolve() if repo_root else DEFAULT_REPO_ROOT
    expected_tokens = tuple(sorted(EXPECTED_PCI_MATCH_TOKENS))
    result: dict[str, Any] = {}
    pairs = (
        ("phxbringup", "src/phxbringup/Info.plist", "EFI/OC/Kexts/PhxBringup.kext"),
        ("phxaccel", "src/phxaccel/Info.plist", "Library/Extensions/PhxAccel.kext"),
    )
    for component, src_rel, dest_rel in pairs:
        src_path = root / src_rel
        if not src_path.is_file():
            raise ReleaseError(f"source PCI match check failed: missing {src_rel}")
        expected = _pci_matches_from_plist(src_path, src_rel)
        if not expected or any(not matches for matches in expected.values()):
            raise ReleaseError(f"source PCI match table missing/empty for {src_rel}")
        for name, tokens in expected.items():
            if tokens != expected_tokens:
                raise ReleaseError(
                    f"source PCI match mismatch in {src_rel} ({name}): "
                    f"got {list(tokens)}, expected {list(expected_tokens)}"
                )
        dest_path = stage_dir / dest_rel / "Contents/Info.plist"
        actual = _pci_matches_from_plist(dest_path, f"{dest_rel}/Contents/Info.plist")
        if actual != expected:
            raise ReleaseError(
                f"{dest_rel}: PCI matches differ from source; rebuild the kext before packaging"
            )
        result[component] = {
            "personalities": {k: list(v) for k, v in sorted(actual.items())}
        }

    v2_rel = "src/phxbringup/v2/Info.plist"
    v2_path = root / v2_rel
    if v2_path.is_file():
        v2_matches = _pci_matches_from_plist(v2_path, v2_rel)
        if v2_matches != _pci_matches_from_plist(
            root / "src/phxbringup/Info.plist", "src/phxbringup/Info.plist"
        ):
            raise ReleaseError(
                "source PCI match mismatch: src/phxbringup/v2/Info.plist differs from src/phxbringup/Info.plist"
            )
    return result


def verify_kext_contracts(stage_dir: pathlib.Path) -> dict[str, Any]:
    """Validate required kext/bundle identifiers and SMCPhxSensor dependencies."""
    bundle_ids: dict[str, str] = {}
    for rel, expected_id in EXPECTED_BUNDLE_IDS.items():
        plist = _load_plist(stage_dir / rel, rel)
        actual_id = plist.get("CFBundleIdentifier")
        if actual_id != expected_id:
            raise ReleaseError(
                f"{rel}: unexpected CFBundleIdentifier {actual_id!r} (expected {expected_id!r})"
            )
        bundle_ids[rel] = actual_id

    smc_plist = _load_plist(
        stage_dir / "EFI/OC/Kexts/SMCPhxSensor.kext/Contents/Info.plist",
        "SMCPhxSensor.kext",
    )
    libraries = smc_plist.get("OSBundleLibraries")
    if not isinstance(libraries, dict):
        raise ReleaseError("SMCPhxSensor.kext Info.plist missing OSBundleLibraries")
    missing_libs = [lib for lib in EXPECTED_SMC_LIBRARIES if lib not in libraries]
    if missing_libs:
        raise ReleaseError(
            "SMCPhxSensor.kext missing required OSBundleLibraries: "
            + ", ".join(missing_libs)
        )

    nmtrustlist_plist = _load_plist(
        stage_dir / "Library/Extensions/NMTrustList.kext/Contents/Info.plist",
        "NMTrustList.kext",
    )
    personalities = nmtrustlist_plist.get("IOKitPersonalities")
    if not isinstance(personalities, dict) or not isinstance(
        personalities.get("NMTrustList"), dict
    ):
        raise ReleaseError(
            "NMTrustList.kext Info.plist missing IOKitPersonalities.NMTrustList dictionary"
        )

    return {
        "bundle_ids": bundle_ids,
        "smc_libraries": list(EXPECTED_SMC_LIBRARIES),
    }


def verify_video_bundle(
    stage_dir: pathlib.Path,
    *,
    strict_default_codecs: bool = False,
) -> dict[str, Any]:
    """Validate PhxVcnVideoDecoder.bundle plist: clear decoder codecs, hardware encoders, no DRM.

    The default bundle declares 5 clear video decoders and 2 hardware video encoders
    (H.264 avc1, HEVC hvc1). When ``strict_default_codecs`` is true (v0.9.0 profile), the
    default bundle must declare exactly the 5 clear default decoder codecs; experimental
    ``vp09`` is rejected from the default bundle (it remains opt-in only).
    """
    plist = _load_plist(stage_dir / VIDEO_PLUGIN_INFO_PLIST, "PhxVcnVideoDecoder.bundle")
    if plist.get("CFBundleIdentifier") != "org.nullarc.PhxVcnVideoDecoder":
        raise ReleaseError(
            "PhxVcnVideoDecoder.bundle: unexpected CFBundleIdentifier "
            f"{plist.get('CFBundleIdentifier')!r}"
        )
    if plist.get("CFBundleExecutable") != "PhxVcnVideoDecoder":
        raise ReleaseError(
            "PhxVcnVideoDecoder.bundle: CFBundleExecutable must be 'PhxVcnVideoDecoder'"
        )
    if plist.get("CFBundlePackageType") != "BNDL":
        raise ReleaseError("PhxVcnVideoDecoder.bundle: CFBundlePackageType must be 'BNDL'")
    implementations = plist.get("CMClassImplementations")
    if not isinstance(implementations, list) or not implementations:
        raise ReleaseError(
            "PhxVcnVideoDecoder.bundle: CMClassImplementations missing or empty"
        )

    codecs: list[str] = []
    encoder_codecs: list[str] = []
    seen: set[str] = set()
    seen_encoders: set[str] = set()
    for idx, impl in enumerate(implementations):
        if not isinstance(impl, dict):
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}] is not a dictionary"
            )
        class_id = impl.get("CMClassID")
        if class_id == "com.apple.videotoolbox.videodecoder":
            expected_factory = "PhxVcnVideoDecoder_CreateInstance"
        elif class_id == "com.apple.videotoolbox.videoencoder":
            expected_factory = "PhxVcnVideoEncoder_CreateInstance"
        else:
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}].CMClassID "
                "must be com.apple.videotoolbox.videodecoder or "
                "com.apple.videotoolbox.videoencoder"
            )
        if impl.get("CMFactoryFunction") != expected_factory:
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}].CMFactoryFunction "
                f"must be {expected_factory}"
            )
        matching = impl.get("CMMatchingInfo")
        if not isinstance(matching, dict):
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}] missing CMMatchingInfo"
            )
        codec = matching.get("VTCodecType")
        if not isinstance(codec, str) or not codec:
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: CMClassImplementations[{idx}].CMMatchingInfo.VTCodecType "
                "missing or not a string"
            )
        codec_l = codec.lower()
        if codec_l in FORBIDDEN_DRM_FOURCCS:
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: forbidden DRM/FairPlay fourcc declared: {codec!r}"
            )
        if matching.get("VTIsHardwareAccelerated") is not True:
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: codec {codec!r} must set VTIsHardwareAccelerated=true"
            )
        rating = matching.get("VTRating")
        if not isinstance(rating, int) or isinstance(rating, bool):
            raise ReleaseError(
                f"PhxVcnVideoDecoder.bundle: codec {codec!r} must set integer VTRating"
            )
        if class_id == "com.apple.videotoolbox.videodecoder":
            if codec_l in seen:
                raise ReleaseError(
                    f"PhxVcnVideoDecoder.bundle: duplicate codec declaration: {codec!r}"
                )
            seen.add(codec_l)
            codecs.append(codec_l)
        else:
            if codec_l in seen_encoders:
                raise ReleaseError(
                    f"PhxVcnVideoDecoder.bundle: duplicate encoder codec declaration: {codec!r}"
                )
            seen_encoders.add(codec_l)
            encoder_codecs.append(codec_l)

    missing = [c for c in EXPECTED_DEFAULT_CODECS if c not in seen]
    if missing:
        raise ReleaseError(
            "PhxVcnVideoDecoder.bundle: missing default codec(s): " + ", ".join(missing)
        )
    allowed = set(EXPECTED_DEFAULT_CODECS) | ALLOWED_EXTRA_CODECS
    unexpected = sorted(seen - allowed)
    if unexpected:
        raise ReleaseError(
            "PhxVcnVideoDecoder.bundle: unexpected codec(s): " + ", ".join(unexpected)
        )
    missing_enc = [c for c in EXPECTED_DEFAULT_ENCODER_CODECS if c not in seen_encoders]
    if missing_enc:
        raise ReleaseError(
            "PhxVcnVideoDecoder.bundle: missing hardware encoder codec(s): "
            + ", ".join(missing_enc)
        )
    unexpected_enc = sorted(seen_encoders - set(EXPECTED_DEFAULT_ENCODER_CODECS))
    if unexpected_enc:
        raise ReleaseError(
            "PhxVcnVideoDecoder.bundle: unexpected encoder codec(s): "
            + ", ".join(unexpected_enc)
        )
    if strict_default_codecs:
        extra_default = sorted(seen - set(EXPECTED_DEFAULT_CODECS))
        if extra_default:
            raise ReleaseError(
                "PhxVcnVideoDecoder.bundle: default 5-codec set violated (v0.9.0); "
                "experimental codec(s) must not ship in the default bundle: "
                + ", ".join(extra_default)
            )
    return {"codecs": codecs, "encoder_codecs": encoder_codecs}


def verify_air_nir_dylib_abi(records_by_rel: dict[str, FileRecord]) -> dict[str, Any]:
    """Enforce libnullarc_air_nir.dylib exact 6-symbol / 3-syslib ABI gate."""
    rec = records_by_rel.get(AIR_NIR_DYLIB_REL)
    if rec is None or rec.macho is None or not rec.macho.is_macho:
        raise ReleaseError(f"required Mach-O missing for ABI check: {AIR_NIR_DYLIB_REL}")
    if not rec.macho.signed or not rec.macho.cdhash20:
        raise ReleaseError(f"Mach-O binary lacks valid embedded LC_CODE_SIGNATURE / CDHash: {AIR_NIR_DYLIB_REL}")

    exported = set(rec.macho.exported_symbols)
    expected_symbols = set(EXPECTED_AIR_NIR_SYMBOLS)
    if exported != expected_symbols:
        missing = sorted(expected_symbols - exported)
        extra = sorted(exported - expected_symbols)
        raise ReleaseError(
            f"{AIR_NIR_DYLIB_REL} exported-symbol gate FAILED (expected exact 6 symbols): "
            f"missing={missing} extra={extra}"
        )

    dylibs = list(rec.macho.dylibs)
    expected_basenames = sorted(pathlib.PurePosixPath(p).name for p in EXPECTED_AIR_NIR_SYSLIBS)
    actual_basenames = sorted(pathlib.PurePosixPath(p).name for p in dylibs)
    non_system = [p for p in dylibs if not p.startswith("/usr/lib/")]
    if len(dylibs) != len(EXPECTED_AIR_NIR_SYSLIBS) or actual_basenames != expected_basenames or non_system:
        raise ReleaseError(
            f"{AIR_NIR_DYLIB_REL} linked-dylib gate FAILED (expected exactly 3 /usr/lib system libs "
            f"{expected_basenames}): got {dylibs}"
        )
    if rec.macho.dylib_id and rec.macho.dylib_id != "@rpath/libnullarc_air_nir.dylib":
        raise ReleaseError(
            f"{AIR_NIR_DYLIB_REL} install name mismatch: {rec.macho.dylib_id!r}"
        )

    return {
        "exported_symbols": sorted(exported),
        "system_libraries": sorted(dylibs),
    }


def verify_translator_dylib_abi(
    records_by_rel: dict[str, FileRecord],
    *,
    required: bool = False,
) -> dict[str, Any]:
    """Validate staged libnvmtl_translate.dylib exact 19-export B-36 ABI when present."""
    rec = records_by_rel.get(TRANSLATOR_DYLIB_REL)
    if rec is None or rec.macho is None or not rec.macho.is_macho:
        if required:
            raise ReleaseError(f"required Mach-O missing for translator ABI check: {TRANSLATOR_DYLIB_REL}")
        return {"staged": False, "validated": False}
    if not rec.macho.signed or not rec.macho.cdhash20:
        raise ReleaseError(
            f"Mach-O binary lacks valid embedded LC_CODE_SIGNATURE / CDHash: {TRANSLATOR_DYLIB_REL}"
        )
    exported = set(rec.macho.exported_symbols)
    expected = set(EXPECTED_TRANSLATOR_EXPORTS)
    if exported != expected:
        missing = sorted(expected - exported)
        extra = sorted(exported - expected)
        raise ReleaseError(
            f"{TRANSLATOR_DYLIB_REL} exported-symbol gate FAILED (expected exact 19 symbols incl. "
            f"_nvmtl_translate_set_vertex_amplification_count): missing={missing} extra={extra}"
        )
    if "_nvmtl_translate_set_vertex_amplification_count" not in exported:
        raise ReleaseError(
            f"{TRANSLATOR_DYLIB_REL} missing required export "
            "_nvmtl_translate_set_vertex_amplification_count"
        )
    if rec.macho.dylib_id and rec.macho.dylib_id != TRANSLATOR_INSTALL_NAME:
        raise ReleaseError(
            f"{TRANSLATOR_DYLIB_REL} install name mismatch: {rec.macho.dylib_id!r} "
            f"(expected {TRANSLATOR_INSTALL_NAME!r})"
        )
    return {
        "staged": True,
        "validated": True,
        "exported_symbols": sorted(exported),
        "export_count": len(exported),
        "install_name": rec.macho.dylib_id,
    }


def verify_phxvcnvt_contract(records_by_rel: dict[str, FileRecord]) -> dict[str, Any]:
    """Validate libphxvcnvt.dylib exact export surface + video plugin binary."""
    rec = records_by_rel.get(PHXVCNVT_DYLIB_REL)
    if rec is None or rec.macho is None or not rec.macho.is_macho:
        raise ReleaseError(f"required Mach-O missing for ABI check: {PHXVCNVT_DYLIB_REL}")
    if not rec.macho.signed or not rec.macho.cdhash20:
        raise ReleaseError(f"Mach-O binary lacks valid embedded LC_CODE_SIGNATURE / CDHash: {PHXVCNVT_DYLIB_REL}")

    exported = set(rec.macho.exported_symbols)
    if exported != set(EXPECTED_VCNVT_EXPORTS):
        missing = sorted(EXPECTED_VCNVT_EXPORTS - exported)
        extra = sorted(exported - EXPECTED_VCNVT_EXPORTS)
        raise ReleaseError(
            f"{PHXVCNVT_DYLIB_REL} exported-symbol gate FAILED "
            f"(expected exact {len(EXPECTED_VCNVT_EXPORTS)} symbols): "
            f"missing={missing} extra={extra}"
        )
    if "_PhxVcnVtCreateInstance" not in exported:
        raise ReleaseError(
            f"{PHXVCNVT_DYLIB_REL} missing required export _PhxVcnVtCreateInstance"
        )
    if "_PhxVcnVtCreateEncoderInstance" not in exported:
        raise ReleaseError(
            f"{PHXVCNVT_DYLIB_REL} missing required export _PhxVcnVtCreateEncoderInstance"
        )

    plugin_rec = records_by_rel.get(VIDEO_PLUGIN_BINARY)
    if plugin_rec is None or plugin_rec.macho is None or not plugin_rec.macho.is_macho:
        raise ReleaseError(f"required Mach-O missing for video plugin check: {VIDEO_PLUGIN_BINARY}")
    if not plugin_rec.macho.signed or not plugin_rec.macho.cdhash20:
        raise ReleaseError(
            f"Mach-O binary lacks valid embedded LC_CODE_SIGNATURE / CDHash: {VIDEO_PLUGIN_BINARY}"
        )
    plugin_exports = set(plugin_rec.macho.exported_symbols)
    if "_PhxVcnVideoDecoder_CreateInstance" not in plugin_exports:
        raise ReleaseError(
            f"{VIDEO_PLUGIN_BINARY} missing required export _PhxVcnVideoDecoder_CreateInstance"
        )
    if "_PhxVcnVideoEncoder_CreateInstance" not in plugin_exports:
        raise ReleaseError(
            f"{VIDEO_PLUGIN_BINARY} missing required export _PhxVcnVideoEncoder_CreateInstance"
        )
    return {
        "exported_symbols": sorted(exported),
        "video_plugin_exports": sorted(plugin_rec.macho.exported_symbols),
    }


def _find_first_existing(stage_dir: pathlib.Path, candidates: Sequence[str]) -> str | None:
    for rel in candidates:
        if (stage_dir / rel).is_file():
            return rel
    return None


def verify_acpi_ssdt(
    stage_dir: pathlib.Path,
    *,
    profile: str = RELEASE_PROFILE_V080,
) -> dict[str, Any]:
    candidates = REQUIRED_ONE_OF[0]
    rel = _find_first_existing(stage_dir, candidates)
    if rel is None:
        raise ReleaseError(
            "stage directory is missing required SSDT-DYTC-50W.aml (candidates: "
            + ", ".join(candidates)
            + ")"
        )
    raw = (stage_dir / rel).read_bytes()
    if len(raw) < 36:
        raise ReleaseError(f"{rel}: ACPI SSDT table too short ({len(raw)} bytes)")
    if raw[:4] != b"SSDT":
        raise ReleaseError(f"{rel}: invalid ACPI signature {raw[:4]!r} (expected b'SSDT')")
    length = struct.unpack_from("<I", raw, 4)[0]
    if length < 36 or length > len(raw):
        raise ReleaseError(
            f"{rel}: invalid ACPI table length {length} (file bytes {len(raw)})"
        )
    checksum = sum(raw[:length]) & 0xFF
    if checksum != 0:
        raise ReleaseError(
            f"{rel}: ACPI checksum mismatch (sum mod 256 = 0x{checksum:02X}, expected 0x00)"
        )
    if profile == RELEASE_PROFILE_V0130 and length != EXPECTED_V0130_SSDT_LENGTH:
        raise ReleaseError(
            f"{rel}: v0.13.0 profile requires the clean pre-ALIB "
            f"{EXPECTED_V0130_SSDT_LENGTH}-byte SSDT-DYTC-50W.aml (got {length} bytes)"
        )
    return {
        "path": rel,
        "length": length,
        "sha256": hashlib.sha256(raw).hexdigest(),
    }


def verify_recovery_and_install(stage_dir: pathlib.Path) -> dict[str, Any]:
    candidates = REQUIRED_ONE_OF[1]
    rel = _find_first_existing(stage_dir, candidates)
    if rel is None:
        raise ReleaseError(
            "stage directory is missing required recovery rescue script (candidates: "
            + ", ".join(candidates)
            + ")"
        )
    script_path = stage_dir / rel
    try:
        text = script_path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ReleaseError(f"{rel}: cannot read recovery script: {exc}") from exc
    for token in ("--safe-mode", "--restore-backup", "--restore-efi"):
        if token not in text:
            raise ReleaseError(f"{rel}: recovery script missing required mode {token}")
    code_lines = "\n".join(
        ln for ln in text.splitlines() if not ln.lstrip().startswith("#")
    )
    for forbidden in ("python3", "python ", "curl ", "wget ", "brew "):
        if forbidden in code_lines:
            raise ReleaseError(
                f"{rel}: recovery script must stay zero-dependency (found {forbidden!r})"
            )

    install_scripts: list[str] = []
    for install_rel in ("install/install.sh", "install/uninstall.sh"):
        p = stage_dir / install_rel
        if not p.is_file() or p.stat().st_size == 0:
            raise ReleaseError(f"install script missing or empty: {install_rel}")
        head = p.read_bytes()[:2]
        if head != b"#!":
            raise ReleaseError(f"install script missing shebang: {install_rel}")
        install_scripts.append(install_rel)
    return {
        "recovery_script": rel,
        "install_scripts": install_scripts,
    }


# ---------------------------------------------------------------------------
# Stage scanning, trust coverage, codesign & exact CDHash parity
# ---------------------------------------------------------------------------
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


def verify_trust_image_coverage(
    records: Sequence[FileRecord],
    trust_images: Sequence[str],
) -> None:
    """Ensure every staged Mach-O under PhxGPU/ is in the trust set (0 extras)."""
    by_rel = {r.rel_path: r for r in records}
    for rel in trust_images:
        rec = by_rel.get(rel)
        if rec is None or rec.macho is None or not rec.macho.is_macho:
            raise ReleaseError(f"trust image is missing or not a Mach-O: {rel}")
    trust_set = set(trust_images)
    unlisted = sorted(
        r.rel_path
        for r in records
        if r.macho is not None
        and r.macho.is_macho
        and r.rel_path.startswith("PhxGPU/")
        and r.rel_path not in trust_set
    )
    if unlisted:
        raise ReleaseError(
            "unlisted Mach-O binary under PhxGPU/ is not covered by the NMTrustList trust set: "
            + ", ".join(unlisted)
        )


def verify_codesign_and_trust_parity(
    stage_dir: pathlib.Path,
    records: list[FileRecord],
    trust_images: Sequence[str],
    verifier: CodesignVerifier,
    *,
    expected_unique_cdhashes: int | None = EXPECTED_TRUST_CDHASH_COUNT,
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

    # 3. Compute exact unique CDHash set for all trust-listed GPU/images binaries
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
    counts: dict[str, int] = {}
    for h in listed_hashes:
        counts[h] = counts.get(h, 0) + 1
    duplicates = sorted(h for h, n in counts.items() if n > 1)
    if duplicates:
        raise ReleaseError(
            "NMTrustList.kext contains duplicate CDHash entries: " + ", ".join(duplicates)
        )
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

    # 5. Exact CDHash count gate (v0.8.0: exactly 9 unique CDHashes)
    if expected_unique_cdhashes is not None and len(expected_set) != expected_unique_cdhashes:
        raise ReleaseError(
            "NMTrustList.kext CDHash count gate FAILED: expected exactly "
            f"{expected_unique_cdhashes} unique CDHash(es) across {len(trust_images)} trust image(s), "
            f"got {len(expected_set)}"
        )
    if len(listed_hashes) != len(expected_set):
        raise ReleaseError(
            f"NMTrustList.kext stored CDHash count mismatch: {len(listed_hashes)} entries vs "
            f"{len(expected_set)} expected unique CDHashes"
        )

    return updated_records, sorted(expected_set)


# ---------------------------------------------------------------------------
# Deterministic manifest, release notes, tarball & round-trip verification
# ---------------------------------------------------------------------------
def render_manifest(
    version: str,
    records: Sequence[FileRecord],
    trust_cdhashes: Sequence[str],
    *,
    kext_build: int = EXPECTED_KEXT_BUILD,
    verification: dict[str, Any] | None = None,
    release_profile: str = RELEASE_PROFILE_V080,
) -> str:
    verification = verification or {}
    trust_image_count = verification.get("trust_image_count")
    lines: list[str] = [
        f"# NullArc Release Manifest — {version}",
        f"# Schema: {MANIFEST_SCHEMA}",
        "# Format: <sha256>  <size>  <rel_path>  [uuid=<UUID>] [cdhash=<CDHASH20>]",
        f"# Files: {len(records)}",
        f"# NMTrustList unique CDHashes: {len(trust_cdhashes)}",
        f"# Kext build: {kext_build}",
    ]
    if release_profile == RELEASE_PROFILE_V090:
        lines.append(f"# Release profile: {release_profile} (Wave 7)")
    elif release_profile == RELEASE_PROFILE_V0120:
        lines.append(f"# Release profile: {release_profile} (Wave 7+ / Waves 10-14E)")
    elif release_profile == RELEASE_PROFILE_V0130:
        lines.append(
            f"# Release profile: {release_profile} (Wave 7+ / Waves 10-14E / Waves 15-18A)"
        )
    if trust_image_count is not None:
        lines.append(f"# Trust images: {trust_image_count}")
    lines.extend(
        [
            "# AirNIR ABI: graphics_abi=v2 exports=6 system_libs=3",
            "",
        ]
    )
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


_HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
_HEX40_RE = re.compile(r"^[0-9a-f]{40}$")
_UUID_RE = re.compile(
    r"^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$"
)


def validate_manifest_text(
    text: str,
    *,
    version: str | None = None,
    expected_cdhashes: Sequence[str] | set[str] | None = None,
    expected_kext_build: int = EXPECTED_KEXT_BUILD,
) -> dict[str, Any]:
    """Validate MANIFEST schema, headers, file rows, and CDHash list (fail-closed)."""
    lines = text.splitlines()
    if not lines:
        raise ReleaseError("MANIFEST.txt is empty")
    first = lines[0]
    if not first.startswith("# NullArc Release Manifest"):
        raise ReleaseError(f"MANIFEST.txt missing title header: {first!r}")
    if version is not None and version not in first:
        raise ReleaseError(
            f"MANIFEST.txt version mismatch: expected {version!r} in header {first!r}"
        )

    schema_seen = False
    header_files: int | None = None
    header_cdhashes: int | None = None
    header_kext_build: int | None = None
    entries: list[dict[str, Any]] = []
    seen_paths: set[str] = set()
    cdhashes: list[str] = []
    seen_cdhashes: set[str] = set()
    in_cdhash_section = False

    for lineno, raw in enumerate(lines, start=1):
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#"):
            if line == f"# Schema: {MANIFEST_SCHEMA}":
                schema_seen = True
            elif line.startswith("# Files: "):
                try:
                    header_files = int(line.split(":", 1)[1].strip())
                except ValueError as exc:
                    raise ReleaseError(f"MANIFEST.txt line {lineno}: invalid # Files header") from exc
            elif line.startswith("# NMTrustList unique CDHashes: "):
                try:
                    header_cdhashes = int(line.split(":", 1)[1].strip())
                except ValueError as exc:
                    raise ReleaseError(
                        f"MANIFEST.txt line {lineno}: invalid # NMTrustList unique CDHashes header"
                    ) from exc
            elif line.startswith("# Kext build: "):
                try:
                    header_kext_build = int(line.split(":", 1)[1].strip())
                except ValueError as exc:
                    raise ReleaseError(
                        f"MANIFEST.txt line {lineno}: invalid # Kext build header"
                    ) from exc
            elif line.startswith("# Verified NMTrustList.kext CDHashes"):
                in_cdhash_section = True
            continue

        if line.startswith(("cdhash ", "cdhash\t")):
            toks = line.split()
            if len(toks) != 2 or toks[0] != "cdhash" or not _HEX40_RE.fullmatch(toks[1]):
                raise ReleaseError(f"MANIFEST.txt line {lineno}: malformed cdhash line: {raw!r}")
            h = toks[1]
            if h in seen_cdhashes:
                raise ReleaseError(
                    f"MANIFEST.txt line {lineno}: duplicate CDHash entry: {h}"
                )
            seen_cdhashes.add(h)
            cdhashes.append(h)
            in_cdhash_section = True
            continue

        if in_cdhash_section:
            raise ReleaseError(
                f"MANIFEST.txt line {lineno}: unexpected file entry after CDHash section: {raw!r}"
            )

        toks = line.split()
        if len(toks) < 3:
            raise ReleaseError(f"MANIFEST.txt line {lineno}: malformed file entry: {raw!r}")
        sha_hex = toks[0]
        if not _HEX64_RE.fullmatch(sha_hex):
            raise ReleaseError(f"MANIFEST.txt line {lineno}: invalid sha256: {sha_hex!r}")
        try:
            size = int(toks[1])
        except ValueError as exc:
            raise ReleaseError(f"MANIFEST.txt line {lineno}: invalid size: {toks[1]!r}") from exc
        if size < 0:
            raise ReleaseError(f"MANIFEST.txt line {lineno}: negative size: {size}")
        rel = toks[2]
        _check_safe_relative(rel)
        if rel in seen_paths:
            raise ReleaseError(f"MANIFEST.txt line {lineno}: duplicate path: {rel}")
        seen_paths.add(rel)

        row: dict[str, Any] = {
            "sha256": sha_hex,
            "size": size,
            "rel_path": rel,
            "uuid": None,
            "cdhash": None,
            "symlink": None,
        }
        for tok in toks[3:]:
            if tok.startswith("uuid="):
                val = tok[len("uuid=") :]
                if not _UUID_RE.fullmatch(val):
                    raise ReleaseError(f"MANIFEST.txt line {lineno}: invalid uuid token: {tok!r}")
                row["uuid"] = val
            elif tok.startswith("cdhash="):
                val = tok[len("cdhash=") :]
                if not _HEX40_RE.fullmatch(val):
                    raise ReleaseError(f"MANIFEST.txt line {lineno}: invalid cdhash token: {tok!r}")
                row["cdhash"] = val
            elif tok.startswith("symlink="):
                val = tok[len("symlink=") :]
                if not val:
                    raise ReleaseError(f"MANIFEST.txt line {lineno}: empty symlink target")
                row["symlink"] = val
            else:
                raise ReleaseError(f"MANIFEST.txt line {lineno}: unknown token: {tok!r}")
        entries.append(row)

    if not schema_seen:
        raise ReleaseError(f"MANIFEST.txt missing required schema header '# Schema: {MANIFEST_SCHEMA}'")
    if header_files is None:
        raise ReleaseError("MANIFEST.txt missing '# Files:' header")
    if header_files != len(entries):
        raise ReleaseError(
            f"MANIFEST.txt file count header mismatch: header={header_files}, entries={len(entries)}"
        )
    if header_cdhashes is None:
        raise ReleaseError("MANIFEST.txt missing '# NMTrustList unique CDHashes:' header")
    if header_cdhashes != len(cdhashes):
        raise ReleaseError(
            "MANIFEST.txt CDHash count header mismatch: "
            f"header={header_cdhashes}, entries={len(cdhashes)}"
        )
    if header_kext_build is None:
        raise ReleaseError("MANIFEST.txt missing '# Kext build:' header")
    if header_kext_build != expected_kext_build:
        raise ReleaseError(
            f"MANIFEST.txt kKextBuild invariant mismatch: {header_kext_build} (expected {expected_kext_build})"
        )
    if not cdhashes:
        raise ReleaseError("MANIFEST.txt contains no verified NMTrustList CDHash entries")

    if expected_cdhashes is not None:
        exp_set = set(expected_cdhashes)
        got_set = set(cdhashes)
        if exp_set != got_set:
            missing = sorted(exp_set - got_set)
            extra = sorted(got_set - exp_set)
            raise ReleaseError(
                f"MANIFEST.txt CDHash set mismatch: missing={missing} extra={extra}"
            )

    return {
        "version": first,
        "schema": MANIFEST_SCHEMA,
        "kext_build": header_kext_build,
        "file_count": len(entries),
        "cdhashes": cdhashes,
        "entries": entries,
    }


def render_release_notes(
    version: str,
    archive_name: str,
    archive_sha256: str,
    records: Sequence[FileRecord],
    trust_cdhashes: Sequence[str],
    git_commit: str | None = None,
    verification: dict[str, Any] | None = None,
) -> str:
    verification = verification or {}
    macho_recs = [r for r in records if r.macho is not None]
    trust_image_count = verification.get("trust_image_count", "n/a")
    kext_build = verification.get("kext_build", EXPECTED_KEXT_BUILD)
    lines: list[str] = [
        f"# NullArc {version} — macOS Tahoe 26 (`x86_64`) Release Notes",
        "",
        "## Release Artifact",
        "",
        f"- **Archive:** `{archive_name}`",
        f"- **SHA-256:** `{archive_sha256}`",
        f"- **Files packaged:** {len(records)}",
        f"- **Manifest schema:** `{MANIFEST_SCHEMA}`",
        f"- **Signed Mach-O binaries verified (`codesign --verify --deep --strict`):** {len(macho_recs)}",
        f"- **NMTrustList.kext CDHash parity:** EXACT MATCH ({len(trust_cdhashes)} unique CDHashes across "
        f"{trust_image_count} trust images, 0 missing, 0 stale)",
        f"- **Kext build invariant:** `kKextBuild={kext_build}` (enforced)",
    ]
    profile = verification.get("release_profile", RELEASE_PROFILE_V080)
    if verification:
        lines.extend(
            [
                f"- **libnullarc_air_nir.dylib ABI:** Graphics ABI v2; exact "
                f"{len(verification.get('air_nir_exports', []))} exported symbols; exact "
                f"{len(verification.get('air_nir_system_libs', []))} system libraries",
                f"- **libphxvcnvt.dylib export surface:** exact "
                f"{len(verification.get('phxvcnvt_exports', []))} symbols incl. PhxVcnVtCreateInstance",
                f"- **PhxVcnVideoDecoder.bundle codecs:** "
                f"{', '.join(verification.get('video_bundle_codecs', [])) or 'n/a'} (0 DRM/FairPlay fourccs)",
                f"- **ACPI SSDT:** `{verification.get('acpi_ssdt', 'n/a')}` "
                f"({verification.get('acpi_ssdt_length', 'n/a')} bytes, SHA-256 "
                f"`{verification.get('acpi_ssdt_sha256', 'n/a')}`; signature, length, checksum verified)",
                f"- **Recovery rescue script:** `{verification.get('recovery_script', 'n/a')}` "
                "(zero-dependency static checks passed)",
                "- **PCI ID match:** verified against source for `PhxBringup.kext` and `PhxAccel.kext`",
            ]
        )
        if profile_includes_wave7_gates(profile):
            translator_info = verification.get("translator_abi") or {}
            if translator_info.get("staged"):
                lines.append(
                    "- **libnvmtl_translate.dylib ABI (optional staged check):** exact "
                    f"{translator_info.get('export_count', 19)} exported symbols incl. "
                    "`_nvmtl_translate_set_vertex_amplification_count`"
                )
            if profile == RELEASE_PROFILE_V0130:
                lines.append(
                    "- **Release profile:** `v0.13.0` (Wave 7+ / Waves 10-14E / Waves 15-18A "
                    "inventory verified; SMCPhxSensor 1.2.1 26-key contract)"
                )
            elif profile == RELEASE_PROFILE_V0120:
                lines.append(
                    "- **Release profile:** `v0.12.0` (Wave 7+ / Waves 10-14E inventory verified; "
                    "SMCPhxSensor 1.2.1 26-key contract)"
                )
            else:
                lines.append(
                    "- **Release profile:** `v0.9.0` (Wave 7 runbook/release-notes inventory verified)"
                )
    if git_commit:
        lines.append(f"- **Source commit:** `{git_commit}`")
    lines.extend(
        [
            "",
            "## Wave 4-6 Final Artifact Inventory",
            "",
            "- `PhxBringup.kext` (kKextBuild=36): VCN 4K GPUVM dynamic BO (`debug.phx_vcn_gpuvm`), "
            "SDMA0 unfreeze, GFXOFF-gated residency, single-context hang isolation, SMU 13.0.4 telemetry, "
            "and the `'N48N'` ABI 1.12 direct kernel transport surface.",
            "- `PhxAccel.kext`: Gamma-2.2 logarithmic backlight (`debug.phxfb_bl_gamma`), hardware cursor "
            "VRAM double-buffer, async zero-copy present, and `IOAccelerator` clocks/temperature/power telemetry.",
            "- `SMCPhxSensor.kext`: "
            + (
                "26 read-only AppleSMC keys (`SMCPhxSensor 1.2.1`: 11 CPU/GPU telemetry keys incl. "
                "`TG0D`, `TG0P`, `PCPG`, `PG0R` + 15 ThinkBook EC fan keys incl. `FNum`, `F0Ac`, `F1Ac`) "
                "+ IOAccelerator telemetry."
                if profile_includes_v0120_smc_contract(profile)
                else "11 AppleSMC keys (incl. `TG0D`, `TG0P`, `PCPG`, `PG0R`) + IOAccelerator telemetry."
            ),
            "- `NMTrust.kext` + `NMTrustList.kext`: strict AMFI CDHash parity across every staged userspace trust image.",
            "- `NVMTLDriver.bundle`: Native Compute P0-P3 (LDS/atomics/batched indirect, quant GEMV/storage "
            "texture), P3B Native Blit, SPV prewarm index, Native Render G0.5/G1/G2 opt-in wiring (Graphics "
            "ABI v2, D32F/S8 `SW_MODE=24`, 2-MRT, shadow diff, multi-pass), Native Metal blit/argbuf/funcconst/"
            "scratch/heap/sync/ICB/query/ISA-cache/device-scheduler/core-runtime, direct PhxBringup kernel "
            "transport, unified opt-in `NVMTL_BACKEND=native` bus (default RADV unchanged), tessellation "
            "factor/bounds hang fix (PR #128), and PR #154 VCN AV1 10-bit + P3 MSL fixes.",
            "- `libnullarc_air_nir.dylib`: Stage 3 AIR->NIR->ACO Phases 6-14 (pure-buffer 896/900 = 99.6% "
            "Release / 887/900 = 98.6% Debug, 2D/3D/cube texture frontend, bounded texture window 711/744 = "
            "95.6% Release / 695/744 = 93.4% Debug, graphics VS/PS 91/113 = 80.5% Release / 86/113 = 76.1% "
            "Debug, Function Constants + Argument Buffer/bindless frontend lowering), Graphics ABI v2, "
            "exact 6 exports / 3 `/usr/lib` deps, opt-in 2D texture gate.",
            "- `libphxvcnvt.dylib` + `PhxVcnVideoDecoder.bundle`: VCN 4.0.2 cold-start CoreMedia plugin (5 "
            "clear codecs incl. `avc3`/`hev1` routing + NMXAccel-first sandbox hardening, AV1 8/10-bit "
            "fail-closed pre-submission validation, 0 DRM fourccs, exact 19 exports).",
            "- `phx_boot_bringup`, `SSDT-DYTC-50W.aml`, `tools/recovery-rescue.sh`, `install/` scripts.",
        ]
    )
    if profile_includes_wave7_gates(profile):
        lines.extend(
            [
                "",
                "## Wave 7 (`v0.9.0`) Artifact Inventory",
                "",
                "- `NVMTLDriver.bundle`: Wave 7A/7B WindowServer 120 Hz CPU hot-path caches/elision "
                "(`NVMTL_WS_HOTPATH_OPT`, PR #156), Compute P3 live dispatch + Private/UAV routing "
                "(PR #157), IOSurface VMID-B selector-23 import + G1/G2 shadow diff "
                "(`NVMTL_RENDER_SHADOW_DIFF=1`, PR #158), Stage 3 Phase 15 opt-in loader unblocking "
                "(`NVMTL_AIR_COMPILER_PHASE15=1`, PR #161), and translator B-29/B-36 offline ABI "
                "updates (PR #162).",
                "- `libnullarc_air_nir.dylib`: Phase 15 opt-in FC/ArgBuf/3D-Cube loader unblocking "
                "with unchanged exact 6 exports / 3 `/usr/lib` system deps (Graphics ABI v2).",
                "- `libphxvcnvt.dylib` + `PhxVcnVideoDecoder.bundle`: VCN 4.0.2 IOSurface zero-copy "
                "direct decode output (`PHX_VCN_ZEROCOPY_OUT`, PR #159) and 4K AV1 fixture suite; "
                "exact 19 exports; default bundle keeps exactly 5 clear decoder codecs (`avc1`, `avc3`, "
                "`hvc1`, `hev1`, `av01`), 0 DRM fourccs, `vp09` excluded from the default bundle.",
                "- `PhxBringup.kext` (`kKextBuild=36`): SDMA6 full stop/resume/recovery and "
                "`CPPC_EPP=160` soak compatibility (PR #160).",
                "- Release & staging automation (P13-E): `tools/release/verify_wave7_staging.py`, "
                "`docs/WAVE7-ACCEPTANCE-RUNBOOK.md`, `docs/RELEASE-v0.9.0-DRAFT.md`, and "
                "`compute_metal_e2e` compat-matrix offline probe updates (PR #162).",
                "- **Live acceptance status:** Wave 7 live hardware acceptance is pending owner "
                "approval; this release bundle contains no live hardware claims.",
            ]
        )
    if profile in (RELEASE_PROFILE_V0120, RELEASE_PROFILE_V0130):
        lines.extend(
            [
                "",
                "## Wave 10-14E (`v0.12.0`) Artifact Inventory",
                "",
                "- `NVMTLDriver.bundle` (`6730A68A` / CDHash `0d46e050`): W14-NM2 60-frame sustained "
                "native render + windowed present (`60/60` native draws, `0` RADV fallbacks, "
                "`present_native_ok=60/60`), dynamic resize (`30/30` native, `readback_ok=6/6`, "
                "`surfshare_releases=9/9`), 4-stage Compute->Render->CP-DMA Blit->Present "
                "`VMIDB_SHARED` TAKEOVER E2E (`bus_takeover_commits=2`, `fallbacks=0`, `t2t=1`), "
                "content-addressed 256-slot shader ISA pool dedup/reuse, process-exit SurfaceShare "
                "closure (`surfshare_live_end=0`), G2 20-scene/21-check native render "
                "(`4096/4096` exact, 17/17 `shadow-diff[g2] mismatched=0`), and fail-closed 4x MSAA "
                "to RADV (`mask=0x800`).",
                "- `libnullarc_air_nir.dylib` (`CEFD4E77` / CDHash `c619f884`): Stage 3 AIR->NIR "
                "Graphics ABI v2 with multi-buffer/scalar/multi-texture layout and Function "
                "Constants persistent ISA cache; unchanged exact 6 exports / 3 `/usr/lib` deps.",
                "- `PhxAccel.kext` (`0.3` / `FCEA4C07`): native `IOAccelerator` VRAM / per-process "
                "`AppUsage` telemetry + `iogpu.wired_limit_mb` (PR #198).",
                "- `SMCPhxSensor.kext` (`1.2.1` / `C2B91AF3`): 4-byte `flt ` `PCPG`/`PG0R` exact mW "
                "parity, `TG0D`/`TG0P`/`TG0D/TG0P`, and dual ThinkBook EC fan keys "
                "(`FNum=2` stable at 0 RPM, PR #200/#201).",
                "- `PhxCPPC.kext` (`1.0.4` / `ECE7997D`): runtime native ACPI PMF (`VPC0.DYTC` + "
                "`ALIB 0x0C`) with load-gated `phx-power-tune --watch` and cached `dytc_status` "
                "(PR #193/#196).",
                "- **Live acceptance status:** Waves 10-14E live acceptance evidence is recorded in "
                "`docs/RELEASE-v0.12.0.md`; merge, tag, and publication remain pending owner approval.",
            ]
        )
    if profile == RELEASE_PROFILE_V0130:
        lines.extend(
            [
                "",
                "## Wave 15-18A (`v0.13.0`) Artifact Inventory",
                "",
                "- `NVMTLDriver.bundle` (`31D420D2` / CDHash `fb901c0e`): Wave 15B/15C default-on "
                "same-CB multi-pass G2 RTT closure, full 15-factor x 5-op Metal blend model, "
                "multi-texture/sampler G2 states and real-app `135/135` native G2 draws; Wave 16 "
                "13-bucket fallback telemetry, AIR->NIR FC/GFX_TEX_EXT opt-in plumbing, color/sampled "
                "VMID-B backing coherency and real-app probes; Wave 17/17B mixed Render+Blit CB "
                "(`--plain-rt` 1/1 native, `--windowed` 9/9 native, MTKView 8/8 native, "
                "`present_native_ok=8`, multiframe Case C recovered `1/0`), 10-scene coverage matrix "
                "and 8 T#/8 S# fragment slots; Wave 18A `point_sprite_coord` POS1 export fixed "
                "`4096/4096` exact, `vfmt_matrix` 16B aux alignment fixed `29/29` exact, "
                "`fc_shader` Candidate B `air.static_init` indirection + driver FC hardening fixed "
                "`fc_false`+`fc_true` `4096/4096` exact, `PHASE15=1 FC=0` single-gate override, "
                "B2 6/6 exact, B4 9/9 exact, 32/32 live runs / 64/64 `GATE_OK` / 0 faults, and "
                "`SW_64KB_Z_X` tiled-depth T# seam.",
                "- `libnullarc_air_nir.dylib` (`E9C202C9` / CDHash `adc8e082`): real Apple AIR "
                "`static_init` Function Constants indirection (Candidate B); unchanged exact 6 "
                "exports / 3 `/usr/lib` deps, Graphics ABI v2.",
                "- `PhxBringup.kext` (`2B1E2E5B` / `kKextBuild=36`): 181/256 OIDs; 12 KiB static "
                "in-kernel log ring (64 x 192 B BSS) readable root-only without `phxdebug=1` via "
                "selector 114 op 1 and `phx_log_dump` (21-entry paged inline chunks), 9 read-only "
                "SMU13 STT/power sysctls, `Refusal::Pt`/`Refusal::Alloc` accounting and "
                "`Space::prepareRange` clean refusal (Items 265/267/268).",
                "- `PhxAccel.kext` (`0.3` / `FCEA4C07`) and `SMCPhxSensor.kext` (`1.2.1` / "
                "`C2B91AF3`): unchanged live-verified telemetry surfaces (26 read-only AppleSMC keys, "
                "0 `wrmsr`).",
                "- `PhxCPPC.kext` (`1.0.4` / `48ED9675`, owner-managed OpenCore EFI, not in the GPU "
                "tarball): OEM `DUPF`/`DUBT` DYTC whitelist, read-only-default `phx-power-tune.sh` "
                "watch, opt-in `DYTC_BOOT_MODE=dupf`; clean 355-byte pre-ALIB `SSDT-DYTC-50W.aml` "
                "(SHA-256 `820a095aed7c0d5b687fdf294e04b4a4099bc05922f996bf87e0531ba9dcec70`).",
                "- **Honest boundaries:** `compare_sampler_shadow` and `gfx_tex_ext_formats` still "
                "fall back to RADV; `NVMTL_AIR_COMPILER_FC` and `NVMTL_AIR_COMPILER_GFX_TEX_EXT` "
                "stay exact-`\"1\"` default-OFF; SceneKit 1x `vbuf_slot_oob`/`non2d_or_mip_tex`, "
                "4x MSAA fail-closed `0x800`, and GFXOFF default-OFF remain unchanged.",
                "- **Live acceptance status:** Waves 15-18A live acceptance evidence is recorded in "
                "`docs/RELEASE-v0.13.0.md`; merge, tag, and publication remain pending owner approval.",
            ]
        )
    lines.extend(
        [
            "",
            "## Self-Contained CLI",
            "",
            "- The archive root bundles `nullarc-ctl` (stdlib-only Python wrapper), `install.sh`",
            "  (thin wrapper for `./nullarc-ctl setup`, still defaulting to `--dry-run`),",
            "  `tools/nullarc_ctl/`, and `tools/security/gen-cdhash-manifest.py`.",
            "- Guided workflow (no repo checkout needed): `sudo ./nullarc-ctl setup --dry-run` then `--apply`.",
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
            "- `kKextBuild` must remain `36`; the Wave32 compute interlock remains in force. Zero-`phxdebug=1` in-kernel boot (`phx-build=36`, `phx-boot-state=2`, `phx-debug=No`) is the verified v0.8.0+ baseline; legacy `mesboot` hosts must keep `phxdebug=1` synchronized with the sealed `boot_args_sha256` startup configs.",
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


def _bundled_cli_records(
    repo_root: pathlib.Path,
    temp_dir: pathlib.Path,
) -> tuple[list[FileRecord], dict[str, pathlib.Path]]:
    """Stage the self-contained release CLI files and return records + source map.

    Bundles at the archive root: ``nullarc-ctl`` (wrapper), ``install.sh``
    (thin wrapper defaulting to --dry-run), ``tools/nullarc_ctl/*.py``
    (stdlib-only Python package, no ``__pycache__``/``.pyc``), and
    ``tools/security/gen-cdhash-manifest.py``.
    """
    sources: dict[str, pathlib.Path] = {}

    wrapper_src = repo_root / "tools" / "nullarc-ctl"
    if not wrapper_src.is_file():
        raise ReleaseError(f"bundled CLI wrapper missing: {wrapper_src}")
    wrapper_dst = temp_dir / BUNDLED_CLI_WRAPPER_REL
    shutil.copyfile(wrapper_src, wrapper_dst)
    wrapper_dst.chmod(0o755)
    sources[BUNDLED_CLI_WRAPPER_REL] = wrapper_dst

    install_sh_dst = temp_dir / BUNDLED_CLI_INSTALL_SH_REL
    install_sh_dst.write_text(BUNDLED_CLI_ROOT_INSTALL_SH, encoding="utf-8")
    install_sh_dst.chmod(0o755)
    sources[BUNDLED_CLI_INSTALL_SH_REL] = install_sh_dst

    pkg_dir = repo_root / "tools" / "nullarc_ctl"
    if not pkg_dir.is_dir():
        raise ReleaseError(f"bundled CLI package directory missing: {pkg_dir}")
    py_files = sorted(
        p for p in pkg_dir.iterdir()
        if p.is_file() and p.suffix == ".py" and "__pycache__" not in p.parts
    )
    if not py_files:
        raise ReleaseError(f"bundled CLI package has no Python files: {pkg_dir}")
    for py in py_files:
        rel = f"{BUNDLED_CLI_PACKAGE_REL}/{py.name}"
        sources[rel] = py

    gen_src = repo_root / "tools" / "security" / "gen-cdhash-manifest.py"
    if not gen_src.is_file():
        raise ReleaseError(f"bundled security tool missing: {gen_src}")
    sources[BUNDLED_CLI_GEN_CDHASH_REL] = gen_src

    records: list[FileRecord] = []
    for rel in sorted(sources):
        src = sources[rel]
        records.append(
            FileRecord(
                rel_path=rel,
                size=src.stat().st_size,
                sha256=sha256_file(src),
                is_symlink=False,
                macho=None,
            )
        )
    return records, sources


def create_deterministic_tarball(
    stage_dir: pathlib.Path,
    archive_path: pathlib.Path,
    top_prefix: str,
    records: Sequence[FileRecord],
    manifest_text: str,
    *,
    extra_sources: dict[str, pathlib.Path] | None = None,
) -> str:
    """Create deterministic gzip-compressed tarball and return its SHA-256."""
    extra_sources = extra_sources or {}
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
                    full = extra_sources.get(rec.rel_path) or (stage_dir / rec.rel_path)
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


def _verify_bundled_cli_roundtrip(extracted_root: pathlib.Path) -> dict[str, Any]:
    """Run the extracted self-contained CLI in complete isolation (no repo checkout)."""
    root = extracted_root
    ctl = root / BUNDLED_CLI_WRAPPER_REL
    install_sh = root / BUNDLED_CLI_INSTALL_SH_REL
    for label, path in (("nullarc-ctl", ctl), ("install.sh", install_sh)):
        if not path.is_file():
            raise ReleaseError(f"extracted release missing bundled CLI file: {label}")
        if not (path.stat().st_mode & 0o111):
            raise ReleaseError(f"extracted bundled CLI file is not executable: {label}")

    mock_codesign = root / ".nullarc-cli-verify-mock-codesign.sh"
    mock_codesign.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    mock_codesign.chmod(0o755)
    fake_root = root / ".nullarc-cli-verify-fakeroot"
    fake_root.mkdir(exist_ok=True)

    env = dict(os.environ)
    env["NULLARC_CODESIGN_BIN"] = str(mock_codesign)
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["NO_COLOR"] = "1"
    env.pop("PYTHONPATH", None)
    env.pop("PYTHONHOME", None)
    env.pop("NULLARC_OCVALIDATE_BIN", None)
    env.pop("NULLARC_KMUTIL_BIN", None)
    env.pop("NULLARC_PLUTIL_BIN", None)

    checks: list[tuple[str, list[str]]] = [
        ("nullarc-ctl --help", [str(ctl), "--help"]),
        ("nullarc-ctl menu --help", [str(ctl), "menu", "--help"]),
        ("install.sh --help", [str(install_sh), "--help"]),
        (
            "nullarc-ctl setup --dry-run (isolated)",
            [
                str(ctl),
                "setup",
                "--dry-run",
                "--force-preflight",
                "--no-auxkc",
                "--root",
                str(fake_root),
            ],
        ),
    ]
    results: dict[str, bool] = {}
    for label, argv in checks:
        try:
            proc = subprocess.run(
                argv,
                cwd=str(root),
                env=env,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=180,
            )
        except (OSError, subprocess.SubprocessError) as exc:
            raise ReleaseError(f"bundled CLI round-trip check failed for {label}: {exc}") from exc
        if proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).strip()
            raise ReleaseError(
                f"bundled CLI round-trip check failed for {label} (rc={proc.returncode}): {detail}"
            )
        results[label] = True
    return results


def verify_roundtrip_archive(
    archive_path: pathlib.Path,
    sha256sums_path: pathlib.Path,
    manifest_path: pathlib.Path,
    top_prefix: str,
    *,
    expected_cdhashes: Sequence[str] | set[str] | None = None,
    expected_version: str | None = None,
    verify_bundled_cli: bool = False,
) -> dict[str, Any]:
    """Extract tarball into an isolated temp dir and verify every SHA-256 checksum."""
    # 0. Validate MANIFEST schema and contents before trusting it
    manifest_data = validate_manifest_text(
        manifest_path.read_text(encoding="utf-8"),
        version=expected_version,
        expected_cdhashes=expected_cdhashes,
    )
    expected_entries: dict[str, tuple[str, int, str | None]] = {}
    for row in manifest_data["entries"]:
        expected_entries[row["rel_path"]] = (
            row["sha256"],
            row["size"],
            row["symlink"],
        )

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

    # 2. Safe extraction into temp directory (reject path traversal / absolute paths)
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

        bundled_cli = None
        if verify_bundled_cli:
            bundled_cli = _verify_bundled_cli_roundtrip(extracted_root)

    return {
        "verified_sha256sums": verified_sums,
        "verified_files": checked_files,
        "manifest_entries": manifest_data["file_count"],
        "manifest_cdhashes": len(manifest_data["cdhashes"]),
        "bundled_cli_roundtrip": bundled_cli,
    }


# ---------------------------------------------------------------------------
# Synthetic v0.8.0 stage builder (100% offline, no root, no live EFI)
# ---------------------------------------------------------------------------
def build_synthetic_ssdt_aml(length: int = 36) -> bytes:
    """Build a minimal valid ACPI SSDT table with a correct 8-bit checksum."""
    if length < 36:
        raise ReleaseError(f"synthetic ACPI SSDT length must be >= 36 (got {length})")
    table = bytearray(length)
    table[0:4] = b"SSDT"
    struct.pack_into("<I", table, 4, length)
    table[8] = 2  # revision
    table[10:16] = b"NULLAR"  # OEM ID
    table[16:24] = b"SYNTHSSD"  # OEM Table ID
    struct.pack_into("<I", table, 24, 1)
    table[28:32] = b"NULL"
    struct.pack_into("<I", table, 32, 1)
    table[9] = (-sum(table)) & 0xFF
    return bytes(table)


def write_nmtrustlist_plist(
    plist_path: str | os.PathLike[str],
    cdhashes: Sequence[str],
    *,
    dedupe: bool = True,
) -> None:
    """Write a minimal NMTrustList.kext Info.plist with the given 20-byte CDHashes."""
    path = pathlib.Path(plist_path)
    path.parent.mkdir(parents=True, exist_ok=True)
    values = sorted(set(cdhashes)) if dedupe else list(cdhashes)
    payload = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleIdentifier": "com.nullarc.NMTrustList",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "NMTrustList",
        "CFBundlePackageType": "KEXT",
        "CFBundleShortVersionString": "1.0.0",
        "CFBundleVersion": "1.0.0",
        "IOKitPersonalities": {
            "NMTrustList": {
                "CFBundleIdentifier": "com.apple.kpi.iokit",
                "IOClass": "IOService",
                "IOMatchCategory": "NMTrustList",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "NMTrustList": True,
                "NMTrustCDHashes": [bytes.fromhex(h) for h in values],
            }
        },
        "OSBundleRequired": "Root",
    }
    path.write_bytes(plistlib.dumps(payload, fmt=plistlib.FMT_XML))


def _build_video_bundle_plist(
    codecs: Sequence[str] = EXPECTED_DEFAULT_CODECS,
) -> dict[str, Any]:
    implementations: list[dict[str, Any]] = []
    names = {
        "avc1": "H.264 (avc1)",
        "avc3": "H.264 (avc3)",
        "hvc1": "HEVC (hvc1)",
        "hev1": "HEVC (hev1)",
        "av01": "AV1 (av01)",
        "vp09": "VP9 (vp09)",
    }
    for codec in codecs:
        implementations.append(
            {
                "CMClassID": "com.apple.videotoolbox.videodecoder",
                "CMClassImplementationID": f"org.nullarc.phxvcnvt.plugin.{codec}",
                "CMClassImplementationName": f"NullArc VCN 4.0.2 {names.get(codec, codec.upper())} Decoder",
                "CMClassImplementationVersion": 1,
                "CMCopyright": "Copyright (c) 2026 NullArc Contributors",
                "CMExecutableArchitectures": ["x86_64"],
                "CMFactoryFunction": "PhxVcnVideoDecoder_CreateInstance",
                "CMManufacturer": "NullArc",
                "CMMatchingInfo": {
                    "VTCodecType": codec,
                    "VTIsHardwareAccelerated": True,
                    "VTRating": 1100,
                },
            }
        )
    for codec in EXPECTED_DEFAULT_ENCODER_CODECS:
        implementations.append(
            {
                "CMClassID": "com.apple.videotoolbox.videoencoder",
                "CMClassImplementationID": f"org.nullarc.phxvcnvt.plugin.encoder.{codec}",
                "CMClassImplementationName": f"NullArc VCN 4.0.2 {codec} Encoder",
                "CMClassImplementationVersion": 1,
                "CMCopyright": "Copyright (c) 2026 NullArc Contributors",
                "CMExecutableArchitectures": ["x86_64"],
                "CMFactoryFunction": "PhxVcnVideoEncoder_CreateInstance",
                "CMManufacturer": "NullArc",
                "CMMatchingInfo": {
                    "VTCodecType": codec,
                    "VTIsHardwareAccelerated": True,
                    "VTRating": 1100,
                },
                "VTCodecName": codec.upper(),
                "VTEncoderName": f"NullArc VCN 4.0.2 {codec.upper()} (HW)",
            }
        )
    return {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": "PhxVcnVideoDecoder",
        "CFBundleIdentifier": "org.nullarc.PhxVcnVideoDecoder",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "PhxVcnVideoDecoder",
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": "0.4.0",
        "CFBundleSupportedPlatforms": ["MacOSX"],
        "CFBundleVersion": "1",
        "CMClassImplementations": implementations,
        "LSMinimumSystemVersion": "15.0",
    }


def _fallback_simple_plist(
    path: pathlib.Path,
    *,
    bundle_id: str,
    executable: str,
    pci_match: str | None = None,
    libraries: dict[str, str] | None = None,
) -> None:
    payload: dict[str, Any] = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": executable,
        "CFBundleIdentifier": bundle_id,
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": executable,
        "CFBundlePackageType": "KEXT" if pci_match or libraries else "BNDL",
        "CFBundleShortVersionString": "1.0.0",
        "CFBundleVersion": "1.0.0",
    }
    if pci_match:
        personality = {
            "CFBundleIdentifier": bundle_id,
            "IOClass": executable,
            "IOMatchCategory": executable,
            "IOPCIMatch": pci_match,
            "IOProbeScore": 0,
            "IOProviderClass": "IOPCIDevice",
        }
        if bundle_id == "org.drip.PhxBringup":
            personality["IOUserClientClass"] = "IOAccelPhxNativeClient"
        payload["IOKitPersonalities"] = {executable: personality}
    if libraries:
        payload["OSBundleLibraries"] = dict(libraries)
        payload["OSBundleRequired"] = "Root"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(plistlib.dumps(payload, fmt=plistlib.FMT_XML))


def build_synthetic_v080_stage(
    stage_dir: str | os.PathLike[str],
    *,
    repo_root: str | os.PathLike[str] | None = None,
    include_air_nir: bool = True,
    unsigned_rel: str | None = None,
    drop_trust_hash_for: str | None = None,
    extra_stale_hash: str | None = None,
    ssdt_length: int = 36,
) -> dict[str, Any]:
    """Populate a complete synthetic v0.8.0 release stage for offline verification.

    Returns metadata including ``macho_meta`` (rel_path -> (uuid, cdhash20)),
    trust image paths, and the unique CDHash set. No live system paths are read
    or written.
    """
    stage = pathlib.Path(stage_dir)
    stage.mkdir(parents=True, exist_ok=True)
    root = pathlib.Path(repo_root).resolve() if repo_root else DEFAULT_REPO_ROOT
    macho_meta: dict[str, tuple[str | None, str | None]] = {}

    def _copy_text_or_fallback(src_rel: str, dst_rel: str, fallback: str) -> None:
        dst = stage / dst_rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        src = root / src_rel
        if src.is_file():
            shutil.copyfile(src, dst)
        else:
            dst.write_text(fallback, encoding="utf-8")

    def _write_kext_plist(src_rel: str, dst_rel: str, bundle_id: str, executable: str,
                          pci_match: str | None = None,
                          libraries: dict[str, str] | None = None) -> None:
        dst = stage / dst_rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        src = root / src_rel
        if src.is_file():
            shutil.copyfile(src, dst)
        else:
            _fallback_simple_plist(
                dst,
                bundle_id=bundle_id,
                executable=executable,
                pci_match=pci_match,
                libraries=libraries,
            )

    # 1. Kext plists & binaries (source plists copied when available)
    _write_kext_plist(
        "src/phxbringup/Info.plist",
        "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist",
        "org.drip.PhxBringup",
        "PhxBringup",
        pci_match=" ".join(EXPECTED_PCI_MATCH_TOKENS[3:4] + EXPECTED_PCI_MATCH_TOKENS[:3]),
        libraries={
            "com.apple.iokit.IOPCIFamily": "2.9",
            "com.apple.kpi.iokit": "19.0",
            "com.apple.kpi.libkern": "19.0",
        },
    )
    _write_kext_plist(
        "src/nmtrust/Info.plist",
        "EFI/OC/Kexts/NMTrust.kext/Contents/Info.plist",
        "com.nullarc.NMTrust",
        "NMTrust",
        libraries={"as.vit9696.Lilu": "1.2.0", "com.apple.kpi.iokit": "12.0.0"},
    )
    _write_kext_plist(
        "src/smcphx/Info.plist",
        "EFI/OC/Kexts/SMCPhxSensor.kext/Contents/Info.plist",
        "com.nullarc.SMCPhxSensor",
        "SMCPhxSensor",
        libraries={lib: "1.0.0" for lib in EXPECTED_SMC_LIBRARIES},
    )
    _write_kext_plist(
        "src/phxaccel/Info.plist",
        "Library/Extensions/PhxAccel.kext/Contents/Info.plist",
        "com.luuumi.PhxAccel",
        "PhxAccel",
        pci_match=" ".join(EXPECTED_PCI_MATCH_TOKENS[3:4] + EXPECTED_PCI_MATCH_TOKENS[:3]),
        libraries={"com.apple.kpi.iokit": "8.0", "com.apple.kpi.libkern": "8.0"},
    )

    def _write_macho(
        rel: str,
        seed: bytes,
        *,
        exported_symbols: Sequence[str] = (),
        dylibs: Sequence[str] = (),
        dylib_id: str | None = None,
        filetype: int = 6,
    ) -> None:
        raw, u, cd = build_synthetic_macho(
            seed,
            include_signature=(rel != unsigned_rel),
            exported_symbols=exported_symbols,
            dylibs=dylibs,
            dylib_id=dylib_id,
            filetype=filetype,
        )
        p = stage / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(raw)
        p.chmod(0o755)
        macho_meta[rel] = (u, cd)

    kext_bins = (
        "EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup",
        "EFI/OC/Kexts/NMTrust.kext/Contents/MacOS/NMTrust",
        "EFI/OC/Kexts/SMCPhxSensor.kext/Contents/MacOS/SMCPhxSensor",
        "Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel",
    )
    for rel in kext_bins:
        _write_macho(rel, rel.encode("utf-8"), dylibs=("/usr/lib/libSystem.B.dylib",))

    # 2. Trust-listed userspace images (9 core + air_nir + video plugin = 11 images)
    # In the live tree libnmxvt.dylib, libnvencvt.dylib, and libphxvcnvt.dylib are
    # copies of the same signed dylib (shared CDHash), yielding 9 unique CDHashes
    # across the 11 trust images together with the AIR-NIR dylib and video plugin.
    shared_vcn_seed = b"shared:vcnvt_dylib"
    trust_specs: list[tuple[str, bytes, Sequence[str], Sequence[str], str | None, int]] = [
        (
            "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
            b"NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
            (),
            ("/usr/lib/libSystem.B.dylib", "/System/Library/Frameworks/Foundation.framework/Foundation"),
            None,
            6,
        ),
        (
            TRANSLATOR_DYLIB_REL,
            b"NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib",
            sorted(EXPECTED_TRANSLATOR_EXPORTS),
            ("/usr/lib/libSystem.B.dylib",),
            TRANSLATOR_INSTALL_NAME,
            6,
        ),
        (
            "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib",
            shared_vcn_seed,
            sorted(EXPECTED_VCNVT_EXPORTS),
            ("/usr/lib/libSystem.B.dylib",),
            "@rpath/libphxvcnvt.dylib",
            6,
        ),
        (
            "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib",
            shared_vcn_seed,
            sorted(EXPECTED_VCNVT_EXPORTS),
            ("/usr/lib/libSystem.B.dylib",),
            "@rpath/libphxvcnvt.dylib",
            6,
        ),
        (
            "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib",
            b"NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib",
            (),
            ("/usr/lib/libSystem.B.dylib",),
            "@rpath/libLLVM.dylib",
            6,
        ),
        (
            "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib",
            b"NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib",
            (),
            ("/usr/lib/libSystem.B.dylib",),
            "@rpath/libzstd.1.dylib",
            6,
        ),
        (
            PHXVCNVT_DYLIB_REL,
            shared_vcn_seed,
            sorted(EXPECTED_VCNVT_EXPORTS),
            ("/usr/lib/libSystem.B.dylib",),
            "@rpath/libphxvcnvt.dylib",
            6,
        ),
        (
            "PhxGPU/nvmtl/libvulkan.1.4.362.dylib",
            b"PhxGPU/nvmtl/libvulkan.1.4.362.dylib",
            (),
            ("/usr/lib/libSystem.B.dylib",),
            "@rpath/libvulkan.1.dylib",
            6,
        ),
        (
            "PhxGPU/nvmtl/libvulkan_radeon.dylib",
            b"PhxGPU/nvmtl/libvulkan_radeon.dylib",
            (),
            ("/usr/lib/libSystem.B.dylib",),
            "@rpath/libvulkan_radeon.dylib",
            6,
        ),
    ]
    if include_air_nir:
        trust_specs.append(
            (
                AIR_NIR_DYLIB_REL,
                b"PhxGPU/nvmtl/libnullarc_air_nir.dylib",
                list(EXPECTED_AIR_NIR_SYMBOLS),
                list(EXPECTED_AIR_NIR_SYSLIBS),
                "@rpath/libnullarc_air_nir.dylib",
                6,
            )
        )
    trust_specs.append(
        (
            VIDEO_PLUGIN_BINARY,
            b"PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder",
            (
                "_PhxVcnVideoDecoder_CreateInstance",
                "_PhxVcnVideoDecoder_EnsureRegistered",
                "_PhxVcnVideoEncoder_CreateInstance",
                "_PhxVcnPluginProcessAllowed",
                "_PhxVcnPluginPathIsRootOwnedSafe",
                "_PhxVcnPluginEvaluateGateWithConf",
            ),
            ("/usr/lib/libSystem.B.dylib", "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation"),
            None,
            8,
        )
    )

    trust_images: list[str] = []
    trust_cdhashes: list[str] = []
    for rel, seed, exports, deps, dylib_id, filetype in trust_specs:
        _write_macho(
            rel,
            seed,
            exported_symbols=exports,
            dylibs=deps,
            dylib_id=dylib_id,
            filetype=filetype,
        )
        trust_images.append(rel)
        cd = macho_meta[rel][1]
        if cd is not None:
            trust_cdhashes.append(cd)

    dropped_cd = (
        macho_meta.get(drop_trust_hash_for, (None, None))[1]
        if drop_trust_hash_for is not None
        else None
    )
    if dropped_cd is not None:
        trust_cdhashes = [h for h in trust_cdhashes if h != dropped_cd]
    if extra_stale_hash is not None:
        trust_cdhashes.append(extra_stale_hash)

    write_nmtrustlist_plist(
        stage / "Library/Extensions/NMTrustList.kext/Contents/Info.plist",
        trust_cdhashes,
    )

    # 3. Video plugin Info.plist + host boot tool
    video_plist_path = stage / VIDEO_PLUGIN_INFO_PLIST
    video_plist_path.parent.mkdir(parents=True, exist_ok=True)
    video_plist_path.write_bytes(
        plistlib.dumps(_build_video_bundle_plist(), fmt=plistlib.FMT_XML)
    )
    _write_macho(
        "gpu/phxctl/phx_boot_bringup",
        b"gpu/phxctl/phx_boot_bringup",
        exported_symbols=("_main",),
        dylibs=("/usr/lib/libSystem.B.dylib",),
        filetype=2,
    )

    # 4. Support files + internal relative symlink
    nvmtl_plist = stage / "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist"
    _fallback_simple_plist(
        nvmtl_plist,
        bundle_id="com.nullmoth.NVMTLDriver",
        executable="NVMTLDriver",
    )
    (stage / "PhxGPU/nvmtl/nvrm610.conf").parent.mkdir(parents=True, exist_ok=True)
    (stage / "PhxGPU/nvmtl/nvrm610.conf").write_text(
        "NVMTL_COMPUTE_WAVE_SIZE=32\n"
        "NVMTL_ALLOW_NN=Preview,qlmanage,QuickLookUIService\n"
        "NVMTL_AIR_COMPILER_TEX=0\n",
        encoding="utf-8",
    )
    (stage / "PhxGPU/nvmtl/radeon_icd.json").write_text(
        json.dumps(
            {
                "file_format_version": "1.0.0",
                "ICD": {"library_path": "./libvulkan_radeon.dylib"},
            }
        )
        + "\n",
        encoding="utf-8",
    )
    os.symlink("libvulkan.1.4.362.dylib", stage / "PhxGPU/nvmtl/libvulkan.1.dylib")

    # 5. ACPI SSDT-DYTC-50W.aml (valid synthetic 36-byte SSDT with checksum)
    ssdt_dst = stage / "extras/firebat-u6c/SSDT-DYTC-50W.aml"
    ssdt_dst.parent.mkdir(parents=True, exist_ok=True)
    ssdt_dst.write_bytes(build_synthetic_ssdt_aml(ssdt_length))

    # 6. Recovery rescue + install scripts (real scripts copied when available)
    rescue_src = root / "tools/recovery-rescue.sh"
    rescue_dst = stage / "tools/recovery-rescue.sh"
    rescue_dst.parent.mkdir(parents=True, exist_ok=True)
    if rescue_src.is_file():
        shutil.copyfile(rescue_src, rescue_dst)
    else:
        rescue_dst.write_text(
            "#!/bin/sh\n"
            "# Offline synthetic recovery rescue fixture\n"
            "case \"$1\" in\n"
            "  --safe-mode) exit 0 ;;\n"
            "  --restore-backup) exit 0 ;;\n"
            "  --restore-efi) exit 0 ;;\n"
            "esac\n"
            "exit 1\n",
            encoding="utf-8",
        )
    rescue_dst.chmod(0o755)

    for name, fallback in (
        ("install/install.sh", "#!/bin/bash\n# Offline synthetic installer\nexit 0\n"),
        ("install/uninstall.sh", "#!/bin/bash\n# Offline synthetic uninstaller\nexit 0\n"),
    ):
        _copy_text_or_fallback(name, name, fallback)
        (stage / name).chmod(0o755)

    # 7. License notices
    _copy_text_or_fallback(
        "LICENSE",
        "LICENSE",
        "PolyForm Noncommercial 1.0.0 / MIT\n",
    )
    _copy_text_or_fallback(
        "THIRD_PARTY_NOTICES.md",
        "THIRD_PARTY_NOTICES.md",
        "# Third Party Notices\n",
    )

    unique_hashes = sorted(
        {
            cd
            for _rel, (_u, cd) in macho_meta.items()
            if cd is not None and cd != dropped_cd
        }
    )
    return {
        "stage_dir": str(stage),
        "macho_meta": macho_meta,
        "trust_images": trust_images,
        "trust_cdhashes": sorted(set(trust_cdhashes)),
        "trust_image_count": len(trust_images),
        "unique_cdhash_count": len(unique_hashes),
    }


# ---------------------------------------------------------------------------
# Main packaging pipeline
# ---------------------------------------------------------------------------
def verify_privacy_audit(
    repo_root: str | os.PathLike[str] | None = None,
    *,
    diff_base: str = "origin/main",
) -> dict[str, Any]:
    """Run .github/scripts/privacy_audit.py and enforce 0 violations (fail-closed)."""
    root = pathlib.Path(repo_root).resolve() if repo_root else DEFAULT_REPO_ROOT
    script = root / ".github/scripts/privacy_audit.py"
    if not script.is_file():
        raise ReleaseError(
            f"privacy audit gate failed: missing {script.relative_to(root)}"
        )
    cmd = [sys.executable, "-B", str(script)]
    if diff_base:
        cmd.extend(["--diff", diff_base])
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(root),
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=60,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise ReleaseError(f"privacy audit gate execution failed: {exc}") from exc
    output = (proc.stdout + "\n" + proc.stderr).strip()
    if proc.returncode != 0:
        raise ReleaseError(
            f"privacy audit gate FAILED (rc={proc.returncode}, must report 0 violations):\n{output}"
        )
    return {
        "passed": True,
        "violations": 0,
        "diff_base": diff_base or "full-repo",
        "summary": output.splitlines()[-1] if output else "privacy_audit: OK",
    }


def build_release_bundle(
    *,
    version: str,
    stage_dir: str | os.PathLike[str],
    out_dir: str | os.PathLike[str] | None,
    codesign_bin: str = "/usr/bin/codesign",
    codesign_verifier: CodesignVerifier | None = None,
    git_commit: str | None = None,
    repo_root: str | os.PathLike[str] | None = None,
    expected_trust_cdhashes: int | None = EXPECTED_TRUST_CDHASH_COUNT,
    dry_run: bool = False,
    run_privacy_audit: bool = False,
    privacy_audit_diff_base: str = "origin/main",
    release_profile: str | None = None,
) -> BuildResult:
    """Validate stage directory, build deterministic release artifacts, and round-trip verify."""
    validate_version(version)
    profile = release_profile or release_profile_for_version(version)
    if profile not in RELEASE_PROFILES:
        raise ReleaseError(f"unknown release profile {profile!r}; expected one of {RELEASE_PROFILES}")
    root = pathlib.Path(repo_root).resolve() if repo_root else DEFAULT_REPO_ROOT

    # 1. Source invariants (kKextBuild=36, SMC keys, backlight gamma, AIR-NIR ABI v2, Wave 6/7)
    source_invariants = verify_source_invariants(root, profile=profile)
    wave7_docs = verify_wave7_doc_inventory(root, profile=profile)

    # Optional privacy audit gate (runs .github/scripts/privacy_audit.py)
    privacy_audit_info: dict[str, Any] | None = None
    if run_privacy_audit:
        privacy_audit_info = verify_privacy_audit(root, diff_base=privacy_audit_diff_base)

    stage_path = pathlib.Path(stage_dir).resolve()
    if not stage_path.is_dir():
        raise ReleaseError(f"stage directory does not exist: {stage_dir}")

    out_path: pathlib.Path | None = None
    if not dry_run:
        if out_dir is None:
            raise ReleaseError("--out-dir is required unless --dry-run is set")
        out_path = pathlib.Path(out_dir).resolve()
        # Refuse writing out_dir inside stage_dir (prevents recursive self-packaging)
        try:
            out_path.relative_to(stage_path)
            raise ReleaseError(f"--out-dir ({out_path}) must not be inside --stage-dir ({stage_path})")
        except ValueError:
            pass
        out_path.mkdir(parents=True, exist_ok=True)

    # 2. Required artifacts + PCI match + kext/video contracts + ACPI + recovery
    trust_images = _check_required_files(stage_path)
    pci_info = verify_pci_matches(stage_path, root)
    kext_info = verify_kext_contracts(stage_path)
    video_info = verify_video_bundle(
        stage_path, strict_default_codecs=profile_includes_wave7_gates(profile)
    )
    acpi_info = verify_acpi_ssdt(stage_path, profile=profile)
    recovery_info = verify_recovery_and_install(stage_path)

    # 3. Scan + Mach-O ABI gates + trust coverage
    records = _scan_stage_tree(stage_path)
    records_by_rel = {r.rel_path: r for r in records}
    air_nir_info = verify_air_nir_dylib_abi(records_by_rel)
    vcn_info = verify_phxvcnvt_contract(records_by_rel)
    if profile_includes_wave7_gates(profile):
        translator_info = verify_translator_dylib_abi(records_by_rel, required=False)
    else:
        translator_info = {
            "staged": TRANSLATOR_DYLIB_REL in records_by_rel,
            "validated": False,
        }
    verify_trust_image_coverage(records, trust_images)

    # 4. Codesign + exact NMTrustList CDHash parity & count gate
    verifier = codesign_verifier or make_codesign_verifier(codesign_bin)
    records, trust_cdhashes = verify_codesign_and_trust_parity(
        stage_path,
        records,
        trust_images,
        verifier,
        expected_unique_cdhashes=expected_trust_cdhashes,
    )

    verification: dict[str, Any] = {
        "manifest_schema": MANIFEST_SCHEMA,
        "release_profile": profile,
        "kext_build": source_invariants["kkext_build"],
        "trust_image_count": len(trust_images),
        "trust_cdhash_count": len(trust_cdhashes),
        "air_nir_exports": air_nir_info["exported_symbols"],
        "air_nir_system_libs": air_nir_info["system_libraries"],
        "air_nir_phase15_env": source_invariants.get("air_nir_phase15_env", False),
        "phxvcnvt_exports": vcn_info["exported_symbols"],
        "video_bundle_codecs": video_info["codecs"],
        "video_bundle_encoder_codecs": video_info.get("encoder_codecs", []),
        "translator_abi": translator_info,
        "wave7_docs": wave7_docs,
        "acpi_ssdt": acpi_info["path"],
        "acpi_ssdt_length": acpi_info["length"],
        "acpi_ssdt_sha256": acpi_info["sha256"],
        "recovery_script": recovery_info["recovery_script"],
        "pci_matches": pci_info,
        "smc_keys": source_invariants["smc_keys"],
        "smc_key_count": len(source_invariants["smc_keys"]),
        "smc_fan_keys": source_invariants.get("smc_fan_keys", []),
        "smc_fan_key_count": source_invariants.get("smc_fan_key_count", 0),
        "smc_total_key_count": source_invariants.get(
            "smc_total_key_count", len(source_invariants["smc_keys"])
        ),
        "phxfb_bl_gamma": source_invariants["phxfb_bl_gamma"],
        "tessellation_hardened": source_invariants["tessellation_hardened"],
        "native_render_g1_optin": source_invariants["native_render_g1_optin"],
        "native_render_g2_optin": source_invariants["native_render_g2_optin"],
        "wave7_gates": source_invariants.get("wave7_gates", {}),
        "v0130_gates": source_invariants.get("v0130_gates", {}),
        "v0130_gates_checked": source_invariants.get("v0130_gates_checked", False),
        "privacy_audit": privacy_audit_info,
        "source_invariants": source_invariants,
    }

    top_prefix = f"nullarc-{version}-macos26-x86_64"
    archive_name = f"{top_prefix}.tar.gz"

    # In dry-run mode, package into a private temp directory and never touch out_dir.
    tmp_ctx: tempfile.TemporaryDirectory[str] | None = None
    if dry_run:
        tmp_ctx = tempfile.TemporaryDirectory(prefix="nullarc-dryrun-")
        work_out = pathlib.Path(tmp_ctx.name)
    else:
        assert out_path is not None
        work_out = out_path

    try:
        archive_path = work_out / archive_name
        manifest_path = work_out / "MANIFEST.txt"
        sha256sums_path = work_out / "SHA256SUMS.txt"
        release_notes_path = work_out / "RELEASE_NOTES.md"

        # Bundle the self-contained release CLI (wrapper, install.sh, package, security tool).
        cli_tmp_ctx = tempfile.TemporaryDirectory(prefix="nullarc-cli-bundle-")
        try:
            bundled_records, bundled_sources = _bundled_cli_records(
                root, pathlib.Path(cli_tmp_ctx.name)
            )
            all_records = sorted(
                [*records, *bundled_records], key=lambda r: r.rel_path
            )
            bundled_cli_files = [r.rel_path for r in bundled_records]
            verification["bundled_cli_files"] = bundled_cli_files

            manifest_text = render_manifest(
                version,
                all_records,
                trust_cdhashes,
                kext_build=verification["kext_build"],
                verification=verification,
                release_profile=profile,
            )
            validate_manifest_text(
                manifest_text,
                version=version,
                expected_cdhashes=trust_cdhashes,
            )
            manifest_path.write_text(manifest_text, encoding="utf-8")

            archive_sha256 = create_deterministic_tarball(
                stage_path,
                archive_path,
                top_prefix,
                all_records,
                manifest_text,
                extra_sources=bundled_sources,
            )

            notes_text = render_release_notes(
                version=version,
                archive_name=archive_name,
                archive_sha256=archive_sha256,
                records=all_records,
                trust_cdhashes=trust_cdhashes,
                git_commit=git_commit,
                verification=verification,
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

            # Full round-trip extraction, SHA-256 verification, and isolated CLI execution
            verify_roundtrip_archive(
                archive_path,
                sha256sums_path,
                manifest_path,
                top_prefix,
                expected_cdhashes=trust_cdhashes,
                expected_version=version,
                verify_bundled_cli=True,
            )
        finally:
            cli_tmp_ctx.cleanup()
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()

    if dry_run:
        archive_path_str = archive_name
        manifest_path_str = "MANIFEST.txt"
        sha256sums_path_str = "SHA256SUMS.txt"
        release_notes_path_str = "RELEASE_NOTES.md"
    else:
        assert out_path is not None
        archive_path_str = str(out_path / archive_name)
        manifest_path_str = str(out_path / "MANIFEST.txt")
        sha256sums_path_str = str(out_path / "SHA256SUMS.txt")
        release_notes_path_str = str(out_path / "RELEASE_NOTES.md")

    return BuildResult(
        version=version,
        archive_path=archive_path_str,
        archive_sha256=archive_sha256,
        manifest_path=manifest_path_str,
        sha256sums_path=sha256sums_path_str,
        release_notes_path=release_notes_path_str,
        file_count=len(records) + len(verification.get("bundled_cli_files", [])),
        trust_cdhashes=trust_cdhashes,
        macho_records=[r for r in records if r.macho is not None],
        verified_roundtrip=True,
        dry_run=dry_run,
        kext_build=verification["kext_build"],
        git_commit=git_commit,
        bundled_cli_files=list(verification.get("bundled_cli_files", [])),
        verification=verification,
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
        description="Automated verified NullArc v0.8.0 release bundler (offline, stdlib-only)."
    )
    ap.add_argument(
        "--version",
        default=None,
        help="Semantic release tag (e.g. v0.8.0); defaults to v0.8.0 with --synthetic-fixture",
    )
    ap.add_argument(
        "--stage-dir",
        default=None,
        help="Input staging directory containing built release artifacts",
    )
    ap.add_argument(
        "--out-dir",
        default=None,
        help="Output directory (not written in --dry-run mode)",
    )
    ap.add_argument(
        "--dry-run",
        action="store_true",
        help="Run every validation, packaging, and round-trip gate in a temp dir without writing --out-dir",
    )
    ap.add_argument(
        "--synthetic-fixture",
        action="store_true",
        help="Build a complete synthetic v0.8.0 stage and verify it 100% offline (no root/codesign/EFI)",
    )
    ap.add_argument(
        "--repo-root",
        default=None,
        help="Repository root for source-invariant checks (default: parent of tools/)",
    )
    ap.add_argument(
        "--expect-trust-cdhashes",
        type=int,
        default=EXPECTED_TRUST_CDHASH_COUNT,
        help=f"Expected number of unique NMTrustList CDHashes (default: {EXPECTED_TRUST_CDHASH_COUNT})",
    )
    ap.add_argument(
        "--release-profile",
        choices=("auto", *RELEASE_PROFILES),
        default="auto",
        help="Release gate profile: auto derives v0.9.0 from --version >= v0.9.0, else v0.8.0",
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
        "--check-privacy-audit",
        action="store_true",
        help="Run .github/scripts/privacy_audit.py and enforce 0 violations before packaging",
    )
    ap.add_argument(
        "--privacy-audit-diff",
        default="origin/main",
        help="Base ref for --check-privacy-audit (default: origin/main; pass '' for full repo scan)",
    )
    ap.add_argument(
        "--json",
        action="store_true",
        help="Print structured JSON summary to stdout",
    )
    args = ap.parse_args(argv)

    if args.expect_trust_cdhashes < 1:
        ap.error("--expect-trust-cdhashes must be >= 1")

    version = args.version or ("v0.8.0" if args.synthetic_fixture else None)
    if not version:
        ap.error("--version is required unless --synthetic-fixture is used")
    if not args.synthetic_fixture and not args.stage_dir:
        ap.error("--stage-dir is required unless --synthetic-fixture is used")

    effective_dry_run = args.dry_run or (args.synthetic_fixture and not args.out_dir)
    if not effective_dry_run and not args.out_dir:
        ap.error("--out-dir is required unless --dry-run is set")

    commit = args.git_commit if args.git_commit is not None else _detect_git_commit()
    synthetic_tmp: tempfile.TemporaryDirectory[str] | None = None
    try:
        if args.synthetic_fixture:
            synthetic_tmp = tempfile.TemporaryDirectory(prefix="nullarc-synthetic-stage-")
            repo_root_path = pathlib.Path(args.repo_root).resolve() if args.repo_root else DEFAULT_REPO_ROOT
            syn_profile = (
                release_profile_for_version(version)
                if args.release_profile == "auto"
                else args.release_profile
            )
            build_synthetic_v080_stage(
                synthetic_tmp.name,
                repo_root=repo_root_path,
                ssdt_length=(
                    EXPECTED_V0130_SSDT_LENGTH
                    if syn_profile == RELEASE_PROFILE_V0130
                    else 36
                ),
            )
            stage_dir_arg: str | os.PathLike[str] = synthetic_tmp.name
            verifier: CodesignVerifier | None = synthetic_codesign_verifier()
        else:
            stage_dir_arg = args.stage_dir  # type: ignore[assignment]
            verifier = None
        res = build_release_bundle(
            version=version,
            stage_dir=stage_dir_arg,
            out_dir=args.out_dir,
            codesign_bin=args.codesign_bin,
            codesign_verifier=verifier,
            git_commit=commit,
            repo_root=args.repo_root,
            expected_trust_cdhashes=args.expect_trust_cdhashes,
            dry_run=effective_dry_run,
            run_privacy_audit=args.check_privacy_audit,
            privacy_audit_diff_base=args.privacy_audit_diff,
            release_profile=None if args.release_profile == "auto" else args.release_profile,
        )
    except ReleaseError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    finally:
        if synthetic_tmp is not None:
            synthetic_tmp.cleanup()

    if args.json:
        print(json.dumps(res.to_dict(), indent=2, sort_keys=True))
    else:
        mode = "dry-run verified" if res.dry_run else "built and verified"
        print(f"NullArc release bundle {mode}: {res.version}")
        if res.dry_run:
            print("  Mode:           dry-run (no persistent files written)")
        print(f"  Kext build:     kKextBuild={res.kext_build} (invariant)")
        print(f"  Manifest:       {res.manifest_path} ({res.file_count} files, schema {MANIFEST_SCHEMA})")
        print(f"  Archive:        {res.archive_path}")
        print(f"  Archive SHA256: {res.archive_sha256}")
        print(f"  Checksums:      {res.sha256sums_path}")
        print(f"  Release notes:  {res.release_notes_path}")
        print(
            f"  NMTrustList:    {len(res.trust_cdhashes)} unique CDHash(es) across "
            f"{res.verification.get('trust_image_count')} trust images verified exact parity"
        )
        print(
            f"  AirNIR ABI:     Graphics ABI v2 ({len(res.verification.get('air_nir_exports', []))} exports, "
            f"{len(res.verification.get('air_nir_system_libs', []))} system libs)"
        )
        if res.verification.get("release_profile") in (
            RELEASE_PROFILE_V090,
            RELEASE_PROFILE_V0120,
            RELEASE_PROFILE_V0130,
        ):
            tr = res.verification.get("translator_abi") or {}
            print(
                f"  Profile:        {res.verification.get('release_profile')}; translator "
                f"staged={tr.get('staged')} validated={tr.get('validated')}"
            )
        print(f"  Round-trip:     PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
