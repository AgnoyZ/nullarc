# SPDX-License-Identifier: MIT
"""PhxGPU snapshot and macOS-OTA recovery.

A macOS minor update rebuilds
``/System/Library/CoreServices/CoreTypes.bundle/Contents/Library`` and deletes
``PhxGPU`` (the Metal plugin plus Mesa).  Without it WindowServer aborts with
"Failed to create MetalDevice" and the desktop falls back to the firmware
framebuffer (upstream PR #43, observed 26.7.2 -> 26.7.3).

The installer keeps a verified copy under
``/private/var/db/nullarc-installer/ota-phxgpu/`` (Data volume) with a SHA-256
and CDHash manifest.  ``nullarc-ctl restore-phxgpu`` detects a missing or
incomplete tree, restores it atomically from that copy, validates its
signature, repairs the ``/Library/GPUBundles`` aliases and the
``nvrm610.conf`` hardlink, and cross-checks the restored CDHashes against
``NMTrustList.kext``.

Everything here is root-mapped (``--root``) and every mutating system command
goes through :class:`model.Runner`, so the recovery path is exercised offline.
"""

from __future__ import annotations

import json
import os
import shutil
import stat
import time
from typing import Any

from . import model
from . import trust
from .manifest import Transaction

OTA_SCHEMA = "nullarc-ota-phxgpu/1"
# Missing any of these means the OTA wiped or half-rebuilt the tree.
REQUIRED_RELATIVE = (
    "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
    "nvmtl/nvrm610.conf",
)
_CACHE_DIR_NAMES = frozenset({"aircache", "spvcache"})


class OtaError(RuntimeError):
    pass


def _gpu_dir(root: str) -> str:
    return model.rooted(root, model.PHXGPU)


def _backup_dir(root: str) -> str:
    return model.rooted(root, model.OTA_BACKUP)


def _skip_dir(name: str) -> bool:
    return name in _CACHE_DIR_NAMES or name.startswith(".")


def _skip_file(name: str) -> bool:
    return name.startswith("._") or name in (".DS_Store",)


def _walk_entries(base: str) -> list[dict[str, Any]]:
    """Every regular file and symlink under ``base`` (cache/AppleDouble excluded)."""
    entries: list[dict[str, Any]] = []
    base = os.path.abspath(base)
    for dirpath, dirnames, filenames in os.walk(base, followlinks=False):
        kept_dirs = []
        for name in sorted(dirnames):
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, base)
            if os.path.islink(path):
                entries.append({"rel": rel, "kind": "symlink", "target": os.readlink(path)})
            elif _skip_dir(name):
                continue
            else:
                kept_dirs.append(name)
        dirnames[:] = kept_dirs
        for name in sorted(filenames):
            if _skip_file(name):
                continue
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, base)
            st = os.lstat(path)
            if stat.S_ISLNK(st.st_mode):
                entries.append({"rel": rel, "kind": "symlink", "target": os.readlink(path)})
            elif stat.S_ISREG(st.st_mode):
                entries.append({
                    "rel": rel,
                    "kind": "file",
                    "sha256": model.sha256_file(path),
                    "size": st.st_size,
                    "mode": stat.S_IMODE(st.st_mode),
                    "cdhash": trust.compute_cdhash(path),
                })
    return entries


def _copy_entries(src_base: str, dst_base: str, entries: list[dict[str, Any]]) -> None:
    for entry in entries:
        src = os.path.join(src_base, entry["rel"])
        dst = os.path.join(dst_base, entry["rel"])
        model.ensure_dir(os.path.dirname(dst))
        if entry["kind"] == "symlink":
            if os.path.lexists(dst):
                model.remove_path(dst)
            os.symlink(entry["target"], dst)
        else:
            shutil.copy2(src, dst)
            if entry.get("mode") is not None:
                os.chmod(dst, entry["mode"])


