# SPDX-License-Identifier: MIT
"""Guided onboarding operations for `nullarc-ctl`:

- ``preflight``: 100% read-only compatibility / SIP / AMFI / EFI readiness check
- ``oc-patch``: safe OpenCore ``config.plist`` + kext staging patch (--dry-run default)
- ``setup``: end-to-end guided install/upgrade workflow (--dry-run default)

Every mutating path defaults strictly to ``--dry-run`` (zero disk mutations)
and requires an explicit ``--apply``. ``oc-patch`` fails closed when
``Lilu.kext`` is absent, validates the patched plist with ``plutil -lint`` and
``ocvalidate`` (when available) before atomically replacing ``config.plist``,
and preserves all unrelated user kexts, SMBIOS, ACPI, and NVRAM settings.
"""

from __future__ import annotations

import copy
import difflib
import json
import os
import pathlib
import plistlib
import re
import shutil
import stat
import sys
import tempfile
from typing import Any, Sequence

from . import common
from . import inspect_ops
from . import lifecycle_ops
from . import mutate_ops

# --------------------------------------------------------------------------- #
# Constants
# --------------------------------------------------------------------------- #

SUPPORTED_GPU_PCI_IDS: tuple[str, ...] = (
    "1002:15bf",
    "1002:1900",
    "1002:150e",
    "1002:1586",
)

MIN_MACOS_MAJOR = 26
MIN_FREE_BYTES = 1 * 1024**3
RECOMMENDED_FREE_BYTES = 4 * 1024**3

NV_GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
MINIMAL_SIP_VALUE = 0x803
MINIMAL_SIP_BYTES = bytes.fromhex("03080000")
SMC_KEXT_NAME = "SMCPhxSensor.kext"
REQUIRED_EFI_KEXTS: tuple[str, ...] = (
    "PhxBringup.kext",
    "NMTrust.kext",
    SMC_KEXT_NAME,
)
OPTIONAL_EFI_KEXTS: tuple[str, ...] = ("PhxCPPC.kext",)
PHXBRINGUP_MIN_KERNEL = "25.0.0"
LEGACY_BOOT_ARG_HAZARDS: tuple[str, ...] = (
    "amfi=0x80",
    "amfi_get_out_of_my_way=0x1",
    "amfi_get_out_of_my_way=1",
    "-amfipassbeta",
    "phxdebug=1",
)
REQUIRED_BOOT_ARGS: tuple[str, ...] = ("phx780m=1", "phx_uma_vram=2")

MANIFEST_REQUIRED_PATHS: tuple[str, ...] = (
    "PhxGPU/NVMTLDriver.bundle",
    "PhxGPU/nvmtl",
    "EFI/OC/Kexts/PhxBringup.kext",
    "EFI/OC/Kexts/NMTrust.kext",
    f"EFI/OC/Kexts/{SMC_KEXT_NAME}",
)

_GIB = float(1024**3)


# --------------------------------------------------------------------------- #
# Small helpers
# --------------------------------------------------------------------------- #

def _check(
    name: str,
    status: str,
    summary: str,
    *,
    remediation: str | None = None,
    blocking: bool = False,
    details: dict[str, Any] | None = None,
) -> common.CheckResult:
    data = dict(details or {})
    data["blocking"] = blocking
    if remediation:
        data["remediation"] = remediation
    return common.CheckResult(name, status, summary, data)


def _normalize_pci_id(raw: str) -> str:
    cleaned = raw.strip().lower().replace("0x", "")
    if ":" not in cleaned:
        return cleaned
    vendor, device = cleaned.split(":", 1)
    return f"{vendor.zfill(4)}:{device.zfill(4)}"


def _parse_csr_active_config(raw: str | None) -> int | None:
    if not raw:
        return None
    text = raw.strip()
    if "csr-active-config" in text:
        text = text.split("csr-active-config", 1)[1].strip()
    if not text:
        return None
    m = re.search(r"0x([0-9a-fA-F]+)", text)
    if m:
        return int(m.group(1), 16)
    m = re.fullmatch(r"([0-9a-fA-F]{8})", text)
    if m:
        # nvram prints the 4-byte data blob little-endian (03080000 -> 0x803)
        return int.from_bytes(bytes.fromhex(m.group(1)), "little")
    m = re.fullmatch(r"([0-9a-fA-F]{1,4})", text)
    if m:
        return int(m.group(1), 16)
    return None


def _detect_gpu_pci_ids(runner: common.CommandRunner) -> list[str]:
    ids: set[str] = set()
    res = runner.run(
        [common.tool_bin("IOREG", "/usr/sbin/ioreg"), "-l", "-w0", "-r", "-c", "IOPCIDevice"], timeout=20
    )
    if res.rc == 0 and res.stdout:
        for block in re.split(r"(?=\+-o )", res.stdout):
            mv = re.search(r'"vendor-id"\s*=\s*<([0-9a-fA-F]+)>', block)
            md = re.search(r'"device-id"\s*=\s*<([0-9a-fA-F]+)>', block)
            if not (mv and md):
                continue
            try:
                vb = bytes.fromhex(mv.group(1))[:4].ljust(4, b"\x00")
                db = bytes.fromhex(md.group(1))[:4].ljust(4, b"\x00")
            except ValueError:
                continue
            vendor = int.from_bytes(vb, "little")
            device = int.from_bytes(db, "little")
            ids.add(f"{vendor:04x}:{device:04x}")
    if not ids:
        sp = runner.run([common.tool_bin("SYSTEM_PROFILER", "/usr/sbin/system_profiler"), "SPDisplaysDataType"], timeout=30)
        if sp.rc == 0 and sp.stdout:
            for m in re.finditer(
                r"Vendor ID:\s*0x([0-9a-fA-F]+)[\s\S]{0,400}?Device ID:\s*0x([0-9a-fA-F]+)",
                sp.stdout,
            ):
                ids.add(f"{int(m.group(1), 16):04x}:{int(m.group(2), 16):04x}")
    return sorted(ids)


def _resolve_probes(
    runner: common.CommandRunner,
    probes: dict[str, Any] | None,
) -> dict[str, Any]:
    out = dict(probes or {})
    if "os_info" not in out:
        out["os_info"] = inspect_ops.read_os_info(runner)
    if "gpu_pci_ids" not in out:
        out["gpu_pci_ids"] = _detect_gpu_pci_ids(runner)
    if "boot_args" not in out:
        args, source = inspect_ops.read_boot_args(runner)
        out["boot_args"] = args
        out.setdefault("boot_args_source", source)
    out.setdefault("boot_args_source", "explicit")
    if "sip_status" not in out:
        out["sip_status"] = runner.run([common.tool_bin("CSRUTIL", "/usr/bin/csrutil"), "status"], timeout=10).stdout
    if "csr_active_config_int" not in out:
        if "csr_active_config_raw" in out:
            out["csr_active_config_int"] = _parse_csr_active_config(out["csr_active_config_raw"])
        else:
            res = runner.run([common.tool_bin("NVRAM", "/usr/sbin/nvram"), "csr-active-config"], timeout=10)
            raw = res.stdout if res.rc == 0 else ""
            out["csr_active_config_raw"] = raw
            out["csr_active_config_int"] = _parse_csr_active_config(raw)
    if "disk_free_bytes" not in out:
        try:
            out["disk_free_bytes"] = shutil.disk_usage(runner.root or "/").free
        except OSError:
            out["disk_free_bytes"] = None
    if "phxgpu_present" not in out:
        gpu_root = runner.path(common.PHXGPU_ROOT)
        bundle = os.path.isdir(os.path.join(gpu_root, "NVMTLDriver.bundle"))
        nvmtl = os.path.isdir(os.path.join(gpu_root, "nvmtl"))
        out["phxgpu_present"] = bool(bundle and nvmtl)
        out["phxgpu_partial"] = bool(bundle or nvmtl or os.path.isdir(gpu_root))
    out.setdefault("phxgpu_partial", False)
    if "auxkc_bundle_ids" not in out:
        auxkc_path = runner.path(common.AUXKC_PATH)
        if os.path.isfile(auxkc_path):
            res = runner.run(
                [common.tool_bin("KMUTIL", "/usr/bin/kmutil"), "inspect", "-a", "x86_64", "-A", auxkc_path],
                timeout=20,
            )
            out["auxkc_bundle_ids"] = (
                [row["bundle_id"] for row in common.parse_auxkc_inspect(res.stdout)]
                if res.rc == 0
                else None
            )
        else:
            out["auxkc_bundle_ids"] = None
    return out


# --------------------------------------------------------------------------- #
# OpenCore config analysis helpers (shared by preflight + oc-patch)
# --------------------------------------------------------------------------- #

def _kext_bundle_path(entry: Any) -> str:
    if isinstance(entry, dict):
        val = entry.get("BundlePath")
        if isinstance(val, str):
            return val
    return ""


def _find_kext_entries(entries: Sequence[Any], name: str) -> list[int]:
    target = name.lower()
    return [i for i, e in enumerate(entries) if _kext_bundle_path(e).lower() == target]


def _is_amfipass_entry(entry: Any) -> bool:
    if not isinstance(entry, dict):
        return False
    bundle_path = str(entry.get("BundlePath", "")).lower()
    bundle_id = str(entry.get("BundleIdentifier", "")).lower()
    return "amfipass" in bundle_path or "amfipass" in bundle_id


def _boot_arg_hazards(tokens: Sequence[str]) -> list[str]:
    hazards: list[str] = []
    for tok in tokens:
        if tok in ("amfi=0x80", "-amfipassbeta", "phxdebug=1"):
            hazards.append(tok)
        elif tok.startswith("amfi_get_out_of_my_way="):
            hazards.append(tok)
    return hazards


def _missing_required_boot_args(tokens: Sequence[str]) -> list[str]:
    return [tok for tok in REQUIRED_BOOT_ARGS if tok not in tokens]


