# SPDX-License-Identifier: MIT
"""Read-only inventory of a nullarc installation.

Nothing in this module writes to the filesystem.  Every system command is run
through :class:`model.Runner`, so the same code audits a live Mac and a fake
``--root`` in the offline test suite.
"""

from __future__ import annotations

import glob
import json
import os
import platform
import re
import subprocess
from typing import Any

from . import __version__
from . import model
from . import trust

_LOADED_RE = re.compile(
    r"^\s*\d+\s+\d+\s+\S+\s+\S+\s+\S+\s+(?P<id>\S+)\s+\((?P<version>[^)]*)\)\s+"
    r"(?P<uuid>[0-9A-Fa-f-]{36})"
)


def _codesign_report(runner: model.Runner, path: str) -> dict[str, Any]:
    info = model.codesign_identify(runner, path)
    verify = model.codesign_verify(runner, path, deep=True)
    return {
        "identifier": info.get("Identifier", ""),
        "cdhash": info.get("CDHash", ""),
        "signature": info.get("Signature", ""),
        "verified": verify.ok,
        "verify_output": (verify.stderr or verify.stdout).strip(),
    }


def _file_report(path: str) -> dict[str, Any]:
    kind = model.kind_of(path)
    report: dict[str, Any] = {"path": path, "kind": kind, "exists": kind != "missing"}
    if kind == "file":
        st = os.stat(path)
        report.update({
            "sha256": model.sha256_file(path),
            "size": st.st_size,
            "inode": st.st_ino,
            "nlink": st.st_nlink,
            "mode": oct(st.st_mode & 0o7777),
        })
    elif kind == "symlink":
        report["target"] = os.readlink(path)
        report["realpath"] = model.realpath_or_none(path)
    return report


def _auxkc_report(runner: model.Runner, path: str) -> dict[str, Any]:
    report: dict[str, Any] = {"path": path, "exists": os.path.exists(path)}
    if not os.path.exists(path):
        return report
    try:
        entries = model.kmutil_inspect(runner, path)
    except model.ToolError as exc:
        report["error"] = str(exc)
        return report
    third_party = []
    nullarc = []
    for bundle_id, info in sorted(entries.items()):
        row = {"bundle_id": bundle_id, "version": info.get("version", ""),
               "path": info.get("path", "")}
        (nullarc if model.is_nullarc_bundle_id(bundle_id) else third_party).append(row)
    report.update({
        "third_party": third_party,
        "nullarc": nullarc,
        # Everything here must survive an AuxKC rebuild.
        "preserved_candidates": [row["bundle_id"] for row in third_party],
        "count": len(entries),
    })
    return report


def _loaded_kexts(runner: model.Runner) -> list[dict[str, str]]:
    result = runner.run("KMUTIL_BIN", ["showloaded", "--list-only"], check=False)
    if not result.ok:
        result = runner.run("KEXTSTAT_BIN", [], check=False)
    rows: list[dict[str, str]] = []
    for line in result.stdout.splitlines():
        match = _LOADED_RE.match(line)
        if match:
            rows.append({"id": match.group("id"), "version": match.group("version"),
                         "uuid": match.group("uuid"), "nullarc": model.is_nullarc_bundle_id(match.group("id"))})
    return rows


def _scan_backups(root: str) -> list[dict[str, Any]]:
    """Find ``/private/var/db/nullarc-*`` backup/rollback directories."""
    db = model.rooted(root, "/private/var/db")
    found: list[dict[str, Any]] = []
    try:
        entries = sorted(os.scandir(db), key=lambda e: e.name)
    except OSError:
        return found
    for entry in entries:
        if not entry.name.startswith("nullarc-") or not entry.is_dir(follow_symlinks=False):
            continue
        scripts: list[str] = []
        manifests: list[str] = []
        for pattern, bucket in (("rollback*.sh", scripts), ("manifest.json", manifests),
                                ("manifest.tsv", manifests)):
            bucket.extend(sorted(glob.glob(os.path.join(entry.path, pattern))))
            bucket.extend(sorted(p for p in glob.glob(os.path.join(entry.path, "*", pattern))
                                 if os.path.basename(os.path.dirname(p)) != "ota-phxgpu"))
        row: dict[str, Any] = {"dir": entry.path, "rollback_scripts": [], "manifests": manifests}
        for script in scripts:
            try:
                proc = subprocess.run(["bash", "-n", script], capture_output=True, text=True, timeout=15)
                verdict = "PASS" if proc.returncode == 0 else "FAIL"
                detail = (proc.stderr or "").strip()
            except OSError as exc:
                verdict, detail = "UNREADABLE", str(exc)
            except subprocess.TimeoutExpired:
                verdict, detail = "TIMEOUT", ""
            row["rollback_scripts"].append({"path": script, "bash_n": verdict, "detail": detail})
        # Hundreds of historical trial directories exist on the reference
        # machine; only those that actually carry a rollback record matter.
        if row["rollback_scripts"] or row["manifests"]:
            found.append(row)
    return found


