# SPDX-License-Identifier: MIT
"""Shared constants, path mapping, subprocess runner, Mach-O/plist/nvrm helpers."""

from __future__ import annotations

import base64
import ctypes
import ctypes.util
import datetime as _dt
import hashlib
import os
import pathlib
import plistlib
import re
import stat
import struct
import subprocess
import sys
from dataclasses import dataclass, field
from typing import Any, Callable, Iterable, Sequence

# --------------------------------------------------------------------------- #
# System contract constants
# --------------------------------------------------------------------------- #

EXPECTED_KEXT_BUILD = 36
EXPECTED_BOOT_STATE = 2
EXPECTED_STARTUP_FLAGS = 31

PHXGPU_ROOT = "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
GPUBUNDLES_DIR = "/Library/GPUBundles"
LIVE_BUNDLE_SYMLINK = "/Library/GPUBundles/NVMTLDriver.bundle"
LIVE_NVMTL_SYMLINK = "/Library/GPUBundles/nvmtl"
LIVE_BUNDLE_REAL = PHXGPU_ROOT + "/NVMTLDriver.bundle"
LIVE_NVMTL_REAL = PHXGPU_ROOT + "/nvmtl"
NVRM610_CONF_LINK = LIVE_NVMTL_SYMLINK + "/nvrm610.conf"
NVRM610_CONF_REAL = LIVE_NVMTL_REAL + "/nvrm610.conf"
APP_PROFILES_CONF = LIVE_NVMTL_REAL + "/app-profiles.conf"

EXTENSIONS_DIR = "/Library/Extensions"
NMTRUST_LIST_KEXT = "/Library/Extensions/NMTrustList.kext"
PHXACCEL_KEXT = "/Library/Extensions/PhxAccel.kext"
AUXKC_PATH = "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"

LAUNCHDAEMONS_DIR = "/Library/LaunchDaemons"
APP_SUPPORT_DIR = "/Library/Application Support/Nullarc"
PREFERENCES_DIR = "/Library/Preferences"
UNIFIED_CONF_PATH = "/Library/Preferences/local.nullarc.conf"
UNIFIED_DAEMON_LABEL = "local.nullarc.boot"
UNIFIED_DAEMON_PLIST = "/Library/LaunchDaemons/local.nullarc.boot.plist"
UNIFIED_DAEMON_SCRIPT = "/Library/Application Support/Nullarc/nullarc-boot-orchestrator.sh"

STARTUP_DIR = "/Users/Shared/phx-v2/startup"
STARTUP_CONFIGS = (
    "/Users/Shared/phx-v2/startup/startup-config.m2.json",
    "/Users/Shared/phx-v2/startup/startup-config.trial.json",
)
V2_GATE_PATH = "/Users/Shared/phx-v2/startup/pm-gate.conf"
GPU_KILL_SWITCH_DIR = "/Users/Shared/gpu"

# 4 legacy LaunchDaemons consolidated by `daemon-consolidate`
LEGACY_DAEMONS: tuple[dict[str, Any], ...] = (
    {
        "label": "local.phxv2startup",
        "plist": "/Library/LaunchDaemons/local.phxv2startup.plist",
        "script": "/Users/Shared/phx-v2/startup/phx_v2_startup.py",
        "kill_switches": ("/Users/Shared/gpu/phxboot-off", "/Users/Shared/gpu/phx-off"),
        "pending_marker": "/var/db/phxboot.pending",
    },
    {
        "label": "local.nullarc.phx-zerocopy",
        "plist": "/Library/LaunchDaemons/local.nullarc.phx-zerocopy.plist",
        "script": "/Library/Application Support/Nullarc/phx-zerocopy.sh",
        "kill_switches": (
            "/Users/Shared/gpu/phxzc-off",
            "/Users/Shared/gpu/phxzc-async-off",
            "/Users/Shared/gpu/phxhwcursor-off",
        ),
        "pending_marker": "/var/db/phxzc.pending",
    },
    {
        "label": "local.nullarc.phx-power-tune",
        "plist": "/Library/LaunchDaemons/local.nullarc.phx-power-tune.plist",
        "script": "/Library/Application Support/Nullarc/phx-power-tune.sh",
        "kill_switches": (
            "/Users/Shared/gpu/phxpm-off",
            "/Users/Shared/gpu/phxsdma-off",
            "/Users/Shared/gpu/phxgfxoff-off",
        ),
        "pending_marker": "/var/db/phxgfxoff.pending",
    },
    {
        "label": "local.nullarc.phx-vcn",
        "plist": "/Library/LaunchDaemons/local.nullarc.phx-vcn.plist",
        "script": "/Library/Application Support/Nullarc/phx-vcn.sh",
        "kill_switches": (
            "/Users/Shared/gpu/phxvcn-off",
            "/Users/Shared/gpu/phxvcn-arena-bar0",
            "/Users/Shared/gpu/phxvcn-gpuvm-off",
        ),
        "pending_marker": "/var/db/phxvcn.pending",
    },
)