def _patch_boot_args(raw: str, *, keep_phxdebug: bool = False) -> tuple[str, list[str]]:
    tokens = raw.split()
    removed: list[str] = []
    out: list[str] = []
    have_phx780m = False
    have_uma = False
    for tok in tokens:
        if tok == "amfi=0x80" or tok == "-amfipassbeta":
            removed.append(tok)
            continue
        if tok.startswith("amfi_get_out_of_my_way="):
            removed.append(tok)
            continue
        if tok == "phxdebug=1" and not keep_phxdebug:
            removed.append(tok)
            continue
        if tok.startswith("phx780m="):
            if tok != "phx780m=1":
                removed.append(tok)
            if not have_phx780m:
                out.append("phx780m=1")
                have_phx780m = True
            continue
        if tok.startswith("phx_uma_vram="):
            if tok != "phx_uma_vram=2":
                removed.append(tok)
            if not have_uma:
                out.append("phx_uma_vram=2")
                have_uma = True
            continue
        out.append(tok)
    if not have_phx780m:
        out.append("phx780m=1")
    if not have_uma:
        out.append("phx_uma_vram=2")
    return " ".join(out), removed


def _analyze_oc_config(data: dict[str, Any]) -> dict[str, Any]:
    kernel = data.get("Kernel") if isinstance(data.get("Kernel"), dict) else {}
    add = kernel.get("Add") if isinstance(kernel.get("Add"), list) else []
    lilu_idx = _find_kext_entries(add, "Lilu.kext")
    nmtrust_idxs = _find_kext_entries(add, "NMTrust.kext")
    nmtrust_after_lilu = (
        len(lilu_idx) == 1
        and len(nmtrust_idxs) == 1
        and nmtrust_idxs[0] == lilu_idx[0] + 1
        and bool(add[nmtrust_idxs[0]].get("Enabled"))
    )
    nmtrust_any_enabled = any(
        bool(add[i].get("Enabled")) for i in nmtrust_idxs if isinstance(add[i], dict)
    )
    phxbringup_idxs = _find_kext_entries(add, "PhxBringup.kext")
    phxbringup_ok = any(
        bool(add[i].get("Enabled"))
        and add[i].get("MinKernel") == PHXBRINGUP_MIN_KERNEL
        for i in phxbringup_idxs
        if isinstance(add[i], dict)
    )
    smc_idxs = _find_kext_entries(add, SMC_KEXT_NAME)
    smc_ok = any(bool(add[i].get("Enabled")) for i in smc_idxs if isinstance(add[i], dict))
    amfipass_enabled = [
        _kext_bundle_path(e) for e in add if _is_amfipass_entry(e) and bool(e.get("Enabled"))
    ]

    nvram = data.get("NVRAM") if isinstance(data.get("NVRAM"), dict) else {}
    add_nv = nvram.get("Add") if isinstance(nvram.get("Add"), dict) else {}
    guid_add = add_nv.get(NV_GUID) if isinstance(add_nv.get(NV_GUID), dict) else {}
    del_nv = nvram.get("Delete") if isinstance(nvram.get("Delete"), dict) else {}
    guid_del = del_nv.get(NV_GUID) if isinstance(del_nv.get(NV_GUID), list) else []

    boot_args = guid_add.get("boot-args")
    boot_args_str = boot_args if isinstance(boot_args, str) else ""
    csr_raw = guid_add.get("csr-active-config")
    csr_bytes = bytes(csr_raw) if isinstance(csr_raw, (bytes, bytearray)) else None

    misc = data.get("Misc") if isinstance(data.get("Misc"), dict) else {}
    security = misc.get("Security") if isinstance(misc.get("Security"), dict) else {}
    secure_boot = security.get("SecureBootModel")

    tokens = boot_args_str.split()
    return {
        "lilu_present": bool(lilu_idx),
        "lilu_index": lilu_idx[0] if lilu_idx else None,
        "nmtrust_entries": nmtrust_idxs,
        "nmtrust_enabled": nmtrust_any_enabled,
        "nmtrust_after_lilu": nmtrust_after_lilu,
        "phxbringup_entries": phxbringup_idxs,
        "phxbringup_ok": phxbringup_ok,
        "smc_entries": smc_idxs,
        "smc_ok": smc_ok,
        "amfipass_enabled": amfipass_enabled,
        "boot_args": boot_args_str,
        "boot_arg_hazards": _boot_arg_hazards(tokens),
        "boot_args_missing_required": _missing_required_boot_args(tokens),
        "csr_active_config_hex": csr_bytes.hex() if csr_bytes is not None else None,
        "csr_active_config_ok": csr_bytes == MINIMAL_SIP_BYTES,
        "nvram_delete": list(guid_del),
        "nvram_delete_ok": "boot-args" in guid_del and "csr-active-config" in guid_del,
        "secure_boot_model": secure_boot,
        "secure_boot_ok": secure_boot == "Disabled",
    }


# --------------------------------------------------------------------------- #
# preflight (100% read-only)
# --------------------------------------------------------------------------- #