def _replace_dir(tmp: str, target: str) -> None:
    """Publish ``tmp`` at ``target`` atomically where the filesystem allows it."""
    if os.path.lexists(target):
        if model.rename_swap(tmp, target):
            model.remove_path(tmp)
            return
        old = "%s.nullarc-old.%d" % (target, os.getpid())
        model.remove_path(old)
        os.rename(target, old)
        try:
            os.rename(tmp, target)
        except OSError:
            if not os.path.lexists(target):
                os.rename(old, target)
            raise
        model.remove_path(old)
    else:
        model.ensure_dir(os.path.dirname(target))
        os.rename(tmp, target)


def create_snapshot(root: str) -> dict[str, Any]:
    """Capture the installed PhxGPU tree and its manifest under ``OTA_BACKUP``."""
    gpu = _gpu_dir(root)
    if not os.path.isdir(gpu):
        return {"skipped": True, "reason": "PhxGPU absent", "path": model.OTA_BACKUP}
    entries = _walk_entries(gpu)
    manifest = {
        "schema": OTA_SCHEMA,
        "created_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "source_root": model.PHXGPU,
        "entries": entries,
        "summary": {
            "files": sum(1 for e in entries if e["kind"] == "file"),
            "symlinks": sum(1 for e in entries if e["kind"] == "symlink"),
            "cdhashes": sum(1 for e in entries if e.get("cdhash")),
        },
    }
    backup = _backup_dir(root)
    tmp = "%s.nullarc-new.%d" % (backup, os.getpid())
    model.remove_path(tmp)
    model.ensure_dir(tmp)
    try:
        _copy_entries(gpu, os.path.join(tmp, "PhxGPU"), entries)
        with open(os.path.join(tmp, "manifest.json"), "w", encoding="utf-8") as fh:
            json.dump(manifest, fh, indent=2, sort_keys=True)
            fh.write("\n")
        _replace_dir(tmp, backup)
    finally:
        model.remove_path(tmp)
    return {"path": model.OTA_BACKUP, "manifest": manifest["summary"],
            "created_utc": manifest["created_utc"]}


def load_manifest(root: str) -> dict[str, Any]:
    path = os.path.join(_backup_dir(root), "manifest.json")
    if not os.path.isfile(path):
        raise OtaError("no PhxGPU OTA snapshot at %s" % _backup_dir(root))
    with open(path, "r", encoding="utf-8") as fh:
        try:
            manifest = json.load(fh)
        except ValueError as exc:
            raise OtaError("OTA snapshot manifest is not valid JSON: %s" % exc) from exc
    if manifest.get("schema") != OTA_SCHEMA:
        raise OtaError("unknown OTA snapshot schema %r" % manifest.get("schema"))
    return manifest


def verify_backup(root: str, manifest: dict[str, Any] | None = None) -> list[str]:
    """Return every way the snapshot copy differs from its manifest."""
    manifest = manifest or load_manifest(root)
    base = os.path.join(_backup_dir(root), "PhxGPU")
    failures: list[str] = []
    for entry in manifest.get("entries", []):
        path = os.path.join(base, entry["rel"])
        if not os.path.lexists(path):
            failures.append("%s: missing from the snapshot" % entry["rel"])
            continue
        if entry["kind"] == "symlink":
            if not os.path.islink(path) or os.readlink(path) != entry.get("target"):
                failures.append("%s: symlink differs" % entry["rel"])
        elif model.sha256_file(path) != entry.get("sha256"):
            failures.append("%s: sha256 differs" % entry["rel"])
    return failures


def current_status(root: str, manifest: dict[str, Any] | None = None) -> dict[str, Any]:
    gpu = _gpu_dir(root)
    missing = [rel for rel in REQUIRED_RELATIVE if not os.path.lexists(os.path.join(gpu, rel))]
    drift: list[str] = []
    if manifest is not None:
        for entry in manifest.get("entries", []):
            path = os.path.join(gpu, entry["rel"])
            if not os.path.lexists(path):
                drift.append("%s: missing" % entry["rel"])
                continue
            if entry["kind"] == "symlink":
                if not os.path.islink(path) or os.readlink(path) != entry.get("target"):
                    drift.append("%s: symlink differs" % entry["rel"])
            elif model.sha256_file(path) != entry.get("sha256"):
                drift.append("%s: sha256 differs" % entry["rel"])
    return {"gpu": model.PHXGPU, "present": os.path.isdir(gpu), "missing": missing,
            "drift": drift, "complete": not missing, "healthy": not missing and not drift}