ALL_KILL_SWITCHES: tuple[str, ...] = (
    "/Users/Shared/gpu/phx-off",
    "/Users/Shared/gpu/phxboot-off",
    "/Users/Shared/gpu/phxzc-off",
    "/Users/Shared/gpu/phxzc-async-off",
    "/Users/Shared/gpu/phxhwcursor-off",
    "/Users/Shared/gpu/phxpm-off",
    "/Users/Shared/gpu/phxsdma-off",
    "/Users/Shared/gpu/phxgfxoff-off",
    "/Users/Shared/gpu/phxvcn-off",
    "/Users/Shared/gpu/phxvcn-arena-bar0",
    "/Users/Shared/gpu/phxvcn-gpuvm-off",
)

# 5 required kexts in AuxiliaryKernelExtensions.kc
REQUIRED_AUXKC_KEXTS: tuple[str, ...] = (
    "com.apple.driver.AppleMobileDevice",
    "com.highpoint-tech.kext.HighPointIOP",
    "com.highpoint-tech.kext.HighPointRR",
    "com.luuumi.PhxAccel",
    "com.nullarc.NMTrustList",
)

REQUIRED_AUXKC_SHORT_NAMES: tuple[str, ...] = (
    "AppleMobileDevice",
    "HighPointIOP",
    "HighPointRR",
    "PhxAccel",
    "NMTrustList",
)

AUXKC_KEXT_PATHS: dict[str, str] = {
    "com.apple.driver.AppleMobileDevice": "/Library/Apple/System/Library/Extensions/AppleMobileDevice.kext",
    "com.highpoint-tech.kext.HighPointIOP": "/Library/Extensions/HighPointIOP.kext",
    "com.highpoint-tech.kext.HighPointRR": "/Library/Extensions/HighPointRR.kext",
    "com.luuumi.PhxAccel": "/Library/Extensions/PhxAccel.kext",
    "com.nullarc.NMTrustList": "/Library/Extensions/NMTrustList.kext",
}

REQUIRED_LOADED_KEXTS: tuple[str, ...] = (
    "org.drip.PhxBringup",
    "com.luuumi.PhxAccel",
    "com.nullarc.SMCPhxSensor",
    "com.nullarc.NMTrust",
)

# Core trust images relative to PHXGPU_ROOT; optional images are included when present.
CORE_TRUST_IMAGES: tuple[str, ...] = (
    "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
    "NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib",
    "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib",
    "NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib",
    "NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib",
    "NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib",
    "nvmtl/libphxvcnvt.dylib",
    "nvmtl/libvulkan.1.4.362.dylib",
    "nvmtl/libvulkan_radeon.dylib",
)

OPTIONAL_TRUST_IMAGES: tuple[str, ...] = (
    "nvmtl/libnullarc_air_nir.dylib",
)

# 7 fault sysctls checked by doctor & swap/repatch pre/post-flight
FAULT_SYSCTLS: tuple[str, ...] = (
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_vcn_errors",
    "debug.phx_vcn_resets",
)

TELEMETRY_SYSCTLS: tuple[str, ...] = (
    "debug.phx_vcn_vt",
    "debug.phx_vcn_gpuvm",
    "debug.phx_vcn_decodes",
    "debug.phx_vcn_encodes",
    "debug.phxfb_zerocopy",
    "debug.phxfb_zc_async",
    "debug.phxfb_zc_flips",
    "debug.phxfb_hwcursor",
    "debug.phx_pm_mode",
    "debug.phx_pm_cg",
    "debug.phx_pm_gfxclk",
    "debug.phx_pm_stapm_opn_mw",
    "debug.phx_pm_stapm_cur_mw",
    "debug.phx_pm_gfx_temp",
    "debug.phx_pm_soc_temp",
    "debug.phx_pm_throttler",
    "debug.phx_cppc_supported",
    "debug.phx_cppc_enable",
    "debug.phx_cppc_boost",
    "debug.phx_cppc_epp",
    "debug.phx_cppc_min",
    "debug.phx_cppc_max",
    "debug.phx_uma_vram",
    "debug.phx_vram_used_bytes",
)

