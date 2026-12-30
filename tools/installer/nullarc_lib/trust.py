# SPDX-License-Identifier: MIT
"""NMTrustList.kext generation and CDHash comparison.

Strict AMFI (NMTrust.kext) allows an image only when its 20-byte CDHash is in
the list carried by ``NMTrustList.kext``.  Whenever the installer replaces a
PhxGPU Mach-O image it must regenerate that list from the *exact* bytes it just
installed; otherwise the new plugin loads and AMFI kills it.

The heavy lifting (Mach-O CodeDirectory parsing and the ``plutil -lint`` of the
generated kext) lives in ``tools/security/gen-cdhash-manifest.py``; this module
either imports its parser (read-only audit) or invokes it as a subprocess
(generation), so there is one implementation of the CDHash rules.

Offline tests replace the generator through ``NMTRUST_GEN_BIN``.  The override
is a small executable that receives the same arguments and writes the kext.
"""

from __future__ import annotations

import importlib.util
import os
import plistlib
import subprocess
import sys
from typing import Iterable

from . import model

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
GEN_SCRIPT = os.path.join(REPO_ROOT, "tools", "security", "gen-cdhash-manifest.py")

# Keep this list in step with gen-cdhash-manifest.py TRUST_IMAGES: these are
# the images NMTrust must let through, relative to the resolved PhxGPU root.
TRUST_IMAGES = (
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
STRICT_TRUST_IMAGES = (
    "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
    "NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib",
    "NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib",
    "nvmtl/libphxvcnvt.dylib",
    "nvmtl/libnullarc_air_nir.dylib",
)


class TrustError(RuntimeError):
    pass


_GEN_MODULE = None


def _gen_module():
    """Import gen-cdhash-manifest.py (its ``main`` only runs under __main__)."""
    global _GEN_MODULE
    if _GEN_MODULE is None:
        spec = importlib.util.spec_from_file_location("nullarc_gen_cdhash", GEN_SCRIPT)
        if spec is None or spec.loader is None:
            raise TrustError("cannot load %s" % GEN_SCRIPT)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        _GEN_MODULE = module
    return _GEN_MODULE


def compute_cdhash(path: str) -> str | None:
    """20-byte CDHash (hex) of a signed Mach-O, or None when unsigned/unreadable."""
    try:
        parsed = _gen_module().parse_macho_codedirectory(path)
    except Exception:  # noqa: BLE001 - a broken image is data, not a crash
        return None
    if not parsed:
        return None
    return parsed[0]


def _gen_argv() -> list[str]:
    override = os.environ.get("NMTRUST_GEN_BIN")
    if override:
        return [override]
    return [sys.executable, GEN_SCRIPT]


def emit_trust_list(root: str, out_kext_dir: str, extra_binaries: Iterable[str] = (),
                    *, strict_standalone: bool = False) -> dict:
    """Generate ``<out_kext_dir>/Contents/Info.plist`` for the installed tree.

    ``root`` is the fake/live root, so a test root and a real Mac run the same
    path mapping.  Raises :class:`TrustError` on any generator failure: a stale
    allow-list under strict AMFI is a hard failure, never a warning.
    """
    argv = _gen_argv() + ["--root", root or "/", "--emit-trust-list-kext", out_kext_dir]
    if strict_standalone:
        argv.append("--strict-standalone")
    for path in extra_binaries:
        argv += ["--extra-binary", path]
    try:
        proc = subprocess.run(argv, capture_output=True, text=True, timeout=300)
    except (OSError, subprocess.SubprocessError) as exc:
        raise TrustError("cannot run the CDHash generator: %s" % exc) from exc
    if proc.returncode != 0:
        raise TrustError((proc.stderr or proc.stdout).strip() or
                         "gen-cdhash-manifest exited %d" % proc.returncode)
    info = os.path.join(out_kext_dir, "Contents", "Info.plist")
    if not os.path.isfile(info):
        raise TrustError("the CDHash generator did not write %s" % info)
    return {"path": out_kext_dir, "info_plist": info,
            "stdout": (proc.stdout or "").strip()}


def list_info_path(root: str) -> str:
    return os.path.join(model.rooted(root, model.NMTRUST_LIST_KEXT), "Contents/Info.plist")


def read_trust_cdhashes(info_path: str) -> list[str]:
    try:
        with open(info_path, "rb") as fh:
            data = plistlib.load(fh)
    except (OSError, plistlib.InvalidFileException):
        return []
    personality = (data.get("IOKitPersonalities") or {}).get("NMTrustList") or {}
    values = personality.get("NMTrustCDHashes") or []
    out: list[str] = []
    for value in values:
        if isinstance(value, (bytes, bytearray)):
            out.append(bytes(value).hex())
        elif isinstance(value, str):
            out.append(value.lower())
    return out


def list_bundle_id(info_path: str) -> str:
    try:
        with open(info_path, "rb") as fh:
            data = plistlib.load(fh)
    except (OSError, plistlib.InvalidFileException):
        return ""
    return str(data.get("CFBundleIdentifier") or "")


def _ota_cdhashes(manifest_path: str | None) -> set[str]:
    if not manifest_path or not os.path.isfile(manifest_path):
        return set()
    import json
    try:
        with open(manifest_path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError):
        return set()
    out: set[str] = set()
    for entry in data.get("entries", []):
        value = entry.get("cdhash")
        if value:
            out.add(value.lower())
    return out


def trust_status(root: str, *, ota_manifest: str | None = None) -> dict:
    """Compare NMTrustList.kext against the actual Mach-Os under PhxGPU."""
    info = list_info_path(root)
    present = os.path.isfile(info)
    gpu = model.rooted(root, model.PHXGPU)
    report: dict = {
        "list_kext": model.NMTRUST_LIST_KEXT,
        "info_plist": info,
        "present": present,
        "bundle_id": list_bundle_id(info) if present else "",
        "cdhashes": [],
        "images": [],
        "absent": [],
        "unreadable": [],
        "missing": [],
        "extra": [],
        "stale": [],
        "ok": None,
    }
    if not present:
        return report
    listed = read_trust_cdhashes(info)
    report["cdhashes"] = sorted(listed)
    actual: set[str] = set()
    for rel in TRUST_IMAGES:
        path = os.path.join(gpu, rel)
        if not os.path.lexists(path):
            report["absent"].append(rel)
            continue
        cdhash = compute_cdhash(path)
        if not cdhash:
            report["unreadable"].append(rel)
            continue
        report["images"].append({"path": rel, "cdhash": cdhash})
        actual.add(cdhash)
    listed_set = set(cdhash.lower() for cdhash in listed)
    backup = _ota_cdhashes(ota_manifest)
    report["missing"] = sorted(actual - listed_set)
    report["extra"] = sorted(listed_set - actual)
    # A hash that was correct when the OTA snapshot was taken but no longer
    # matches any live image is *stale*, not merely extra.
    report["stale"] = sorted((listed_set & backup) - actual)
    report["ok"] = (not report["missing"] and not report["extra"]
                    and not report["unreadable"])
    return report