def _repair_symlink(txn: Transaction, root: str, rel: str, target: str) -> dict[str, Any]:
    path = model.rooted(root, rel)
    kind = model.kind_of(path)
    if kind == "dir":
        # A real directory is an alternate installed layout (the live nvmtl
        # alias is one); never replace user data.
        return {"path": rel, "action": "kept-directory"}
    if kind == "symlink" and model.realpath_or_none(path) == os.path.realpath(target):
        return {"path": rel, "action": "ok"}
    txn.snapshot("ota-phxgpu", rel)
    model.remove_path(path)
    model.ensure_dir(os.path.dirname(path))
    os.symlink(target, path)
    if model.realpath_or_none(path) != os.path.realpath(target):
        raise OtaError("%s does not resolve to %s after repair" % (rel, target))
    return {"path": rel, "action": "repaired"}


def _repair_conf_hardlink(txn: Transaction, root: str) -> dict[str, Any]:
    canonical = model.rooted(root, model.NVRM_CONF)
    alias = model.rooted(root, model.NVRM_CONF_ALIAS)
    if not os.path.exists(canonical):
        return {"path": model.NVRM_CONF_ALIAS, "action": "canonical-missing"}
    if not os.path.isdir(os.path.dirname(alias)):
        return {"path": model.NVRM_CONF_ALIAS, "action": "alias-dir-missing"}
    if os.path.exists(alias):
        if os.stat(alias).st_ino == os.stat(canonical).st_ino:
            return {"path": model.NVRM_CONF_ALIAS, "action": "ok"}
        # A different inode is a broken hardlink: replace it with a link to
        # the canonical file (the canonical inode is never touched).
        txn.snapshot("ota-phxgpu", model.NVRM_CONF_ALIAS)
        model.remove_path(alias)
    else:
        txn.snapshot("ota-phxgpu", model.NVRM_CONF_ALIAS)
    os.link(canonical, alias)
    if os.stat(alias).st_ino != os.stat(canonical).st_ino:
        raise OtaError("nvrm610.conf alias is not a hardlink after repair")
    return {"path": model.NVRM_CONF_ALIAS, "action": "relinked"}