# Wave32 compute interlock keys
WAVE32_REQUIRED_SIZE = "32"
ALLOW_NN_FORBIDDEN_VALUES = frozenset({"1", "all", "*", "true", "yes"})

# Mach-O / CodeDirectory constants
LC_CODE_SIGNATURE = 0x1D
LC_UUID = 0x1B
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_CODEDIRECTORY_OLD = 0xFADE0C01
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSSLOT_CODEDIRECTORY = 0x0
MH_MAGIC_64_LE = b"\xcf\xfa\xed\xfe"
MH_MAGIC_LE = b"\xce\xfa\xed\xfe"
MH_CIGAM_64 = b"\xfe\xed\xfa\xcf"
MH_CIGAM = b"\xfe\xed\xfa\xce"

# macOS renamex_np(2) flag
RENAME_SWAP = 0x00000002

REPO_ROOT = str(pathlib.Path(__file__).resolve().parents[2])
GEN_CDHASH_SCRIPT = os.path.join(REPO_ROOT, "tools", "security", "gen-cdhash-manifest.py")
TRUST_LIST_TEMPLATE = os.path.join(REPO_ROOT, "src", "nmtrust", "NMTrustList-Info.plist.in")
TRUST_LIST_MARKER = "<!-- NMTRUST_CDHASHES -->"


class OpsError(RuntimeError):
    """Fail-closed operational error raised by nullarc-ctl commands."""


@dataclass
class CheckResult:
    """Single structured check outcome."""

    name: str
    status: str  # "PASS", "WARN", "FAIL"
    summary: str
    details: dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "status": self.status,
            "summary": self.summary,
            "details": self.details,
        }


@dataclass
class CmdResult:
    rc: int
    stdout: str
    stderr: str


class CommandRunner:
    """Thin wrapper around subprocess execution that tests can mock cleanly."""

    def __init__(
        self,
        root: str = "",
        exec_fn: Callable[[Sequence[str], int], CmdResult] | None = None,
    ) -> None:
        self.root = normalize_root(root)
        self._exec_fn = exec_fn

    def path(self, system_path: str) -> str:
        return rooted_path(self.root, system_path)

    def run(self, argv: Sequence[str], timeout: int = 30) -> CmdResult:
        if self._exec_fn is not None:
            return self._exec_fn(argv, timeout)
        try:
            proc = subprocess.run(
                list(argv),
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=timeout,
            )
            return CmdResult(proc.returncode, proc.stdout.strip(), proc.stderr.strip())
        except (OSError, subprocess.SubprocessError) as exc:
            return CmdResult(127, "", str(exc))


def normalize_root(root: str | None) -> str:
    if not root or root == "/":
        return ""
    return os.path.abspath(root)


def rooted_path(root: str, system_path: str) -> str:
    root_norm = normalize_root(root)
    if not root_norm:
        return system_path
    return os.path.join(root_norm, system_path.lstrip("/"))


def utc_now_iso() -> str:
    return _dt.datetime.now(_dt.timezone.utc).isoformat(timespec="seconds")


def tool_bin(name: str, default: str) -> str:
    """Return the executable path for a system tool, with an offline test hook.

    ``NULLARC_<NAME>_BIN`` (for example ``NULLARC_CODESIGN_BIN``) overrides the
    default system binary for deterministic offline testing. Production runs
    leave the variable unset and use the exact system path.
    """
    override = os.environ.get(f"NULLARC_{name.upper()}_BIN")
    return override if override else default


def sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def normalize_boot_args(raw: str) -> str:
    """Strip nvram prefix (`boot-args\\t`) and normalize outer whitespace."""
    cleaned = raw.strip()
    if cleaned.startswith("boot-args"):
        cleaned = cleaned[len("boot-args"):].strip()
    return cleaned


def canonical_boot_args(raw: str) -> str:
    return " ".join(normalize_boot_args(raw).split())