def run_preflight(
    runner: common.CommandRunner,
    *,
    release_dir: str | None = None,
    efi_root: str | None = None,
    probes: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Run the read-only onboarding compatibility checklist."""
    p = _resolve_probes(runner, probes)
    checks: list[common.CheckResult] = []

    # 1. macOS version
    os_info = p.get("os_info") or {}
    ver = str(os_info.get("product_version") or "")
    build = str(os_info.get("build_version") or "")
    m = re.match(r"^(\d+)", ver)
    if not m:
        checks.append(_check(
            "macos_version", "WARN", "unable to determine macOS version",
            remediation="Run `sw_vers -productVersion` and verify macOS Tahoe 26.x",
        ))
    else:
        major = int(m.group(1))
        if major >= MIN_MACOS_MAJOR:
            checks.append(_check(
                "macos_version", "PASS", f"macOS {ver} ({build})",
                details={"product_version": ver, "build_version": build},
            ))
        else:
            checks.append(_check(
                "macos_version", "FAIL",
                f"macOS {ver} is older than Tahoe 26.x (found major {major})",
                remediation="Update to macOS Tahoe 26.x before installing NullArc",
                blocking=True,
            ))

    # 2. Architecture
    arch = str(os_info.get("arch") or "")
    if arch == "x86_64":
        checks.append(_check("architecture", "PASS", "x86_64"))
    else:
        checks.append(_check(
            "architecture", "FAIL",
            f"unsupported architecture {arch!r} (x86_64 required)",
            remediation="Use an x86_64 Hackintosh host booted via OpenCore",
            blocking=True,
        ))

    # 3. GPU PCI ID
    raw_ids = p.get("gpu_pci_ids") or []
    gpu_ids = sorted({_normalize_pci_id(str(x)) for x in raw_ids})
    supported = [g for g in gpu_ids if g in SUPPORTED_GPU_PCI_IDS]
    if supported:
        checks.append(_check(
            "gpu", "PASS", f"supported GPU PCI ID: {', '.join(supported)}",
            details={"detected": gpu_ids, "supported": supported},
        ))
    elif gpu_ids:
        checks.append(_check(
            "gpu", "FAIL",
            f"no supported RDNA 3 GPU found (detected: {', '.join(gpu_ids)})",
            remediation="Supported PCI IDs: 1002:15bf, 1002:1900, 1002:150e, 1002:1586 (see docs/HCL.md)",
            blocking=True, details={"detected": gpu_ids},
        ))
    else:
        checks.append(_check(
            "gpu", "FAIL", "no AMD PCI GPU detected",
            remediation="Supported PCI IDs: 1002:15bf, 1002:1900, 1002:150e, 1002:1586 (see docs/HCL.md)",
            blocking=True, details={"detected": []},
        ))

    # 4. SIP / csr-active-config
    csr_int = p.get("csr_active_config_int")
    csrutil = str(p.get("sip_status") or "")
    oc_remediation = "sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run  # then --apply"
    if csr_int == MINIMAL_SIP_VALUE:
        checks.append(_check(
            "sip", "PASS", "csr-active-config=0x803 (minimal runtime SIP)",
            details={"csr_active_config": hex(csr_int)},
        ))
    elif csr_int is not None:
        checks.append(_check(
            "sip", "WARN",
            f"csr-active-config=0x{csr_int:x} (expected 0x803 / 03080000)",
            remediation=oc_remediation,
            details={"csr_active_config": hex(csr_int)},
        ))
    elif "disabled" in csrutil.lower():
        checks.append(_check(
            "sip", "WARN", "SIP appears fully disabled; NullArc targets minimal runtime SIP 0x803",
            remediation=oc_remediation, details={"sip_status": csrutil.strip()},
        ))
    elif "enabled" in csrutil.lower():
        checks.append(_check(
            "sip", "WARN",
            "SIP appears fully enabled; NullArc requires minimal SIP 0x803 (csr-active-config 03080000)",
            remediation=oc_remediation, details={"sip_status": csrutil.strip()},
        ))
    else:
        checks.append(_check(
            "sip", "WARN", "unable to determine SIP / csr-active-config state",
            remediation=oc_remediation, details={"sip_status": csrutil.strip()},
        ))

    # 5. Live AMFI / legacy boot-args hazards
    boot_args = str(p.get("boot_args") or "")
    tokens = boot_args.split()
    hazards = _boot_arg_hazards(tokens)
    missing_req = _missing_required_boot_args(tokens)
    amfipass_live = os.path.exists(runner.path("/Library/Extensions/AMFIPass.kext"))
    if amfipass_live:
        hazards = [*hazards, "AMFIPass.kext in /Library/Extensions"]
    if hazards:
        checks.append(_check(
            "amfi_boot_args", "WARN",
            f"legacy AMFI hazard(s): {'; '.join(hazards)}",
            remediation=oc_remediation,
            details={"hazards": hazards, "boot_args": boot_args},
        ))
    elif not boot_args:
        checks.append(_check(
            "amfi_boot_args", "WARN", "live boot-args unavailable (nvram / sysctl)",
            remediation="Run with sudo, or inspect OpenCore config.plist via `preflight --efi /Volumes/EFI`",
        ))
    elif missing_req:
        checks.append(_check(
            "amfi_boot_args", "WARN",
            f"missing required boot-args: {' '.join(missing_req)}",
            remediation=oc_remediation,
            details={"missing_required": missing_req, "boot_args": boot_args},
        ))
    else:
        checks.append(_check(
            "amfi_boot_args", "PASS",
            f"boot-args clean ({len(tokens)} args, strict AMFI, no phxdebug=1)",
            details={"boot_args": boot_args},
        ))

    # 6. Disk space
    free = p.get("disk_free_bytes")
    if free is None:
        checks.append(_check(
            "disk_space", "WARN", "unable to determine free disk space",
            remediation="Verify at least 4 GiB free on the boot volume",
        ))
    elif free < MIN_FREE_BYTES:
        checks.append(_check(
            "disk_space", "FAIL",
            f"only {free / _GIB:.1f} GiB free (< 1.0 GiB required)",
            remediation="Free at least 4 GiB on the boot volume and retry",
            blocking=True, details={"free_bytes": int(free)},
        ))
    elif free < RECOMMENDED_FREE_BYTES:
        checks.append(_check(
            "disk_space", "WARN",
            f"{free / _GIB:.1f} GiB free (4 GiB recommended)",
            remediation="Free at least 4 GiB on the boot volume",
            details={"free_bytes": int(free)},
        ))
    else:
        checks.append(_check(
            "disk_space", "PASS", f"{free / _GIB:.1f} GiB free",
            details={"free_bytes": int(free)},
        ))

    # 7. Existing CoreTypes/PhxGPU + NMTrustList state
    phxgpu_present = bool(p.get("phxgpu_present"))
    phxgpu_partial = bool(p.get("phxgpu_partial"))
    trust_present = os.path.isfile(runner.path(common.NMTRUST_LIST_KEXT + "/Contents/Info.plist"))
    setup_remediation = "sudo ./nullarc-ctl setup --release-dir . --dry-run  # then --apply"
    if phxgpu_present and trust_present:
        checks.append(_check(
            "phxgpu_state", "PASS", "CoreTypes/PhxGPU and NMTrustList.kext present",
            details={"phxgpu_present": True, "nmtrust_list_present": True},
        ))
    elif not phxgpu_present and not phxgpu_partial:
        checks.append(_check(
            "phxgpu_state", "WARN", "PhxGPU not installed yet (fresh install)",
            remediation=setup_remediation,
            details={"phxgpu_present": False, "nmtrust_list_present": trust_present},
        ))
    else:
        checks.append(_check(
            "phxgpu_state", "WARN",
            f"partial installation / drift (PhxGPU={phxgpu_present}, NMTrustList={trust_present})",
            remediation="sudo ./nullarc-ctl setup --release-dir . --apply (or `repatch` after a macOS update)",
            details={"phxgpu_present": phxgpu_present, "nmtrust_list_present": trust_present},
        ))

    # 8. AuxKC state
    auxkc_ids = p.get("auxkc_bundle_ids")
    if auxkc_ids is None:
        checks.append(_check(
            "auxkc_state", "WARN", "AuxKC not found (setup will rebuild it)",
            remediation=setup_remediation,
        ))
    else:
        present_ids = set(auxkc_ids)
        missing_aux = [bid for bid in common.REQUIRED_AUXKC_KEXTS if bid not in present_ids]
        nullarc_bids = {"com.luuumi.PhxAccel", "com.nullarc.NMTrustList"}
        if not missing_aux:
            checks.append(_check(
                "auxkc_state", "PASS",
                f"AuxKC contains all 5 required kexts ({len(present_ids)} total)",
                details={"bundle_ids": sorted(present_ids)},
            ))
        elif set(missing_aux) <= nullarc_bids:
            checks.append(_check(
                "auxkc_state", "WARN",
                f"AuxKC missing NullArc kext(s): {', '.join(missing_aux)} (setup will rebuild preserving existing kexts)",
                remediation=setup_remediation,
                details={"missing": missing_aux},
            ))
        else:
            checks.append(_check(
                "auxkc_state", "WARN",
                f"AuxKC missing required kext(s): {', '.join(missing_aux)}",
                remediation="sudo ./nullarc-ctl trust-sync --apply  # 5-kext guard requires every bundle on disk",
                details={"missing": missing_aux},
            ))

    # 9. Sealed startup-config boot_args_sha256 drift
    seal_configs: list[dict[str, Any]] = []
    for sys_path in common.STARTUP_CONFIGS:
        cfg_path = runner.path(sys_path)
        if not os.path.isfile(cfg_path):
            continue
        name = os.path.basename(sys_path)
        try:
            cfg_data = json.loads(pathlib.Path(cfg_path).read_text(encoding="utf-8"))
            seal_configs.append({
                "config": name,
                "sealed_sha256": (cfg_data.get("sealed_contract") or {}).get("boot_args_sha256"),
                "expect_build": cfg_data.get("expect_build"),
            })
        except (OSError, ValueError) as exc:
            seal_configs.append({"config": name, "error": str(exc)})
    if not seal_configs:
        checks.append(_check(
            "boot_args_seal", "WARN",
            "no phx-v2 startup configs present (optional; only needed with the phx-v2 startup gate)",
            details={"configs": []},
        ))
    else:
        live_sha = common.sha256_text(common.canonical_boot_args(boot_args)) if boot_args else None
        mismatched = [
            c["config"] for c in seal_configs
            if live_sha and c.get("sealed_sha256") and c["sealed_sha256"] != live_sha
        ]
        if live_sha is None:
            checks.append(_check(
                "boot_args_seal", "WARN", "cannot verify boot_args_sha256 (live boot-args unavailable)",
                details={"configs": seal_configs},
            ))
        elif mismatched:
            checks.append(_check(
                "boot_args_seal", "WARN",
                f"boot_args_sha256 drift in {', '.join(mismatched)} (can trigger hidpi-contract-digest-mismatch)",
                remediation="sudo ./nullarc-ctl reseal --apply  # or `setup --efi /Volumes/EFI --apply`",
                details={"configs": seal_configs, "live_sha256": live_sha},
            ))
        else:
            checks.append(_check(
                "boot_args_seal", "PASS",
                f"boot_args_sha256 sealed across {len(seal_configs)} config(s)",
                details={"configs": seal_configs},
            ))

    # 10. OpenCore EFI readiness
    efi_info: dict[str, Any] | None = None
    if efi_root:
        efi_abs = os.path.abspath(efi_root)
        config_path = os.path.join(efi_abs, "EFI", "OC", "config.plist")
        if not os.path.isfile(config_path):
            checks.append(_check(
                "efi_config", "FAIL", f"EFI/OC/config.plist not found under {efi_abs}",
                remediation="Mount your EFI partition and pass `--efi /Volumes/EFI`",
                blocking=True, details={"config_path": config_path},
            ))
        else:
            try:
                with open(config_path, "rb") as fh:
                    data = plistlib.load(fh)
                if not isinstance(data, dict):
                    raise ValueError("config.plist root is not a dictionary")
            except Exception as exc:
                checks.append(_check(
                    "efi_config", "FAIL", f"cannot parse {config_path}: {exc}",
                    remediation="Restore a known-good OpenCore config.plist backup",
                    blocking=True, details={"config_path": config_path},
                ))
            else:
                efi_info = _analyze_oc_config(data)
                efi_info["config_path"] = config_path
                checks.append(_check(
                    "efi_config", "PASS", f"parsed {config_path}",
                    details={"config_path": config_path},
                ))
                efi_oc_remediation = (
                    f"sudo ./nullarc-ctl oc-patch --efi {efi_abs} --release-dir . --dry-run  # then --apply"
                )
                if not efi_info["lilu_present"]:
                    checks.append(_check(
                        "efi_kernel_add", "FAIL",
                        "Lilu.kext missing from Kernel -> Add (required for NMTrust.kext ordering)",
                        remediation="Add Lilu.kext to OpenCore first, then re-run oc-patch",
                        blocking=True,
                    ))
                else:
                    issues: list[str] = []
                    if not efi_info["nmtrust_after_lilu"]:
                        issues.append("NMTrust.kext not enabled immediately after Lilu.kext")
                    if not efi_info["phxbringup_ok"]:
                        issues.append(f"PhxBringup.kext not enabled with MinKernel {PHXBRINGUP_MIN_KERNEL}")
                    if not efi_info["smc_ok"]:
                        issues.append(f"{SMC_KEXT_NAME} not enabled")
                    if efi_info["amfipass_enabled"]:
                        issues.append(f"AMFIPass enabled ({', '.join(efi_info['amfipass_enabled'])})")
                    if issues:
                        checks.append(_check(
                            "efi_kernel_add", "WARN", "; ".join(issues),
                            remediation=efi_oc_remediation,
                        ))
                    else:
                        checks.append(_check(
                            "efi_kernel_add", "PASS",
                            "Lilu -> NMTrust ordering, PhxBringup MinKernel 25.0.0, sensor kext, no AMFIPass",
                        ))

                efi_hazards = efi_info["boot_arg_hazards"]
                efi_missing = efi_info["boot_args_missing_required"]
                if efi_hazards or efi_missing:
                    parts = []
                    if efi_hazards:
                        parts.append(f"hazards: {' '.join(efi_hazards)}")
                    if efi_missing:
                        parts.append(f"missing: {' '.join(efi_missing)}")
                    checks.append(_check(
                        "efi_boot_args", "WARN", "; ".join(parts),
                        remediation=efi_oc_remediation,
                        details={"boot_args": efi_info["boot_args"]},
                    ))
                else:
                    checks.append(_check(
                        "efi_boot_args", "PASS", "boot-args clean (strict AMFI, no phxdebug=1)",
                        details={"boot_args": efi_info["boot_args"]},
                    ))

                nvram_issues: list[str] = []
                if not efi_info["csr_active_config_ok"]:
                    nvram_issues.append("csr-active-config != 03080000 (0x803)")
                if not efi_info["nvram_delete_ok"]:
                    nvram_issues.append("NVRAM -> Delete missing boot-args and/or csr-active-config")
                if nvram_issues:
                    checks.append(_check(
                        "efi_nvram", "WARN", "; ".join(nvram_issues),
                        remediation=efi_oc_remediation,
                    ))
                else:
                    checks.append(_check(
                        "efi_nvram", "PASS", "csr-active-config=03080000 and NVRAM -> Delete armed",
                    ))

                if efi_info["secure_boot_ok"]:
                    checks.append(_check("efi_secure_boot", "PASS", "SecureBootModel=Disabled"))
                else:
                    checks.append(_check(
                        "efi_secure_boot", "WARN",
                        f"SecureBootModel={efi_info['secure_boot_model']!r} (expected 'Disabled')",
                        remediation=efi_oc_remediation,
                    ))
    else:
        checks.append(_check(
            "efi_config", "WARN", "OpenCore EFI not inspected (pass --efi /Volumes/EFI)",
            remediation="sudo ./nullarc-ctl preflight --efi /Volumes/EFI",
        ))

    # 11. Release directory integrity
    release_info: dict[str, Any] | None = None
    if release_dir:
        rel_abs = os.path.abspath(release_dir)
        try:
            release_info = common.verify_manifest_txt(rel_abs)
            missing_paths = [
                rel for rel in MANIFEST_REQUIRED_PATHS if not os.path.exists(os.path.join(rel_abs, rel))
            ]
            if missing_paths:
                raise common.OpsError(
                    "release directory missing required component(s): " + ", ".join(missing_paths)
                )
            checks.append(_check(
                "release", "PASS",
                f"MANIFEST.txt verified ({release_info['verified_count']} files)",
                details={"release_dir": rel_abs, "verified_count": release_info["verified_count"]},
            ))
        except common.OpsError as exc:
            checks.append(_check(
                "release", "FAIL", f"release verification failed: {exc}",
                remediation="Re-download the release tarball and verify SHA256SUMS.txt",
                blocking=True, details={"release_dir": rel_abs},
            ))
    else:
        checks.append(_check(
            "release", "WARN", "release directory not specified (pass --release-dir .)",
            remediation="cd into the extracted release folder and pass --release-dir .",
        ))

    counts = {
        "PASS": sum(1 for c in checks if c.status == "PASS"),
        "WARN": sum(1 for c in checks if c.status == "WARN"),
        "FAIL": sum(1 for c in checks if c.status == "FAIL"),
    }
    blocking_failures = [
        c.name for c in checks if c.status == "FAIL" and c.details.get("blocking")
    ]
    remediations = [
        {"check": c.name, "status": c.status, "command": c.details["remediation"]}
        for c in checks
        if c.status in ("WARN", "FAIL") and c.details.get("remediation")
    ]
    return {
        "command": "preflight",
        "timestamp_utc": common.utc_now_iso(),
        "os": os_info,
        "ready": counts["FAIL"] == 0,
        "blocking_failures": blocking_failures,
        "counts": counts,
        "checks": [c.to_dict() for c in checks],
        "remediations": remediations,
        "release": release_info,
        "efi": efi_info,
    }


def format_preflight_text(report: dict[str, Any], *, color: bool = False) -> str:
    os_info = report.get("os") or {}
    lines = [
        f"nullarc-ctl preflight  (macOS {os_info.get('product_version', '?')} "
        f"{os_info.get('build_version', '?')} / {os_info.get('arch', '?')})",
        "-" * 78,
    ]
    for chk in report["checks"]:
        badge = common.format_status_badge(chk["status"], color=color)
        lines.append(f"{badge}  {chk['name']:18s}  {chk['summary']}")
        if chk["status"] in ("WARN", "FAIL") and chk.get("details", {}).get("remediation"):
            lines.append(f"        fix: {chk['details']['remediation']}")
    c = report["counts"]
    lines.append("-" * 78)
    verdict = "READY" if report["ready"] else "NOT READY"
    lines.append(f"Summary: {verdict}  (PASS={c['PASS']} WARN={c['WARN']} FAIL={c['FAIL']})")
    if report.get("blocking_failures"):
        lines.append("Blocking failures: " + ", ".join(report["blocking_failures"]))
    return "\n".join(lines)


# --------------------------------------------------------------------------- #
# oc-patch (OpenCore config.plist + EFI kext staging, --dry-run default)
# --------------------------------------------------------------------------- #

def _kext_meta(kext_dir: str, name: str) -> dict[str, str]:
    base = name[:-5] if name.endswith(".kext") else name
    meta = {"executable": base, "bundle_id": ""}
    plist_path = os.path.join(kext_dir, "Contents", "Info.plist")
    if os.path.isfile(plist_path):
        try:
            with open(plist_path, "rb") as fh:
                data = plistlib.load(fh)
            if isinstance(data, dict):
                exe = data.get("CFBundleExecutable")
                if isinstance(exe, str) and exe:
                    meta["executable"] = exe
                bid = data.get("CFBundleIdentifier")
                if isinstance(bid, str):
                    meta["bundle_id"] = bid
        except Exception:
            pass
    return meta


def _new_kext_entry(name: str, *, enabled: bool = True, min_kernel: str = "", meta: dict[str, str] | None = None) -> dict[str, Any]:
    meta = meta or {}
    exe = meta.get("executable") or (name[:-5] if name.endswith(".kext") else name)
    return {
        "Arch": "Any",
        "BundlePath": name,
        "Comment": "NullArc",
        "Enabled": enabled,
        "ExecutablePath": f"Contents/MacOS/{exe}",
        "MaxKernel": "",
        "MinKernel": min_kernel,
        "PlistPath": "Contents/Info.plist",
    }


def _backup_timestamp() -> str:
    return common.utc_now_iso().replace("-", "").replace(":", "").replace("+0000", "Z")


def _plan_oc_patch(
    efi_root: str,
    *,
    release_dir: str | None = None,
    backup_dir: str | None = None,
    keep_phxdebug: bool = False,
) -> dict[str, Any]:
    efi_abs = os.path.abspath(efi_root)
    config_path = os.path.join(efi_abs, "EFI", "OC", "config.plist")
    if not os.path.isfile(config_path):
        raise common.OpsError(f"OpenCore config.plist not found: {config_path}")

    try:
        with open(config_path, "rb") as fh:
            orig_bytes = fh.read()
            orig_data = plistlib.loads(orig_bytes)
    except Exception as exc:
        raise common.OpsError(f"cannot parse {config_path}: {exc}") from exc
    if not isinstance(orig_data, dict):
        raise common.OpsError(f"{config_path}: plist root is not a dictionary")

    data = copy.deepcopy(orig_data)
    changes: list[dict[str, str]] = []

    # --- staged kext discovery -------------------------------------------------
    staged_kext_root = None
    staged_kexts: list[dict[str, Any]] = []
    if release_dir:
        rel_abs = os.path.abspath(release_dir)
        staged_kext_root = os.path.join(rel_abs, "EFI", "OC", "Kexts")
        if not os.path.isdir(staged_kext_root):
            raise common.OpsError(f"release directory lacks EFI/OC/Kexts: {staged_kext_root}")
        for name in sorted(os.listdir(staged_kext_root)):
            src = os.path.join(staged_kext_root, name)
            if name.endswith(".kext") and os.path.isdir(src):
                staged_kexts.append({"name": name, "source": src})
        staged_names = {k["name"] for k in staged_kexts}
        for req in REQUIRED_EFI_KEXTS:
            if req not in staged_names:
                raise common.OpsError(
                    f"release EFI/OC/Kexts is missing required kext: {req}"
                )

    kexts_dst_root = os.path.join(efi_abs, "EFI", "OC", "Kexts")
    kext_copies: list[dict[str, Any]] = []
    for item in staged_kexts:
        dest = os.path.join(kexts_dst_root, item["name"])
        kext_copies.append({
            "name": item["name"],
            "source": item["source"],
            "dest": dest,
            "dest_existed": os.path.exists(dest),
        })

    # --- Kernel -> Add ---------------------------------------------------------
    kernel = data.get("Kernel")
    if kernel is None:
        kernel = {}
        data["Kernel"] = kernel
    if not isinstance(kernel, dict):
        raise common.OpsError("config.plist: Kernel is not a dictionary")
    entries = kernel.get("Add")
    if entries is None:
        entries = []
    if not isinstance(entries, list):
        raise common.OpsError("config.plist: Kernel -> Add is not an array")
    entries = [copy.deepcopy(e) for e in entries]

    lilu_idxs = _find_kext_entries(entries, "Lilu.kext")
    if not lilu_idxs:
        raise common.OpsError(
            "oc-patch refused (fail-closed): Lilu.kext is absent from Kernel -> Add; "
            "NMTrust.kext must be ordered immediately after Lilu.kext"
        )

    staged_meta: dict[str, dict[str, str]] = {}
    for item in staged_kexts:
        staged_meta[item["name"]] = _kext_meta(item["source"], item["name"])

    # Remove any existing NMTrust entries (preserve the first one's fields).
    existing_nmtrust: dict[str, Any] | None = None
    filtered: list[dict[str, Any]] = []
    for e in entries:
        if _kext_bundle_path(e).lower() == "nmtrust.kext":
            if existing_nmtrust is None and isinstance(e, dict):
                existing_nmtrust = e
            continue
        filtered.append(e)
    entries = filtered

    nmtrust_entry = (
        copy.deepcopy(existing_nmtrust)
        if existing_nmtrust is not None
        else _new_kext_entry("NMTrust.kext", meta=staged_meta.get("NMTrust.kext"))
    )
    nmtrust_entry["Enabled"] = True
    lilu_idx = _find_kext_entries(entries, "Lilu.kext")[0]
    entries.insert(lilu_idx + 1, nmtrust_entry)
    changes.append({
        "section": "Kernel->Add",
        "action": "order",
        "detail": "NMTrust.kext enabled and placed immediately after Lilu.kext",
    })

    # Disable AMFIPass.kext if present (never delete unrelated entries).
    for e in entries:
        if _is_amfipass_entry(e) and bool(e.get("Enabled")):
            e["Enabled"] = False
            changes.append({
                "section": "Kernel->Add",
                "action": "disable",
                "detail": f"{_kext_bundle_path(e) or 'AMFIPass.kext'} disabled (strict AMFI uses NMTrust.kext)",
            })

    # Required / staged kexts
    desired: list[tuple[str, str]] = [
        ("PhxBringup.kext", PHXBRINGUP_MIN_KERNEL),
        (SMC_KEXT_NAME, ""),
    ]
    staged_names = {k["name"] for k in staged_kexts}
    if "PhxCPPC.kext" in staged_names or _find_kext_entries(entries, "PhxCPPC.kext"):
        desired.append(("PhxCPPC.kext", ""))

    for name, min_kernel in desired:
        idxs = _find_kext_entries(entries, name)
        if idxs:
            entry = entries[idxs[0]]
            changed = False
            if not bool(entry.get("Enabled")):
                entry["Enabled"] = True
                changed = True
            if min_kernel and entry.get("MinKernel") != min_kernel:
                entry["MinKernel"] = min_kernel
                changed = True
            if changed:
                changes.append({
                    "section": "Kernel->Add",
                    "action": "update",
                    "detail": f"{name} enabled" + (f" (MinKernel {min_kernel})" if min_kernel else ""),
                })
        else:
            entries.append(
                _new_kext_entry(name, min_kernel=min_kernel, meta=staged_meta.get(name))
            )
            changes.append({
                "section": "Kernel->Add",
                "action": "insert",
                "detail": f"{name} enabled" + (f" (MinKernel {min_kernel})" if min_kernel else ""),
            })

    kernel["Add"] = entries

    # --- NVRAM ----------------------------------------------------------------
    nvram = data.get("NVRAM")
    if nvram is None:
        nvram = {}
        data["NVRAM"] = nvram
    if not isinstance(nvram, dict):
        raise common.OpsError("config.plist: NVRAM is not a dictionary")
    nvram_add = nvram.get("Add")
    if nvram_add is None:
        nvram_add = {}
        nvram["Add"] = nvram_add
    if not isinstance(nvram_add, dict):
        raise common.OpsError("config.plist: NVRAM -> Add is not a dictionary")
    guid_add = nvram_add.get(NV_GUID)
    if guid_add is None:
        guid_add = {}
        nvram_add[NV_GUID] = guid_add
    if not isinstance(guid_add, dict):
        raise common.OpsError(f"config.plist: NVRAM -> Add -> {NV_GUID} is not a dictionary")

    old_boot_args_raw = guid_add.get("boot-args", "")
    if not isinstance(old_boot_args_raw, str):
        raise common.OpsError("config.plist: NVRAM boot-args is not a string")
    new_boot_args, removed_tokens = _patch_boot_args(
        old_boot_args_raw, keep_phxdebug=keep_phxdebug
    )
    if new_boot_args != old_boot_args_raw:
        guid_add["boot-args"] = new_boot_args
        changes.append({
            "section": "NVRAM->Add",
            "action": "set",
            "detail": f"boot-args: {old_boot_args_raw!r} -> {new_boot_args!r}",
        })
    else:
        changes.append({
            "section": "NVRAM->Add",
            "action": "keep",
            "detail": f"boot-args already clean: {new_boot_args!r}",
        })

    old_csr = guid_add.get("csr-active-config")
    old_csr_bytes = bytes(old_csr) if isinstance(old_csr, (bytes, bytearray)) else None
    guid_add["csr-active-config"] = MINIMAL_SIP_BYTES
    if old_csr_bytes != MINIMAL_SIP_BYTES:
        changes.append({
            "section": "NVRAM->Add",
            "action": "set",
            "detail": f"csr-active-config: {old_csr_bytes.hex() if old_csr_bytes is not None else 'absent'} -> 03080000 (0x803)",
        })

    nvram_del = nvram.get("Delete")
    if nvram_del is None:
        nvram_del = {}
        nvram["Delete"] = nvram_del
    if not isinstance(nvram_del, dict):
        raise common.OpsError("config.plist: NVRAM -> Delete is not a dictionary")
    guid_del = nvram_del.get(NV_GUID)
    if guid_del is None:
        guid_del = []
        nvram_del[NV_GUID] = guid_del
    if not isinstance(guid_del, list):
        raise common.OpsError(f"config.plist: NVRAM -> Delete -> {NV_GUID} is not an array")
    old_del = list(guid_del)
    deduped_del: list[str] = []
    seen_del: set[str] = set()
    for item in old_del:
        if item in ("boot-args", "csr-active-config"):
            if item in seen_del:
                continue
            seen_del.add(item)
        deduped_del.append(item)
    for key in ("boot-args", "csr-active-config"):
        if key not in seen_del:
            deduped_del.append(key)
            changes.append({
                "section": "NVRAM->Delete",
                "action": "insert",
                "detail": f"{key} added to NVRAM -> Delete -> {NV_GUID}",
            })
    if deduped_del != old_del:
        changes.append({
            "section": "NVRAM->Delete",
            "action": "dedupe",
            "detail": f"boot-args and csr-active-config present without duplicates under {NV_GUID}",
        })
    nvram_del[NV_GUID] = deduped_del

    # --- Misc -> Security ------------------------------------------------------
    misc = data.get("Misc")
    if misc is None:
        misc = {}
        data["Misc"] = misc
    if not isinstance(misc, dict):
        raise common.OpsError("config.plist: Misc is not a dictionary")
    security = misc.get("Security")
    if security is None:
        security = {}
        misc["Security"] = security
    if not isinstance(security, dict):
        raise common.OpsError("config.plist: Misc -> Security is not a dictionary")
    old_sbm = security.get("SecureBootModel")
    security["SecureBootModel"] = "Disabled"
    if old_sbm != "Disabled":
        changes.append({
            "section": "Misc->Security",
            "action": "set",
            "detail": f"SecureBootModel: {old_sbm!r} -> 'Disabled'",
        })

    new_bytes = plistlib.dumps(data, fmt=plistlib.FMT_XML, sort_keys=False)
    orig_xml = plistlib.dumps(orig_data, fmt=plistlib.FMT_XML, sort_keys=False).decode("utf-8")
    new_xml = new_bytes.decode("utf-8")
    diff_lines = list(
        difflib.unified_diff(
            orig_xml.splitlines(keepends=True),
            new_xml.splitlines(keepends=True),
            fromfile="EFI/OC/config.plist (current)",
            tofile="EFI/OC/config.plist (patched)",
        )
    )
    diff_text = "".join(diff_lines)

    ts = _backup_timestamp()
    backup_abs = (
        os.path.abspath(backup_dir)
        if backup_dir
        else os.path.join(efi_abs, "EFI", "OC", "nullarc-backups", ts)
    )
    rollback_parts = [f'sudo cp -p "{backup_abs}/config.plist" "{config_path}"']
    for kc in kext_copies:
        if kc["dest_existed"]:
            rollback_parts.append(
                f'sudo rm -rf "{kc["dest"]}" && sudo cp -R "{backup_abs}/Kexts/{kc["name"]}" "{kc["dest"]}"'
            )
        else:
            rollback_parts.append(f'sudo rm -rf "{kc["dest"]}"')
    rollback_command = " && ".join(rollback_parts)

    return {
        "command": "oc-patch",
        "dry_run": True,
        "applied": False,
        "efi_root": efi_abs,
        "config_path": config_path,
        "release_dir": os.path.abspath(release_dir) if release_dir else None,
        "backup_dir": backup_abs,
        "backup_exists": os.path.exists(backup_abs),
        "changes": changes,
        "removed_boot_arg_tokens": removed_tokens,
        "boot_args_before": old_boot_args_raw,
        "boot_args_after": new_boot_args,
        "csr_active_config_before": old_csr_bytes.hex() if old_csr_bytes is not None else None,
        "csr_active_config_after": MINIMAL_SIP_BYTES.hex(),
        "secure_boot_model_before": old_sbm,
        "secure_boot_model_after": "Disabled",
        "kext_copies": kext_copies,
        "kext_backups": [],
        "diff": diff_text,
        "rollback_command": rollback_command,
        "validation": {},
        "_new_bytes": new_bytes,
        "_new_data": data,
    }


def _public_plan(plan: dict[str, Any]) -> dict[str, Any]:
    return {k: v for k, v in plan.items() if not k.startswith("_")}


def run_oc_patch(
    runner: common.CommandRunner,
    *,
    efi_root: str,
    release_dir: str | None = None,
    backup_dir: str | None = None,
    ocvalidate_bin: str | None = None,
    keep_phxdebug: bool = False,
    dry_run: bool = True,
    transaction: Any | None = None,
) -> dict[str, Any]:
    """Plan (and with ``dry_run=False`` apply) the OpenCore config.plist patch."""
    plan = _plan_oc_patch(
        efi_root,
        release_dir=release_dir,
        backup_dir=backup_dir,
        keep_phxdebug=keep_phxdebug,
    )
    if dry_run:
        return _public_plan(plan)

    efi_abs = plan["efi_root"]
    config_path = plan["config_path"]
    backup_abs = plan["backup_dir"]
    config_dir = os.path.dirname(config_path)

    # 1. Timestamped backup of the original config.plist BEFORE any mutation.
    os.makedirs(backup_abs, exist_ok=True)
    shutil.copy2(config_path, os.path.join(backup_abs, "config.plist"))

    # 2. Write patched plist to a temp file next to config.plist.
    fd, tmp_plist = tempfile.mkstemp(prefix=".config.plist.nullarc.", dir=config_dir)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(plan["_new_bytes"])
            fh.flush()
            os.fsync(fh.fileno())
        try:
            os.chmod(tmp_plist, os.stat(config_path).st_mode & 0o7777)
        except OSError:
            pass

        # 3. Validate with plutil -lint (fail closed).
        plutil_res = runner.run(
            [common.tool_bin("PLUTIL", "/usr/bin/plutil"), "-lint", tmp_plist], timeout=15
        )
        if plutil_res.rc != 0:
            raise common.OpsError(
                f"plutil -lint failed for patched config.plist: {plutil_res.stderr or plutil_res.stdout}"
            )

        # 4. Validate with ocvalidate when available/passed (fail closed).
        ocv_bin = ocvalidate_bin or os.environ.get("NULLARC_OCVALIDATE_BIN") or shutil.which("ocvalidate")
        ocv_used = None
        if ocv_bin:
            if os.path.sep in ocv_bin and not os.path.isfile(ocv_bin):
                raise common.OpsError(f"ocvalidate binary not found: {ocv_bin}")
            ocv_res = runner.run([ocv_bin, tmp_plist], timeout=30)
            if ocv_res.rc != 0:
                raise common.OpsError(
                    f"ocvalidate failed for patched config.plist: {ocv_res.stderr or ocv_res.stdout}"
                )
            ocv_used = ocv_bin

        # 5. Install staged kexts (back up any replaced kext first).
        kext_backups: list[dict[str, str]] = []
        for kc in plan["kext_copies"]:
            dest = kc["dest"]
            dest_parent = os.path.dirname(dest)
            os.makedirs(dest_parent, exist_ok=True)
            if transaction is not None:
                if kc["dest_existed"] and os.path.exists(dest):
                    bak_dst = os.path.join(backup_abs, "Kexts", kc["name"])
                    os.makedirs(os.path.dirname(bak_dst), exist_ok=True)
                    shutil.copytree(dest, bak_dst, symlinks=True)
                    kext_backups.append({"name": kc["name"], "original": dest, "backup": bak_dst})
                transaction.install_tree(dest, kc["source"], step="oc_patch")
                continue
            tmp_dir = os.path.join(dest_parent, f".nullarc-kext.{os.getpid()}.{kc['name']}")
            if os.path.exists(tmp_dir):
                shutil.rmtree(tmp_dir)
            shutil.copytree(kc["source"], tmp_dir, symlinks=True)
            if os.path.exists(dest):
                bak_dst = os.path.join(backup_abs, "Kexts", kc["name"])
                os.makedirs(os.path.dirname(bak_dst), exist_ok=True)
                if os.path.isdir(dest) and not os.path.islink(dest):
                    shutil.copytree(dest, bak_dst, symlinks=True)
                else:
                    shutil.copy2(dest, bak_dst)
                kext_backups.append({"name": kc["name"], "original": dest, "backup": bak_dst})
                if os.path.isdir(dest) and not os.path.islink(dest):
                    shutil.rmtree(dest)
                else:
                    os.unlink(dest)
            os.rename(tmp_dir, dest)

        # 6. Atomically replace config.plist (last step).
        if transaction is not None:
            try:
                cfg_mode = stat.S_IMODE(os.stat(config_path).st_mode)
            except OSError:
                cfg_mode = 0o644
            os.unlink(tmp_plist)
            tmp_plist = ""
            transaction.install_file(
                config_path, data=plan["_new_bytes"], mode=cfg_mode, step="oc_patch"
            )
        else:
            os.replace(tmp_plist, config_path)
            tmp_plist = ""
    finally:
        if tmp_plist and os.path.exists(tmp_plist):
            os.unlink(tmp_plist)

    # 7. Round-trip verification.
    with open(config_path, "rb") as fh:
        verified_data = plistlib.load(fh)
    verified_info = _analyze_oc_config(verified_data)
    if (
        not verified_info["nmtrust_after_lilu"]
        or verified_info["amfipass_enabled"]
        or verified_info["boot_args"] != plan["boot_args_after"]
        or not verified_info["csr_active_config_ok"]
        or not verified_info["nvram_delete_ok"]
        or not verified_info["secure_boot_ok"]
    ):
        raise common.OpsError("round-trip verification failed for patched config.plist")

    manifest_path = os.path.join(backup_abs, "oc-patch-manifest.json")
    manifest = {
        "schema": "nullarc-ctl-oc-patch/1",
        "created_utc": common.utc_now_iso(),
        "efi_root": efi_abs,
        "config_path": config_path,
        "backup_dir": backup_abs,
        "changes": plan["changes"],
        "boot_args_before": plan["boot_args_before"],
        "boot_args_after": plan["boot_args_after"],
        "csr_active_config_after": plan["csr_active_config_after"],
        "secure_boot_model_after": plan["secure_boot_model_after"],
        "kext_copies": plan["kext_copies"],
        "kext_backups": kext_backups,
        "rollback_command": plan["rollback_command"],
    }
    pathlib.Path(manifest_path).write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )

    result = _public_plan(plan)
    result.update({
        "dry_run": False,
        "applied": True,
        "kext_backups": kext_backups,
        "manifest_path": manifest_path,
        "validation": {
            "plutil_lint": True,
            "ocvalidate": ocv_used,
            "round_trip": True,
        },
    })
    return result


def format_oc_patch_text(report: dict[str, Any], *, color: bool = False) -> str:
    mode = "DRY-RUN (no mutations)" if report.get("dry_run") else "APPLIED"
    lines = [
        f"nullarc-ctl oc-patch [{mode}]",
        f"  EFI root:     {report.get('efi_root')}",
        f"  config.plist: {report.get('config_path')}",
    ]
    if report.get("release_dir"):
        lines.append(f"  release-dir:  {report.get('release_dir')}")
    lines.append("")
    lines.append("Planned changes:")
    for ch in report.get("changes", []):
        lines.append(f"  - [{ch['section']}] {ch['action']}: {ch['detail']}")
    copies = report.get("kext_copies", [])
    if copies:
        lines.append("")
        lines.append("EFI kexts to copy:")
        for kc in copies:
            state = "replace + backup" if kc.get("dest_existed") else "new"
            lines.append(f"  - {kc['name']} -> {kc['dest']} ({state})")
    lines.append("")
    lines.append(
        f"boot-args: {report.get('boot_args_before')!r} -> {report.get('boot_args_after')!r}"
    )
    lines.append(
        f"csr-active-config: {report.get('csr_active_config_before')} -> "
        f"{report.get('csr_active_config_after')} (0x803 minimal SIP)"
    )
    lines.append(
        f"SecureBootModel: {report.get('secure_boot_model_before')!r} -> "
        f"{report.get('secure_boot_model_after')!r}"
    )
    if report.get("diff"):
        lines.append("")
        lines.append("Unified diff:")
        lines.append(report["diff"].rstrip("\n"))
    if report.get("dry_run"):
        lines.append("")
        lines.append("No files were modified. Re-run with --apply to write these changes.")
    else:
        lines.append("")
        lines.append(f"Backup: {report.get('backup_dir')}")
        if report.get("validation"):
            v = report["validation"]
            lines.append(
                f"Validated: plutil -lint={v.get('plutil_lint')} "
                f"ocvalidate={v.get('ocvalidate') or 'not installed'} round_trip={v.get('round_trip')}"
            )
        lines.append(f"Rollback: {report.get('rollback_command')}")
    return "\n".join(lines)


# --------------------------------------------------------------------------- #
# Release discovery & integrity verification
# --------------------------------------------------------------------------- #

def discover_release_dir(invoked_from: str | None = None) -> str | None:
    """Auto-discover an extracted release root (sibling MANIFEST.txt + PhxGPU/)."""
    candidates: list[pathlib.Path] = []
    if invoked_from:
        candidates.append(pathlib.Path(invoked_from).resolve().parent)
    try:
        if sys.argv and sys.argv[0]:
            candidates.append(pathlib.Path(sys.argv[0]).resolve().parent)
    except Exception:
        pass
    candidates.append(pathlib.Path.cwd())
    candidates.append(pathlib.Path(common.REPO_ROOT))

    seen: set[pathlib.Path] = set()
    for cand in list(candidates):
        for probe in (cand, cand.parent):
            try:
                rp = probe.resolve()
            except OSError:
                continue
            if rp in seen:
                continue
            seen.add(rp)
            if (rp / "MANIFEST.txt").is_file() and (rp / "PhxGPU").is_dir():
                return str(rp)
    return None


def verify_release_integrity(
    runner: common.CommandRunner,
    release_dir: str,
) -> dict[str, Any]:
    """Verify MANIFEST.txt SHA-256 entries and codesign --deep --strict on staged artifacts."""
    rel_abs = os.path.abspath(release_dir)
    manifest_info = common.verify_manifest_txt(rel_abs)
    missing_paths = [
        rel for rel in MANIFEST_REQUIRED_PATHS if not os.path.exists(os.path.join(rel_abs, rel))
    ]
    if missing_paths:
        raise common.OpsError(
            "release directory missing required component(s): " + ", ".join(missing_paths)
        )

    targets: list[str] = []
    for rel in (
        "EFI/OC/Kexts/PhxBringup.kext",
        "EFI/OC/Kexts/NMTrust.kext",
        f"EFI/OC/Kexts/{SMC_KEXT_NAME}",
        "EFI/OC/Kexts/PhxCPPC.kext",
        "Library/Extensions/PhxAccel.kext",
        "PhxGPU/NVMTLDriver.bundle",
    ):
        full = os.path.join(rel_abs, rel)
        if os.path.exists(full):
            targets.append(full)
    nvmtl_dir = os.path.join(rel_abs, "PhxGPU", "nvmtl")
    if os.path.isdir(nvmtl_dir):
        for name in sorted(os.listdir(nvmtl_dir)):
            full = os.path.join(nvmtl_dir, name)
            if os.path.isfile(full) and not os.path.islink(full) and name.endswith(".dylib"):
                targets.append(full)
    if not targets:
        raise common.OpsError(f"no staged artifacts found to verify codesign in {rel_abs}")

    codesign_bin = common.tool_bin("CODESIGN", "/usr/bin/codesign")
    for target in targets:
        res = runner.run(
            [codesign_bin, "--verify", "--deep", "--strict", target], timeout=30
        )
        if res.rc != 0:
            raise common.OpsError(
                f"codesign --verify --deep --strict failed for {target}: {res.stderr or res.stdout}"
            )

    return {
        "release_dir": rel_abs,
        "manifest": manifest_info,
        "codesign_targets": targets,
        "codesign_verified_count": len(targets),
    }


# --------------------------------------------------------------------------- #
# setup (guided end-to-end workflow, --dry-run default)
# --------------------------------------------------------------------------- #

def _extract_release_tarball(runner: common.CommandRunner, tarball: str, dest_dir: str) -> str:
    tar_abs = os.path.abspath(tarball)
    if not os.path.isfile(tar_abs):
        raise common.OpsError(f"release tarball not found: {tar_abs}")
    return lifecycle_ops._safe_extract_tar(tar_abs, dest_dir)


def _merge_targets(groups: Sequence[Sequence[dict[str, Any]]]) -> list[dict[str, Any]]:
    merged: list[dict[str, Any]] = []
    seen: set[str] = set()
    for group in groups:
        for t in group:
            live = os.path.abspath(t["live_path"])
            if live in seen:
                continue
            seen.add(live)
            item = dict(t)
            item["live_path"] = live
            merged.append(item)
    return merged


def _target_plan_summary(targets: Sequence[dict[str, Any]]) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    for t in targets:
        live = t["live_path"]
        present = os.path.lexists(live)
        if present:
            try:
                st = os.lstat(live)
                if stat.S_ISLNK(st.st_mode):
                    kind = "symlink"
                elif stat.S_ISDIR(st.st_mode):
                    kind = "dir"
                else:
                    kind = "file"
            except OSError:
                kind = "unknown"
        else:
            kind = "missing"
        out.append({
            "system_path": t.get("system_path"),
            "restore": t.get("restore"),
            "present": present,
            "kind": kind,
            "preserve": bool(t.get("preserve", False)),
        })
    return out


def run_setup(
    runner: common.CommandRunner,
    *,
    release_dir: str | None = None,
    release_tarball: str | None = None,
    efi_root: str | None = None,
    backup_dir: str | None = None,
    consolidate_daemons: bool = False,
    rebuild_auxkc: bool = True,
    dry_run: bool = True,
    probes: dict[str, Any] | None = None,
    force_preflight: bool = False,
    keep_phxdebug: bool = False,
    ocvalidate_bin: str | None = None,
    invoked_from: str | None = None,
) -> dict[str, Any]:
    """Guided end-to-end onboarding workflow (strict --dry-run default).

    ``setup`` is the single shared install/upgrade entry (the CLI and the TUI
    menu call this exact function): read-only preflight for every phase
    (including optional EFI/daemon changes), durable unique backups and a
    verified manifest before the first live change, atomic swaps, automatic
    reverse rollback on any failure, and a usable explicit recovery command.
    """
    from . import transaction as tx

    if release_dir and release_tarball:
        raise common.OpsError("pass only one of --release-dir or --release-tarball")

    tmp_ctx: tempfile.TemporaryDirectory[str] | None = None
    try:
        if release_tarball:
            tmp_ctx = tempfile.TemporaryDirectory(prefix="nullarc-setup-release-")
            rel_abs = _extract_release_tarball(runner, release_tarball, tmp_ctx.name)
        elif release_dir:
            rel_abs = os.path.abspath(release_dir)
            if not os.path.isdir(rel_abs):
                raise common.OpsError(f"release directory not found: {rel_abs}")
        else:
            discovered = discover_release_dir(invoked_from)
            if not discovered:
                raise common.OpsError(
                    "could not auto-discover release directory (expected sibling MANIFEST.txt + PhxGPU/); "
                    "pass --release-dir <dir>"
                )
            rel_abs = discovered

        # 0. Handle an interrupted previous setup safely before any planning or
        #    mutation. Dry-run is read-only and fails closed; apply verifies and
        #    rolls back the recorded backup automatically.
        recovered = tx.recover_interrupted_setup(runner, dry_run=dry_run)

        # 1. Preflight (read-only; stops early on blocking failures unless forced).
        pre = run_preflight(
            runner,
            release_dir=rel_abs,
            efi_root=efi_root,
            probes=probes,
        )
        if pre["blocking_failures"] and not force_preflight:
            raise common.OpsError(
                "preflight failed with blocking issue(s): "
                + ", ".join(pre["blocking_failures"])
                + " (fix them, or pass --force-preflight for offline/custom environments)"
            )

        # 2. Release integrity: MANIFEST.txt SHA-256 + codesign --deep --strict.
        rel_verify = verify_release_integrity(runner, rel_abs)

        # Planned durable backup directory (read-only selection; never written in dry-run).
        planned_backup = tx.choose_backup_dir(runner, backup_dir, purpose="setup")
        oc_backup_dir = os.path.join(planned_backup, "oc-patch") if efi_root else None
        dc_backup_dir = os.path.join(planned_backup, "daemon-consolidate") if consolidate_daemons else None

        # 3. Optional OpenCore phase preflight: plan config/kext patch and
        #    validate all structural prerequisites BEFORE any mutation.
        oc_plan_internal: dict[str, Any] | None = None
        target_boot_args: str | None = None
        if efi_root:
            oc_plan_internal = _plan_oc_patch(
                efi_root,
                release_dir=rel_abs,
                backup_dir=oc_backup_dir,
                keep_phxdebug=keep_phxdebug,
            )
            target_boot_args = oc_plan_internal["boot_args_after"]
            ocv_candidate = (
                ocvalidate_bin
                or os.environ.get("NULLARC_OCVALIDATE_BIN")
                or shutil.which("ocvalidate")
            )
            if ocv_candidate and os.path.sep in ocv_candidate and not os.path.isfile(ocv_candidate):
                raise common.OpsError(f"ocvalidate binary not found: {ocv_candidate}")
            # Ensure the OpenCore config backup target is writable in principle
            # (parent validation only; no writes happen here).
            if os.path.lexists(oc_backup_dir) and not os.path.isdir(oc_backup_dir):
                raise common.OpsError(f"oc-patch backup path is not a directory: {oc_backup_dir}")

        # 4. Full system-side preflight plan: release signatures, trust-list
        #    generation, required 5-kext guard, kmutil argv validation, nvmtl
        #    ops, symlinks and startup-config reseal.
        system_plan = lifecycle_ops.plan_repatch(
            runner,
            release_dir=rel_abs,
            reseal_boot_args=target_boot_args,
            rebuild_auxkc=rebuild_auxkc,
        )

        # 5. Optional daemon-consolidate preflight (conf schema + rendered assets).
        daemon_plan: dict[str, Any] | None = None
        daemon_targets: list[dict[str, Any]] = []
        if consolidate_daemons:
            daemon_plan = lifecycle_ops.run_daemon_consolidate(
                runner, backup_dir=dc_backup_dir, dry_run=True
            )
            for sys_path, label in (
                (common.UNIFIED_CONF_PATH, "local.nullarc.conf"),
                (common.UNIFIED_DAEMON_PLIST, "local.nullarc.boot.plist"),
                (common.UNIFIED_DAEMON_SCRIPT, "nullarc-boot-orchestrator.sh"),
            ):
                daemon_targets.append({
                    "live_path": runner.path(sys_path),
                    "system_path": sys_path,
                    "restore": "atomic",
                    "label": label,
                })

        # 6. Optional OpenCore patch transaction targets (config + replaced kexts).
        oc_targets: list[dict[str, Any]] = []
        if oc_plan_internal is not None:
            cfg_path = oc_plan_internal["config_path"]
            oc_targets.append({
                "live_path": cfg_path,
                "system_path": _strip_root_path(runner, cfg_path),
                "restore": "atomic",
                "label": "OpenCore config.plist",
                "hardlink_backup": True,
            })
            for kc in oc_plan_internal["kext_copies"]:
                oc_targets.append({
                    "live_path": kc["dest"],
                    "system_path": _strip_root_path(runner, kc["dest"]),
                    "restore": "atomic",
                    "label": kc["name"],
                })

        all_targets = _merge_targets([
            system_plan["targets"], daemon_targets, oc_targets,
        ])

        # 7. Dry-run: zero writes anywhere in the target root/system.
        if dry_run:
            repatch_plan = lifecycle_ops.run_repatch(
                runner,
                release_dir=rel_abs,
                reseal_boot_args=target_boot_args,
                rebuild_auxkc=rebuild_auxkc,
                dry_run=True,
                plan=system_plan,
            )
            oc_public = _public_plan(oc_plan_internal) if oc_plan_internal is not None else None
            rollback_cmd = tx.recovery_command(runner, planned_backup)
            next_steps = [
                "Reboot into macOS after a successful --apply: sudo reboot",
                "Verify the stack after reboot: ./nullarc-ctl doctor",
                f"Rollback setup transaction if needed: {rollback_cmd}",
            ]
            return {
                "command": "setup",
                "dry_run": True,
                "applied": False,
                "release_dir": rel_abs,
                "release_verification": rel_verify,
                "preflight": pre,
                "oc_patch": oc_public,
                "repatch": repatch_plan,
                "daemon_consolidate": daemon_plan,
                "reseal": (repatch_plan.get("reseal") if oc_public is None else None),
                "target_boot_args": target_boot_args,
                "backup_dir": planned_backup,
                "backup_planned": True,
                "manifest_path": os.path.join(planned_backup, "manifest.json"),
                "transaction_plan": {
                    "backup_dir": planned_backup,
                    "targets": _target_plan_summary(all_targets),
                    "absent_originals": [
                        t["system_path"] for t in _target_plan_summary(all_targets)
                        if not t["present"]
                    ],
                    "rollback_command": rollback_cmd,
                    "steps": [
                        "preflight-all-phases",
                        "stage-verify-trust-list",
                        "snapshot-durable-backups",
                        "install-phxaccel",
                        "install-trust-list",
                        "build-inspect-candidate-auxkc",
                        "atomic-driver-and-nvmtl-swaps",
                        "publish-auxkc",
                        "reseal-configs",
                    ] + (["consolidate-daemons"] if consolidate_daemons else [])
                      + (["oc-patch", "reseal-after-oc-patch"] if efi_root else []),
                    "capability_preflight": system_plan.get("capability_preflight"),
                },
                "next_steps": next_steps,
                "rollback_command": rollback_cmd,
                "recovery_command": rollback_cmd,
                "rollback_command_verified": False,
                "recovered_interrupted": recovered,
            }

        # 8. Capability/argv preflight already ran inside plan_repatch() before
        #    any backup or mutation.
        capability = system_plan.get("capability_preflight")

        # 9. Create the durable transaction: snapshot every target (including
        #    absent originals, symlinks, configs, caches and optional changes)
        #    and write+verify the manifest before the first live change.
        txn = tx.SetupTransaction(
            runner, backup_dir=planned_backup, purpose="setup"
        )
        txn.acquire()
        try:
            txn.prepare(all_targets)
            txn.begin()
        except BaseException as exc:
            txn.abort_before_change()
            raise common.OpsError(
                f"failed to prepare durable backup transaction: {exc}"
            ) from exc

        try:
            # 10. System install (atomic swaps, staged trust list, staged
            #     candidate AuxKC build/inspect, atomic publication, reseal).
            repatch_res = lifecycle_ops.run_repatch(
                runner,
                release_dir=rel_abs,
                reseal_boot_args=target_boot_args,
                rebuild_auxkc=rebuild_auxkc,
                dry_run=False,
                transaction=txn,
                plan=system_plan,
            )

            # 11. Optional daemon consolidation (snapshotted before first change).
            daemon_res: dict[str, Any] | None = None
            if consolidate_daemons and daemon_plan is not None:
                txn.mark_step("daemon_consolidate", status="running")
                txn.mark_dirty([
                    runner.path(common.UNIFIED_CONF_PATH),
                    runner.path(common.UNIFIED_DAEMON_PLIST),
                    runner.path(common.UNIFIED_DAEMON_SCRIPT),
                ])
                daemon_res = lifecycle_ops.run_daemon_consolidate(
                    runner, backup_dir=dc_backup_dir, dry_run=False,
                    transaction=txn,
                )
                txn.mark_step("daemon_consolidate", status="done")

            # 12. Optional OpenCore EFI patch + guaranteed reseal of resulting boot-args.
            oc_applied: dict[str, Any] | None = None
            reseal_res: dict[str, Any] | None = repatch_res.get("reseal")
            if efi_root and oc_plan_internal is not None:
                txn.mark_step("oc_patch", status="running")
                txn.mark_dirty(
                    [oc_plan_internal["config_path"]]
                    + [kc["dest"] for kc in oc_plan_internal["kext_copies"]]
                )
                oc_applied = run_oc_patch(
                    runner,
                    efi_root=efi_root,
                    release_dir=rel_abs,
                    backup_dir=oc_backup_dir,
                    ocvalidate_bin=ocvalidate_bin,
                    keep_phxdebug=keep_phxdebug,
                    dry_run=False,
                    transaction=txn,
                )
                target_boot_args = oc_applied["boot_args_after"]
                txn.mark_step("oc_patch", status="done")

                existing_cfgs = [
                    runner.path(c)
                    for c in common.STARTUP_CONFIGS
                    if os.path.isfile(runner.path(c))
                ]
                if existing_cfgs and target_boot_args is not None:
                    txn.mark_step("reseal_after_oc_patch", status="running")
                    probe = mutate_ops.run_reseal(
                        runner,
                        boot_args=target_boot_args,
                        configs=existing_cfgs,
                        dry_run=True,
                    )
                    if any(
                        bool(c.get("needs_write"))
                        for c in (probe.get("configs") or [])
                    ):
                        dirty_cfgs: list[str] = []
                        for cfg in existing_cfgs:
                            dirty_cfgs.append(cfg)
                            dirty_cfgs.append(cfg + ".bak-reseal")
                        txn.mark_dirty(dirty_cfgs)
                    reseal_res = mutate_ops.run_reseal(
                        runner,
                        boot_args=target_boot_args,
                        configs=existing_cfgs,
                        dry_run=False,
                    )
                    txn.mark_step("reseal_after_oc_patch", status="done")

            txn.mark_step("verify", status="done")
            txn.commit()
        except tx.RollbackError:
            raise
        except BaseException as exc:
            if not any(e.get("dirty") for e in txn.entries):
                txn.abort_before_change()
                raise common.OpsError(str(exc)) from exc
            try:
                rb = txn.rollback(reason=f"setup failed: {exc}")
            except tx.RollbackError as rb_exc:
                raise common.OpsError(
                    f"{exc}; automatic reverse rollback FAILED: {rb_exc}; "
                    f"evidence preserved at {txn.backup_dir}; "
                    f"recovery: {tx.recovery_command(runner, txn.backup_dir)}"
                ) from exc
            raise common.OpsError(
                f"{exc}; automatic reverse rollback restored "
                f"{len(rb.get('entries', []))} artifact(s) from {txn.backup_dir}; "
                f"recovery: {tx.recovery_command(runner, txn.backup_dir)}"
            ) from exc

        rollback_cmd = tx.recovery_command(runner, txn.backup_dir)
        next_steps = [
            "Reboot into macOS after a successful install: sudo reboot",
            "Verify the stack after reboot: ./nullarc-ctl doctor",
            f"Rollback setup transaction if needed: {rollback_cmd}",
        ]
        return {
            "command": "setup",
            "dry_run": False,
            "applied": True,
            "release_dir": rel_abs,
            "release_verification": rel_verify,
            "preflight": pre,
            "oc_patch": oc_applied,
            "repatch": repatch_res,
            "daemon_consolidate": daemon_res,
            "reseal": reseal_res,
            "target_boot_args": target_boot_args,
            "backup_dir": txn.backup_dir,
            "backup_planned": False,
            "manifest_path": txn.manifest_path,
            "transaction": {
                "schema": txn.data.get("schema"),
                "status": txn.data.get("status"),
                "backup_dir": txn.backup_dir,
                "manifest_path": txn.manifest_path,
                "entry_count": len(txn.entries),
                "dirty_entries": sum(1 for e in txn.entries if e.get("dirty")),
                "absent_originals": [
                    e["system_path"] for e in txn.entries
                    if e.get("kind") == "missing" and not e.get("auto_parent")
                ],
                "steps": [s.get("step") for s in txn.data.get("steps", [])],
                "capability_preflight": capability,
            },
            "next_steps": next_steps,
            "rollback_command": rollback_cmd,
            "recovery_command": rollback_cmd,
            "rollback_command_verified": True,
            "recovered_interrupted": recovered,
        }
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


def _strip_root_path(runner: common.CommandRunner, path: str) -> str:
    root = runner.root
    if root:
        root_abs = os.path.abspath(root).rstrip("/")
        path_abs = os.path.abspath(path)
        if path_abs == root_abs or path_abs.startswith(root_abs + "/"):
            rel = path_abs[len(root_abs):]
            return rel if rel.startswith("/") else "/" + rel
    return path


def format_setup_text(report: dict[str, Any], *, color: bool = False) -> str:
    mode = "DRY-RUN (no mutations)" if report.get("dry_run") else "APPLIED"
    pre = report.get("preflight") or {}
    rv = report.get("release_verification") or {}
    lines = [
        f"nullarc-ctl setup [{mode}]",
        f"  Release dir: {report.get('release_dir')}",
        f"  Manifest:    {rv.get('manifest', {}).get('verified_count', 0)} files verified; "
        f"codesign verified {rv.get('codesign_verified_count', 0)} staged target(s)",
        f"  Preflight:   {'READY' if pre.get('ready') else 'NOT READY'} "
        f"(PASS={pre.get('counts', {}).get('PASS', 0)} "
        f"WARN={pre.get('counts', {}).get('WARN', 0)} "
        f"FAIL={pre.get('counts', {}).get('FAIL', 0)})",
        "",
        "Workflow steps:",
        "  1. preflight checklist",
        f"  2. release integrity (MANIFEST.txt + codesign) — PASS",
        f"  3. system install (PhxGPU, NMTrustList, AuxKC 5-kext guard) — "
        f"{'planned' if report.get('dry_run') else 'applied'}",
    ]
    if report.get("daemon_consolidate") is not None:
        lines.append(
            f"  4. daemon-consolidate — {'planned' if report.get('dry_run') else 'applied'}"
        )
    if report.get("oc_patch") is not None:
        lines.append(
            f"  5. OpenCore EFI patch — {'planned' if report.get('dry_run') else 'applied'}"
        )
    if report.get("target_boot_args") is not None:
        lines.append(
            f"  6. boot_args_sha256 reseal target: {report.get('target_boot_args')!r}"
        )
    if report.get("backup_dir"):
        lines.append(
            f"  Backup: {report.get('backup_dir')} "
            f"({'planned' if report.get('dry_run') else 'durable manifest written before first change'})"
        )
    if report.get("rollback_command"):
        lines.append(f"  Rollback: {report.get('rollback_command')}")
    if report.get("recovered_interrupted"):
        lines.append(f"  Recovered interrupted setup: {report['recovered_interrupted'].get('action')}")

    if report.get("oc_patch") is not None:
        lines.append("")
        lines.append(format_oc_patch_text(report["oc_patch"], color=color))

    lines.append("")
    lines.append("Next steps:")
    for idx, step in enumerate(report.get("next_steps", []), start=1):
        lines.append(f"  {idx}. {step}")
    return "\n".join(lines)