def collect_audit(root: str, runner: model.Runner) -> dict[str, Any]:
    plugin = model.rooted(root, model.PLUGIN_BUNDLE)
    plugin_bin = model.rooted(root, model.PLUGIN_BIN)
    alias = model.rooted(root, model.PLUGIN_ALIAS)
    conf = model.rooted(root, model.NVRM_CONF)
    conf_alias = model.rooted(root, model.NVRM_CONF_ALIAS)
    vcnvt = model.rooted(root, model.PHXVCNVT)
    kext = model.rooted(root, model.PHXACCEL_KEXT)
    auxkc = model.rooted(root, model.AUXKC)
    efi_mount = model.rooted(root, "/Volumes/EFI")
    efi_kext = os.path.join(efi_mount, "EFI/OC/Kexts/PhxBringup.kext")

    sip_info = model.sip_detail(runner)
    data: dict[str, Any] = {
        "tool": "nullarc-installer",
        "version": __version__,
        "root": root or "/",
        "platform": {
            "system": platform.system(),
            "release": platform.release(),
            "product_version": platform.mac_ver()[0] or platform.release(),
            "sip": sip_info["status"],
            "sip_relaxed": sip_info["relaxed"],
            "sip_detail": sip_info,
            "sip_flags": sip_info["flags"],
            "sip_nvram_protections": sip_info["nvram_protections"],
        },
        "components": {},
        "auxkc": _auxkc_report(runner, auxkc),
        "loaded_kexts": _loaded_kexts(runner),
        "daemons": {},
        "kill_switches": {},
        "backups": _scan_backups(root),
        "issues": [],
        "warnings": [],
    }

    # -- Metal plugin ------------------------------------------------------
    nvmtl: dict[str, Any] = {
        "bundle": _file_report(plugin),
        "binary": _file_report(plugin_bin),
        "alias": _file_report(alias),
    }
    if os.path.exists(plugin_bin):
        nvmtl["codesign"] = _codesign_report(runner, plugin)
    if model.kind_of(alias) == "symlink":
        nvmtl["alias"]["resolves_to"] = model.realpath_or_none(alias)
        nvmtl["alias"]["ok"] = (model.realpath_or_none(alias) == model.realpath_or_none(plugin))
        if not nvmtl["alias"]["ok"]:
            data["issues"].append("NVMTLDriver alias does not resolve to the PhxGPU bundle")
    nvmtl["vcnvt"] = _file_report(vcnvt)
    data["components"]["nvmtl"] = nvmtl

    # -- nvrm610.conf hardlink --------------------------------------------
    conf_report: dict[str, Any] = {
        "canonical": _file_report(conf),
        "partner": _file_report(conf_alias),
    }
    if conf_report["canonical"]["kind"] == "file" and conf_report["partner"]["kind"] == "file":
        ino_c = conf_report["canonical"]["inode"]
        ino_p = conf_report["partner"]["inode"]
        same = ino_c == ino_p
        alias_same_realpath = model.realpath_or_none(conf) == model.realpath_or_none(conf_alias)
        conf_report["same_inode"] = same
        conf_report["same_content"] = (conf_report["canonical"]["sha256"] ==
                                       conf_report["partner"]["sha256"])
        conf_report["relation"] = ("directory-alias" if same and alias_same_realpath else
                                   "hardlink" if same else "broken")
        if not same:
            data["issues"].append("nvrm610.conf partner has a different inode (hardlink broken)")
        elif not conf_report["same_content"]:
            data["issues"].append("nvrm610.conf partner content differs")
    data["components"]["nvrm-conf"] = conf_report

    # -- PhxAccel kext -----------------------------------------------------
    phxaccel: dict[str, Any] = {"path": kext, "exists": os.path.exists(kext)}
    info_plist = os.path.join(kext, "Contents/Info.plist")
    if os.path.exists(info_plist):
        proc = runner.run("PLUTIL_BIN", ["-extract", "CFBundleIdentifier", "raw", "-o", "-", info_plist],
                          check=False)
        phxaccel["bundle_id"] = (proc.stdout or "").strip() if proc.ok else ""
        proc = runner.run("PLUTIL_BIN", ["-extract", "CFBundleShortVersionString", "raw", "-o", "-", info_plist],
                          check=False)
        phxaccel["version"] = (proc.stdout or "").strip() if proc.ok else ""
        phxaccel["codesign"] = _codesign_report(runner, kext)
    binary = os.path.join(kext, "Contents/MacOS/PhxAccel")
    if os.path.exists(binary):
        phxaccel["binary_sha256"] = model.sha256_file(binary)
    data["components"]["phxaccel"] = phxaccel

    # -- strict AMFI: NMTrust + NMTrustList ---------------------------------
    nmtrust_list = model.rooted(root, model.NMTRUST_LIST_KEXT)
    nmtrust_kext = model.rooted(root, model.NMTRUST_KEXT)
    list_info = os.path.join(nmtrust_list, "Contents/Info.plist")
    nmtrust: dict[str, Any] = {
        "list_kext": _file_report(nmtrust_list),
        "kext": _file_report(nmtrust_kext),
        "list_info": _file_report(list_info),
        "bundle_id": trust.list_bundle_id(list_info) if os.path.isfile(list_info) else "",
        "auxkc_membership": {},
    }
    ota_manifest = os.path.join(model.rooted(root, model.OTA_BACKUP), "manifest.json")
    nmtrust["trust"] = trust.trust_status(root, ota_manifest=ota_manifest)
    nullarc_ids = {row["bundle_id"] for row in data["auxkc"].get("nullarc", [])}
    for bundle_id in ("com.nullarc.NMTrustList", "com.nullarc.NMTrust"):
        nmtrust["auxkc_membership"][bundle_id] = bundle_id in nullarc_ids
    status = nmtrust["trust"]
    if status.get("present"):
        if nmtrust["bundle_id"] != "com.nullarc.NMTrustList":
            data["issues"].append(
                "NMTrustList.kext has the wrong CFBundleIdentifier %r" % nmtrust["bundle_id"])
        if status.get("missing"):
            data["issues"].append(
                "NMTrustList.kext is missing CDHashes for %d installed image(s)" %
                len(status["missing"]))
        if status.get("extra"):
            data["issues"].append(
                "NMTrustList.kext lists %d CDHash(es) that match no installed image" %
                len(status["extra"]))
        if status.get("stale"):
            data["issues"].append(
                "NMTrustList.kext carries %d stale CDHash(es) from an older PhxGPU snapshot" %
                len(status["stale"]))
        if status.get("unreadable"):
            data["issues"].append(
                "NMTrustList.kext cannot be verified: %d image(s) are unsigned/unreadable" %
                len(status["unreadable"]))
    elif os.path.isdir(nmtrust_kext):
        data["issues"].append(
            "NMTrust.kext is installed but NMTrustList.kext is missing (strict AMFI would "
            "reject every driver image)")
    if os.path.isdir(nmtrust_kext) and not nmtrust["auxkc_membership"]["com.nullarc.NMTrust"]:
        data["warnings"].append(
            "NMTrust.kext is present in /Library/Extensions but is not an AuxKC member")
    data["components"]["nmtrust-list"] = nmtrust

    # -- EFI ---------------------------------------------------------------
    efi: dict[str, Any] = {
        "mount_point": efi_mount,
        # A stale /Volumes/EFI directory is not a mounted volume: require a
        # real mountpoint on a live root (a fake root has no mount table).
        "mounted": (os.path.isdir(os.path.join(efi_mount, "EFI/OC")) and
                    (bool(root) or os.path.ismount(efi_mount))),
        "kext_path": efi_kext,
        "kext_exists": os.path.exists(efi_kext),
        "nmtrust_kext_path": os.path.join(efi_mount, "EFI/OC/Kexts/NMTrust.kext"),
    }
    efi["nmtrust_kext_exists"] = os.path.exists(efi["nmtrust_kext_path"])
    efibin = os.path.join(efi_kext, "Contents/MacOS/PhxBringup")
    if os.path.exists(efibin):
        efi["binary_sha256"] = model.sha256_file(efibin)
        efi["codesign"] = _codesign_report(runner, efi_kext)
    if not efi["mounted"]:
        efi["note"] = "EFI volume not mounted; read-only audit did not mount it"
    data["components"]["phxbringup-efi"] = efi

    # -- daemons -----------------------------------------------------------
    launch = model.rooted(root, model.LAUNCHDAEMONS)
    present = []
    legacy_present = []
    guards_present = []
    unmanaged = []
    try:
        names = sorted(n for n in os.listdir(launch) if n.endswith(".plist"))
    except OSError:
        names = []
    for name in names:
        if name in model.NULLARC_DAEMONS:
            present.append(name)
        elif name in model.GUARD_DAEMONS:
            guards_present.append(name)
        elif name in model.LEGACY_DAEMONS:
            legacy_present.append(name)
        elif name.startswith("local.nullarc.") or name == "local.phxboot.plist":
            unmanaged.append(name)
    if legacy_present:
        data["warnings"].append(
            "legacy daemon %s is present; v0.4.0 uses local.phxv2startup.plist "
            "(uninstall or migrate removes it safely)" % ", ".join(legacy_present))
    support = model.rooted(root, model.NULLARC_SUPPORT)
    scripts = {}
    for name in model.NULLARC_DAEMON_SCRIPTS:
        scripts[name] = os.path.exists(os.path.join(support, name))
    assets = {}
    for name in model.NULLARC_DAEMON_ASSETS:
        assets[name] = os.path.exists(os.path.join(support, name))
    guard_scripts = {}
    for name in model.GUARD_SCRIPTS:
        guard_scripts[name] = os.path.exists(os.path.join(support, name))
    data["daemons"] = {"managed_present": present, "legacy_present": legacy_present,
                       "guard_present": guards_present,
                       "unmanaged_nullarc": unmanaged, "support_dir": support,
                       "support_scripts": scripts, "support_assets": assets,
                       "guard_scripts": guard_scripts}

    # -- kill switches -----------------------------------------------------
    for path in model.KILL_SWITCHES:
        data["kill_switches"][os.path.basename(path)] = os.path.exists(model.rooted(root, path))

    # -- rollback backups --------------------------------------------------
    bad = [s for row in data["backups"] for s in row["rollback_scripts"]
           if s["bash_n"] != "PASS"]
    if bad:
        data["issues"].append("%d existing rollback script(s) fail bash -n" % len(bad))

    data["ok"] = not data["issues"]
    return data