# --------------------------------------------------------------------------- #
# Mach-O UUID & CDHash parsing (pure Python, zero external dependencies)
# --------------------------------------------------------------------------- #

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
            return blob[cd_off:cd_off + min(cd_len, len(blob) - cd_off)]
        return None
    if magic in (CSMAGIC_CODEDIRECTORY, CSMAGIC_CODEDIRECTORY_OLD):
        return blob[:min(length, len(blob))]
    return None


def parse_macho_info(path: str) -> dict[str, Any]:
    """Parse Mach-O header for LC_UUID and LC_CODE_SIGNATURE (20-byte & full CDHash)."""
    info: dict[str, Any] = {
        "is_macho": False,
        "uuid": None,
        "signed": False,
        "cdhash20": None,
        "cdhash_full": None,
        "hash_type": None,
        "error": None,
    }
    try:
        with open(path, "rb") as fh:
            data = fh.read()
    except OSError as exc:
        info["error"] = str(exc)
        return info

    if len(data) < 32:
        return info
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
        return info

    info["is_macho"] = True
    ncmds = struct.unpack_from(endian + "I", data, 16)[0]
    off = 32 if is64 else 28
    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack_from(endian + "II", data, off)
        if cmdsize < 8:
            break
        if cmd == LC_UUID and cmdsize >= 24 and off + 24 <= len(data):
            raw_uuid = data[off + 8:off + 24]
            hex_u = raw_uuid.hex().upper()
            info["uuid"] = (
                f"{hex_u[0:8]}-{hex_u[8:12]}-{hex_u[12:16]}-"
                f"{hex_u[16:20]}-{hex_u[20:32]}"
            )
        elif cmd == LC_CODE_SIGNATURE and off + 16 <= len(data):
            dataoff, datasize = struct.unpack_from(endian + "II", data, off + 8)
            blob = data[dataoff:dataoff + datasize]
            cd = _extract_codedirectory(blob)
            if cd is not None and len(cd) >= 38:
                hash_type = cd[37]
                if hash_type == 1:
                    digest = hashlib.sha1(cd).digest()
                    hname = "sha1"
                else:
                    digest = hashlib.sha256(cd).digest()
                    hname = "sha256" if hash_type == 2 else f"unknown({hash_type})"
                info["signed"] = True
                info["cdhash20"] = digest[:20].hex()
                info["cdhash_full"] = digest.hex()
                info["hash_type"] = hname
        off += cmdsize
    return info


def read_trust_list_cdhashes(plist_path: str) -> list[str]:
    """Read lowercase hex 20-byte CDHashes from NMTrustList.kext Info.plist."""
    with open(plist_path, "rb") as fh:
        data = plistlib.load(fh)
    pers = (data.get("IOKitPersonalities") or {}).get("NMTrustList") or {}
    raw_list = pers.get("NMTrustCDHashes") or []
    hashes: list[str] = []
    for item in raw_list:
        if isinstance(item, (bytes, bytearray)):
            hashes.append(bytes(item).hex().lower())
        elif isinstance(item, str):
            hashes.append(item.strip().lower())
    return hashes


def render_trust_list_plist(cdhashes: Iterable[str], template_path: str = TRUST_LIST_TEMPLATE) -> str:
    """Render a valid NMTrustList.kext Info.plist containing exact unique sorted CDHashes."""
    unique = sorted({h.strip().lower() for h in cdhashes if h and h.strip()})
    for h in unique:
        if not re.fullmatch(r"[0-9a-f]{40}", h):
            raise OpsError(f"invalid 20-byte CDHash hex: {h!r}")
    if os.path.isfile(template_path):
        template = pathlib.Path(template_path).read_text(encoding="utf-8")
        if template.count(TRUST_LIST_MARKER) != 1:
            raise OpsError(f"template {template_path} lacks exactly one {TRUST_LIST_MARKER}")
        lines = [
            f"\t\t\t\t<data>{base64.b64encode(bytes.fromhex(h)).decode('ascii')}</data>"
            for h in unique
        ]
        return template.replace(TRUST_LIST_MARKER, "\n".join(lines))

    # Fallback direct plistlib serialization when template is absent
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
                "NMTrustCDHashes": [bytes.fromhex(h) for h in unique],
            }
        },
        "OSBundleRequired": "Root",
    }
    return plistlib.dumps(payload, fmt=plistlib.FMT_XML).decode("utf-8")


# --------------------------------------------------------------------------- #
# Release manifest (MANIFEST.txt) verification
# --------------------------------------------------------------------------- #