def restore(ctx, *, check_only: bool = False, dry_run: bool = False) -> dict[str, Any]:
    """Restore PhxGPU from the verified snapshot.  Returns a JSON-able report."""
    manifest = load_manifest(ctx.root)
    backup_failures = verify_backup(ctx.root, manifest)
    if backup_failures:
        raise OtaError("OTA snapshot is corrupt; refusing to restore:\n  " +
                       "\n  ".join(backup_failures))
    before = current_status(ctx.root, manifest)
    report: dict[str, Any] = {
        "tool": "nullarc-installer",
        "command": "restore-phxgpu",
        "root": ctx.root or "/",
        "backup": model.OTA_BACKUP,
        "check_only": check_only,
        "dry_run": dry_run,
        "before": before,
        "snapshot": manifest.get("summary", {}),
        "restored": False,
        "repairs": [],
        "trust": None,
        "issues": [],
    }
    if before["healthy"]:
        report["status"] = "healthy"
        report["trust"] = trust.trust_status(
            ctx.root, ota_manifest=os.path.join(_backup_dir(ctx.root), "manifest.json"))
        return report
    if check_only:
        report["status"] = "needs-restore"
        return report
    if dry_run:
        report["status"] = "would-restore"
        return report

    txn = Transaction(ctx.backup_root or model.rooted(ctx.root, model.PKG_ROOT),
                      ctx.root, verbose=ctx.verbose)
    txn.snapshot("ota-phxgpu", model.PHXGPU)
    txn.snapshot("ota-phxgpu", model.PLUGIN_ALIAS)
    txn.snapshot("ota-phxgpu", model.NVMTL_ALIAS)

    gpu = _gpu_dir(ctx.root)
    tmp = os.path.join(os.path.dirname(gpu), ".PhxGPU.nullarc-new.%d" % os.getpid())
    model.remove_path(tmp)
    model.ensure_dir(tmp)
    try:
        _copy_entries(os.path.join(_backup_dir(ctx.root), "PhxGPU"), tmp, manifest["entries"])
        # Re-verify what we are about to publish, not only what we copied from.
        for entry in manifest.get("entries", []):
            path = os.path.join(tmp, entry["rel"])
            if entry["kind"] == "file" and model.sha256_file(path) != entry.get("sha256"):
                raise OtaError("staged %s does not match the snapshot" % entry["rel"])
        plugin = os.path.join(tmp, "NVMTLDriver.bundle")
        verify = model.codesign_verify(ctx.runner, plugin, deep=True)
        if not verify.ok:
            raise OtaError("restored NVMTLDriver.bundle fails codesign --verify --deep --strict: %s" %
                           (verify.stderr or verify.stdout).strip())
        _replace_dir(tmp, gpu)
    finally:
        model.remove_path(tmp)
    report["restored"] = True
    txn.mark(["ota-phxgpu"])

    report["repairs"].append(_repair_symlink(
        txn, ctx.root, model.PLUGIN_ALIAS, os.path.join(gpu, "NVMTLDriver.bundle")))
    report["repairs"].append(_repair_symlink(
        txn, ctx.root, model.NVMTL_ALIAS, os.path.join(gpu, "nvmtl")))
    report["repairs"].append(_repair_conf_hardlink(txn, ctx.root))
    txn.write_metadata()

    report["after"] = current_status(ctx.root, manifest)
    report["trust"] = trust.trust_status(
        ctx.root, ota_manifest=os.path.join(_backup_dir(ctx.root), "manifest.json"))
    if report["trust"].get("present") and report["trust"].get("ok") is False:
        report["issues"].append(
            "restored PhxGPU CDHashes do not match NMTrustList.kext "
            "(missing=%d extra=%d unreadable=%d)" % (
                len(report["trust"]["missing"]), len(report["trust"]["extra"]),
                len(report["trust"]["unreadable"])))
    report["status"] = "restored" if not report["issues"] else "restored-with-drift"
    return report


def format_text(report: dict[str, Any]) -> str:
    lines = ["restore-phxgpu (root=%s)" % report["root"],
             "  snapshot : %s" % report["backup"],
             "  status   : %s" % report["status"]]
    before = report.get("before") or {}
    if before.get("missing"):
        lines.append("  missing  : %s" % ", ".join(before["missing"]))
    if before.get("drift"):
        lines.append("  drift    : %d path(s)" % len(before["drift"]))
    if report.get("restored"):
        lines.append("  restored : PhxGPU from the verified snapshot")
    for repair in report.get("repairs", []):
        lines.append("  repair   : %s %s" % (repair["path"], repair["action"]))
    trust_report = report.get("trust") or {}
    if trust_report:
        lines.append("  trust    : %s" % (
            "no NMTrustList.kext" if not trust_report.get("present") else
            "ok" if trust_report.get("ok") else "DRIFT"))
        for key in ("missing", "extra", "stale", "unreadable"):
            if trust_report.get(key):
                lines.append("    %-10s %s" % (key + ":", ", ".join(trust_report[key])))
    for issue in report.get("issues", []):
        lines.append("  [!!] %s" % issue)
    return "\n".join(lines)


def report_json(report: dict[str, Any]) -> str:
    return json.dumps(report, indent=2, sort_keys=True)