def _mark(ok: bool | None) -> str:
    if ok is True:
        return "[ok]"
    if ok is False:
        return "[!!]"
    return "[--]"


def render_text(data: dict[str, Any]) -> str:
    out: list[str] = []
    add = out.append
    add("nullarc installer audit  (root=%s)" % data["root"])
    plat = data["platform"]
    add("== platform")
    add("  system       : %s %s" % (plat["system"], plat["product_version"]))
    add("  SIP          : %s%s" % (
        plat["sip"], " (relaxed)" if plat.get("sip_relaxed") else ""))
    detail = plat.get("sip_detail") or {}
    if detail:
        add("  SIP flags    : kext_signing=%s filesystem_protections=%s nvram_protections=%s" % (
            detail.get("kext_signing", "unknown"),
            detail.get("filesystem_protections", "unknown"),
            detail.get("nvram_protections", "unknown")))
    add("  tool version : %s" % data["version"])

    add("== components")
    nvmtl = data["components"]["nvmtl"]
    bin_ = nvmtl["binary"]
    if bin_["exists"]:
        cs = nvmtl.get("codesign", {})
        add("  %s NVMTLDriver  sha256=%s cdhash=%s codesign=%s" % (
            _mark(cs.get("verified")), bin_["sha256"][:16], (cs.get("cdhash") or "-")[:16],
            "PASS" if cs.get("verified") else "FAIL"))
    else:
        add("  [--] NVMTLDriver missing at %s" % bin_["path"])
    alias = nvmtl["alias"]
    if alias["kind"] == "symlink":
        add("       alias %s -> %s %s" % (alias["path"], alias.get("target", ""),
                                          "OK" if alias.get("ok") else "BROKEN"))
    vcnvt = nvmtl["vcnvt"]
    add("  %s libphxvcnvt.dylib %s" % (_mark(vcnvt["exists"]),
                                      vcnvt.get("sha256", "absent")[:16]))

    conf = data["components"]["nvrm-conf"]
    c, p = conf["canonical"], conf["partner"]
    if c["kind"] == "file" and p["kind"] == "file":
        add("  %s nvrm610.conf sha256=%s inode=%d %s partner-inode=%d %s" % (
            _mark(conf.get("same_inode", False)), c["sha256"][:16], c["inode"],
            "same-inode" if conf.get("same_inode") else "DIFFERENT-INODE", p["inode"],
            "same-content" if conf.get("same_content") else "CONTENT-DIFFERS"))
    else:
        add("  [--] nvrm610.conf canonical=%s partner=%s" % (c["kind"], p["kind"]))

    acc = data["components"]["phxaccel"]
    if acc["exists"]:
        cs = acc.get("codesign", {})
        add("  %s PhxAccel.kext id=%s version=%s codesign=%s" % (
            _mark(cs.get("verified")), acc.get("bundle_id", "?"), acc.get("version", "?"),
            "PASS" if cs.get("verified") else "FAIL"))
    else:
        add("  [--] PhxAccel.kext missing")

    nmtrust = data["components"]["nmtrust-list"]
    status = nmtrust.get("trust") or {}
    if status.get("present"):
        add("  %s NMTrustList.kext cdhashes=%d missing=%d extra=%d stale=%d" % (
            _mark(status.get("ok")),
            len(status.get("cdhashes", [])), len(status.get("missing", [])),
            len(status.get("extra", [])), len(status.get("stale", []))))
    elif nmtrust["list_kext"]["exists"]:
        add("  [!!] NMTrustList.kext present but unreadable")
    else:
        add("  [--] NMTrustList.kext absent (strict AMFI inactive or not installed)")
    if nmtrust["kext"]["exists"]:
        add("       NMTrust.kext present, AuxKC member=%s" %
            nmtrust["auxkc_membership"].get("com.nullarc.NMTrust"))

    efi = data["components"]["phxbringup-efi"]
    if efi["mounted"]:
        add("  %s PhxBringup.kext in EFI sha256=%s" % (
            _mark(efi.get("kext_exists")), efi.get("binary_sha256", "absent")[:16]))
        if efi.get("nmtrust_kext_exists"):
            add("       NMTrust.kext also in EFI")
    else:
        add("  [--] EFI volume not mounted (audit is read-only; install --dry-run never mounts)")

    aux = data["auxkc"]
    if aux.get("exists"):
        ids = ", ".join(r["bundle_id"] for r in aux.get("third_party", [])) or "(none)"
        add("== AuxKC third-party kexts (must be preserved)")
        add("  %s" % ids)
        if aux.get("nullarc"):
            add("  nullarc: %s" % ", ".join(r["bundle_id"] for r in aux["nullarc"]))
    else:
        add("== AuxKC %s" % ("unreadable: " + aux.get("error", "") if aux.get("error") else "absent"))

    add("== loaded kexts")
    for row in data["loaded_kexts"]:
        if row["nullarc"]:
            add("  %s (%s) %s" % (row["id"], row["version"], row["uuid"]))

    add("== daemons")
    add("  managed present : %s" % (", ".join(data["daemons"]["managed_present"]) or "(none)"))
    add("  legacy present  : %s" % (", ".join(data["daemons"].get("legacy_present") or []) or "(none)"))
    add("  unmanaged nullarc: %s" % (", ".join(data["daemons"]["unmanaged_nullarc"]) or "(none)"))
    missing_assets = [name for name, present in
                      data["daemons"].get("support_assets", {}).items() if not present]
    if missing_assets:
        add("  optional assets : %s" % ", ".join(missing_assets))

    add("== kill switches")
    for name, present in data["kill_switches"].items():
        # Absent is the normal, feature-enabled state; a present switch is a
        # deliberate operator action (neutral marker).
        add("  %s %s" % ("[--]" if present else "[ok]",
                          "%s present (feature disabled)" % name if present
                          else "%s absent (feature enabled)" % name))

    add("== rollback backups under /private/var/db/nullarc-*")
    if not data["backups"]:
        add("  (none)")
    for row in data["backups"]:
        if row["rollback_scripts"]:
            for script in row["rollback_scripts"]:
                add("  %s %s bash -n %s" % (_mark(script["bash_n"] == "PASS"),
                                            script["path"], script["bash_n"]))
        elif row["manifests"]:
            add("  [--] %s manifests=%d (no rollback script)" %
                (row["dir"], len(row["manifests"])))
    if data.get("warnings"):
        add("== warnings")
        for warning in data["warnings"]:
            add("  [--] %s" % warning)
    if data["issues"]:
        add("== issues")
        for issue in data["issues"]:
            add("  [!!] %s" % issue)
    else:
        add("== issues: none")
    return "\n".join(out)


def audit_json(data: dict[str, Any]) -> str:
    return json.dumps(data, indent=2, sort_keys=True)