MANIFEST_SCHEMA = "nullarc-release-manifest/2"
_MANIFEST_HEX64 = re.compile(r"^[0-9a-f]{64}$")


def verify_manifest_txt(release_dir: str | os.PathLike[str]) -> dict[str, Any]:
    """Verify every file entry listed in a release's ``MANIFEST.txt`` (fail-closed).

    Returns structured metadata including the verified file list. Raises
    :class:`OpsError` if the manifest is missing, malformed, contains unsafe
    paths, or any file size / SHA-256 / symlink target mismatches.
    """
    rel_root = pathlib.Path(release_dir).resolve()
    manifest_path = rel_root / "MANIFEST.txt"
    if not manifest_path.is_file():
        raise OpsError(f"release manifest not found: {manifest_path}")

    try:
        text = manifest_path.read_text(encoding="utf-8")
    except OSError as exc:
        raise OpsError(f"cannot read release manifest {manifest_path}: {exc}") from exc

    lines = text.splitlines()
    if not lines or not lines[0].startswith("# NullArc Release Manifest"):
        raise OpsError(f"MANIFEST.txt missing title header: {manifest_path}")
    title = lines[0]
    schema = None
    header_files: int | None = None
    cdhashes: list[str] = []
    files: list[dict[str, Any]] = []
    seen: set[str] = set()
    in_cdhash_section = False

    for lineno, raw in enumerate(lines, start=1):
        stripped = raw.strip()
        if not stripped:
            continue
        if stripped.startswith("#"):
            if stripped == f"# Schema: {MANIFEST_SCHEMA}":
                schema = MANIFEST_SCHEMA
            elif stripped.startswith("# Files: "):
                try:
                    header_files = int(stripped.split(":", 1)[1].strip())
                except ValueError as exc:
                    raise OpsError(f"MANIFEST.txt line {lineno}: invalid # Files header") from exc
            elif stripped.startswith("# Verified NMTrustList.kext CDHashes"):
                in_cdhash_section = True
            continue
        if stripped.startswith(("cdhash ", "cdhash\t")):
            toks = stripped.split()
            if len(toks) != 2 or not re.fullmatch(r"[0-9a-f]{40}", toks[1]):
                raise OpsError(f"MANIFEST.txt line {lineno}: malformed cdhash entry")
            cdhashes.append(toks[1])
            in_cdhash_section = True
            continue
        if in_cdhash_section:
            raise OpsError(f"MANIFEST.txt line {lineno}: unexpected entry after CDHash section")

        toks = stripped.split()
        if len(toks) < 3:
            raise OpsError(f"MANIFEST.txt line {lineno}: malformed file entry")
        want_sha = toks[0].lower()
        if not _MANIFEST_HEX64.fullmatch(want_sha):
            raise OpsError(f"MANIFEST.txt line {lineno}: invalid sha256 {toks[0]!r}")
        try:
            want_size = int(toks[1])
        except ValueError as exc:
            raise OpsError(f"MANIFEST.txt line {lineno}: invalid size {toks[1]!r}") from exc
        rel = toks[2]
        pure = pathlib.PurePosixPath(rel)
        if pure.is_absolute() or ".." in pure.parts:
            raise OpsError(f"MANIFEST.txt line {lineno}: unsafe relative path {rel!r}")
        if rel in seen:
            raise OpsError(f"MANIFEST.txt line {lineno}: duplicate path {rel!r}")
        seen.add(rel)

        symlink_target: str | None = None
        for tok in toks[3:]:
            if tok.startswith("symlink="):
                symlink_target = tok[len("symlink="):]
            elif tok.startswith(("uuid=", "cdhash=")):
                continue
            else:
                raise OpsError(f"MANIFEST.txt line {lineno}: unknown token {tok!r}")

        full = rel_root / rel
        if symlink_target is not None:
            if not full.is_symlink():
                raise OpsError(f"MANIFEST entry expected symlink, not found: {rel}")
            got_target = os.readlink(full)
            if got_target != symlink_target:
                raise OpsError(
                    f"MANIFEST symlink target mismatch for {rel}: expected {symlink_target!r}, got {got_target!r}"
                )
            files.append({"path": rel, "sha256": want_sha, "size": 0, "symlink": got_target})
            continue
        if not full.is_file() or full.is_symlink():
            raise OpsError(f"MANIFEST entry missing from release: {rel}")
        actual_size = full.stat().st_size
        if actual_size != want_size:
            raise OpsError(
                f"MANIFEST size mismatch for {rel}: expected {want_size}, got {actual_size}"
            )
        actual_sha = sha256_file(str(full))
        if actual_sha != want_sha:
            raise OpsError(
                f"MANIFEST SHA-256 mismatch for {rel}: expected {want_sha}, got {actual_sha}"
            )
        files.append({"path": rel, "sha256": actual_sha, "size": actual_size, "symlink": None})

    if schema != MANIFEST_SCHEMA:
        raise OpsError(f"MANIFEST.txt missing required schema header '# Schema: {MANIFEST_SCHEMA}'")
    if header_files is None:
        raise OpsError("MANIFEST.txt missing '# Files:' header")
    if header_files != len(files):
        raise OpsError(
            f"MANIFEST.txt file count header mismatch: header={header_files}, entries={len(files)}"
        )
    return {
        "present": True,
        "manifest_path": str(manifest_path),
        "version": title,
        "schema": schema,
        "file_count": len(files),
        "verified_count": len(files),
        "cdhashes": cdhashes,
        "files": files,
    }


# --------------------------------------------------------------------------- #
# Atomic renamex_np(RENAME_SWAP) & nvrm610.conf in-place write helpers
# --------------------------------------------------------------------------- #

def renamex_swap(path_a: str, path_b: str) -> None:
    """Atomically exchange ``path_a`` and ``path_b`` using macOS ``renamex_np(RENAME_SWAP)``.

    Never falls back to unlink/overwrite on live bundles; raises OpsError if the
    syscall is unavailable or fails.
    """
    if sys.platform != "darwin":
        raise OpsError(f"renamex_np(RENAME_SWAP) requires macOS (darwin), got {sys.platform}")
    libc_name = ctypes.util.find_library("c") or "/usr/lib/libSystem.B.dylib"
    libc = ctypes.CDLL(libc_name, use_errno=True)
    fn = getattr(libc, "renamex_np", None)
    if fn is None:
        raise OpsError("libc does not export renamex_np")
    fn.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint]
    fn.restype = ctypes.c_int
    ctypes.set_errno(0)
    rc = fn(os.fsencode(path_a), os.fsencode(path_b), RENAME_SWAP)
    if rc != 0:
        err = ctypes.get_errno()
        raise OpsError(
            f"renamex_np(RENAME_SWAP) failed ({err}: {os.strerror(err)}) "
            f"for {path_a!r} <-> {path_b!r}"
        )


def write_nvrm610_inplace(path: str, content: str, *, dry_run: bool = True) -> dict[str, Any]:
    """Write ``nvrm610.conf`` strictly IN PLACE so its hardlink inode is preserved.

    Opens the existing file with ``O_WRONLY | O_TRUNC`` (never rename/unlink) when
    it already exists, verifying the inode before and after match identically.
    """
    existed = os.path.exists(path)
    ino_before = os.stat(path).st_ino if existed else None
    nlink_before = os.stat(path).st_nlink if existed else None

    if dry_run:
        return {
            "path": path,
            "dry_run": True,
            "existed": existed,
            "inode_before": ino_before,
            "nlink_before": nlink_before,
            "bytes": len(content.encode("utf-8")),
            "inode_preserved": True if existed else None,
        }

    data = content.encode("utf-8")
    if existed:
        fd = os.open(path, os.O_WRONLY | os.O_TRUNC)
        try:
            os.write(fd, data)
            os.fsync(fd)
        finally:
            os.close(fd)
    else:
        os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
        try:
            os.write(fd, data)
            os.fsync(fd)
        finally:
            os.close(fd)

    st_after = os.stat(path)
    preserved = (ino_before == st_after.st_ino) if existed else True
    if existed and not preserved:
        raise OpsError(
            f"nvrm610.conf inode changed during write ({ino_before} -> {st_after.st_ino})"
        )
    return {
        "path": path,
        "dry_run": False,
        "existed": existed,
        "inode_before": ino_before,
        "inode_after": st_after.st_ino,
        "nlink_after": st_after.st_nlink,
        "bytes": len(data),
        "inode_preserved": preserved,
    }


def parse_kv_config(text: str) -> dict[str, str]:
    """Parse simple KEY=VALUE lines (ignoring comments and blank lines)."""
    out: dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        out[k.strip()] = v.strip()
    return out


# --------------------------------------------------------------------------- #
# app-profiles.conf validator (including <= 7-word comment linter)
# --------------------------------------------------------------------------- #

APP_PROFILE_MAX_LINE = 256
APP_PROFILE_MAX_COMMENT_WORDS = 7
APP_PROFILE_MAX_PROFILES = 16
APP_PROFILE_MAX_RULES = 32
APP_PROFILE_NAME_MAX = 48
APP_PROFILE_VALID_OPTS = frozenset({
    "unroll",
    "surface_commit_wait",
    "schedule_after_surface_writes",
    "ws_wait_internal",
    "surface_commit_wait_ms",
})


def _tokenize_profile_line(line: str) -> list[str] | None:
    tokens: list[str] = []
    i = 0
    n = len(line)
    while i < n:
        while i < n and line[i] in " \t\r":
            i += 1
        if i >= n:
            break
        if line[i] == '"':
            i += 1
            start = i
            while i < n and line[i] != '"':
                i += 1
            if i >= n:
                return None  # unterminated quote
            tokens.append(line[start:i])
            i += 1
            if i < n and line[i] not in " \t\r":
                return None
        else:
            start = i
            while i < n and line[i] not in " \t\r":
                i += 1
            tokens.append(line[start:i])
    return tokens


def lint_app_profiles_text(text: str) -> dict[str, Any]:
    """Lint ``app-profiles.conf`` for syntax validity and <=7-word comment safety.

    Legacy pre-fix NVMTL builds tokenized `#` comment lines through an 8-token
    buffer (`#` + 7 words); comments with >7 words caused the whole file to be
    rejected silently. This linter flags >7-word comments as well as malformed
    directives, unknown options, undefined profile references, and overflow.
    """
    errors: list[str] = []
    long_comments: list[dict[str, Any]] = []
    profiles: set[str] = set()
    rules: list[tuple[int, str, str | None]] = []

    for lineno, raw in enumerate(text.splitlines(), start=1):
        stripped = raw.strip()
        if not stripped:
            continue
        if stripped.startswith("#"):
            # Legacy tokenizer split `#` as token 0 and words as tokens 1..7.
            # Count whitespace-separated words after leading `#` characters.
            body = stripped.lstrip("#").strip()
            words = body.split() if body else []
            if len(words) > APP_PROFILE_MAX_COMMENT_WORDS:
                long_comments.append({
                    "line": lineno,
                    "word_count": len(words),
                    "limit": APP_PROFILE_MAX_COMMENT_WORDS,
                    "text": stripped[:100],
                })
            continue
        if len(raw) >= APP_PROFILE_MAX_LINE:
            errors.append(f"line {lineno}: directive exceeds {APP_PROFILE_MAX_LINE - 1} chars")
            continue
        toks = _tokenize_profile_line(raw)
        if toks is None:
            errors.append(f"line {lineno}: invalid quoting")
            continue
        if len(toks) > 8:
            errors.append(f"line {lineno}: exceeds 8 tokens ({len(toks)})")
            continue
        kind = toks[0]
        if kind == "profile":
            if len(toks) < 2 or not toks[1] or len(toks[1]) >= APP_PROFILE_NAME_MAX:
                errors.append(f"line {lineno}: invalid profile name")
                continue
            if toks[1] in profiles:
                errors.append(f"line {lineno}: duplicate profile {toks[1]!r}")
                continue
            for opt in toks[2:]:
                if "=" not in opt:
                    errors.append(f"line {lineno}: malformed option {opt!r}")
                    continue
                k, v = opt.split("=", 1)
                if k not in APP_PROFILE_VALID_OPTS:
                    errors.append(f"line {lineno}: unknown option {k!r}")
                    continue
                if k == "unroll":
                    if v not in ("0", "1", "on", "off", "true", "false", "yes", "no"):
                        errors.append(f"line {lineno}: invalid bool for {k}: {v!r}")
                elif k == "surface_commit_wait_ms":
                    if v not in ("inherit", "unset", "default", "-1") and not v.isdigit():
                        errors.append(f"line {lineno}: invalid ms for {k}: {v!r}")
                else:
                    if v not in (
                        "0", "1", "on", "off", "true", "false", "yes", "no",
                        "inherit", "unset", "default", "-1",
                    ):
                        errors.append(f"line {lineno}: invalid tristate for {k}: {v!r}")
            profiles.add(toks[1])
            if len(profiles) > APP_PROFILE_MAX_PROFILES:
                errors.append(f"line {lineno}: exceeds max {APP_PROFILE_MAX_PROFILES} profiles")
        elif kind == "app":
            if len(toks) != 3 or len(toks[1]) >= APP_PROFILE_NAME_MAX or len(toks[2]) >= APP_PROFILE_NAME_MAX:
                errors.append(f"line {lineno}: invalid app rule")
                continue
            rules.append((lineno, toks[1], toks[2]))
        elif kind == "deny":
            if len(toks) != 2 or len(toks[1]) >= APP_PROFILE_NAME_MAX:
                errors.append(f"line {lineno}: invalid deny rule")
                continue
            rules.append((lineno, toks[1], None))
        else:
            errors.append(f"line {lineno}: unknown directive {kind!r}")

    if len(rules) > APP_PROFILE_MAX_RULES:
        errors.append(f"rule count {len(rules)} exceeds max {APP_PROFILE_MAX_RULES}")
    for lineno, _app, prof in rules:
        if prof is not None and prof not in profiles:
            errors.append(f"line {lineno}: references undefined profile {prof!r}")

    return {
        "ok": len(errors) == 0 and len(long_comments) == 0,
        "syntax_ok": len(errors) == 0,
        "profiles": sorted(profiles),
        "rule_count": len(rules),
        "errors": errors,
        "long_comments": long_comments,
    }


def parse_ioreg_properties(text: str) -> dict[str, Any]:
    """Parse flat scalar properties from `ioreg -r -c <Class> -d 1` output."""
    props: dict[str, Any] = {}
    for line in text.splitlines():
        m = re.match(r'^\s*"([^"]+)"\s*=\s*(.+?)\s*$', line)
        if not m:
            continue
        key, raw_val = m.group(1), m.group(2)
        if raw_val == "Yes":
            props[key] = True
        elif raw_val == "No":
            props[key] = False
        elif raw_val.startswith('"') and raw_val.endswith('"'):
            props[key] = raw_val[1:-1]
        elif re.fullmatch(r"-?\d+", raw_val):
            props[key] = int(raw_val)
        else:
            props[key] = raw_val
    return props


def parse_kextstat(text: str) -> dict[str, dict[str, str]]:
    """Parse `kextstat` / `kmutil showloaded` rows keyed by CFBundleIdentifier."""
    out: dict[str, dict[str, str]] = {}
    pattern = re.compile(
        r"^\s*(\d+)\s+\d+\s+0x[0-9a-fA-F]+\s+0x[0-9a-fA-F]+\s+0x[0-9a-fA-F]+\s+"
        r"([A-Za-z0-9_.-]+)\s+\(([^)]+)\)\s+([0-9A-Fa-f-]+)"
    )
    for line in text.splitlines():
        m = pattern.match(line)
        if not m:
            continue
        index, bundle_id, version, uuid = m.groups()
        out[bundle_id] = {
            "index": index,
            "bundle_id": bundle_id,
            "version": version,
            "uuid": uuid.upper(),
            "short_uuid": uuid.upper().split("-")[0],
        }
    return out


def parse_auxkc_inspect(text: str) -> list[dict[str, str]]:
    """Parse `kmutil inspect --no-header -B <AuxKC>` rows."""
    kexts: list[dict[str, str]] = []
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("No variant") or stripped.startswith("Extension Information"):
            continue
        parts = stripped.split("\t")
        if len(parts) >= 3:
            kexts.append({
                "bundle_id": parts[0].strip(),
                "version": parts[1].strip(),
                "path": parts[2].strip(),
            })
        else:
            tokens = stripped.split()
            if len(tokens) >= 2 and "." in tokens[0]:
                kexts.append({
                    "bundle_id": tokens[0],
                    "version": tokens[1],
                    "path": tokens[2] if len(tokens) > 2 else "",
                })
    return kexts


def file_mode_str(st: os.stat_result) -> str:
    return f"{stat.S_IMODE(st.st_mode):04o}"


def use_color(stream=None) -> bool:
    s = stream or sys.stdout
    if os.environ.get("NO_COLOR"):
        return False
    return hasattr(s, "isatty") and s.isatty()


def format_status_badge(status: str, color: bool = False) -> str:
    if not color:
        return f"[{status:4s}]"
    codes = {"PASS": "\033[32m", "WARN": "\033[33m", "FAIL": "\033[31m"}
    reset = "\033[0m"
    return f"{codes.get(status, '')}[{status:4s}]{reset}"
