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

import calendar
import hashlib
import json
import os
import re
import shutil
import stat
import tempfile
import time
from typing import Any

from . import model
from . import trust
from . import upgrade_guard as guard
from .manifest import RollbackError, Transaction

OTA_SCHEMA = "nullarc-ota-phxgpu/1"
OTA_PENDING_SCHEMA = "nullarc-ota-pending/1"
OTA_FINISHED_SCHEMA = "nullarc-ota-finished/1"
STALE_PENDING_SECONDS = 14 * 24 * 3600
MAX_OTA_TRIES = 3
_INSTALL_DATA = "/macOS Install Data"
_PHXBOOT_OFF = model.GPU_SHARED + "/phxboot-off"
_BOOT_ARGS_CONFIGS = ("startup-config.m2.json", "startup-config.trial.json")
_DEVICE_RE = re.compile(r"^[A-Za-z0-9/_.-]+$")
_UUID_TEXT_RE = re.compile(r"^[A-Za-z0-9-]+$")
_DIGEST_RE = re.compile(r"^[0-9a-f]{64}$")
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


def _validate_rel(rel: object) -> str:
    if not isinstance(rel, str) or not rel or rel.startswith("/"):
        raise OtaError("OTA snapshot contains an invalid relative path: %r" % (rel,))
    if "\x00" in rel or os.path.normpath(rel) != rel:
        raise OtaError("OTA snapshot path is not normalised: %r" % (rel,))
    if any(part in ("", ".", "..") for part in rel.split("/")):
        raise OtaError("OTA snapshot path contains a traversal segment: %r" % (rel,))
    return rel


def _validate_manifest(manifest: dict[str, Any]) -> None:
    if not isinstance(manifest, dict) or manifest.get("schema") != OTA_SCHEMA:
        raise OtaError("unknown OTA snapshot schema %r" % (
            manifest.get("schema") if isinstance(manifest, dict) else None))
    entries = manifest.get("entries")
    if not isinstance(entries, list):
        raise OtaError("OTA snapshot manifest has no entry list")
    for entry in entries:
        if not isinstance(entry, dict):
            raise OtaError("OTA snapshot manifest entry is not an object")
        _validate_rel(entry.get("rel"))
        kind = entry.get("kind")
        if kind not in ("file", "symlink"):
            raise OtaError("OTA snapshot entry has invalid kind: %r" % (kind,))
        if kind == "file":
            sha = entry.get("sha256")
            if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-f]{64}", sha):
                raise OtaError("OTA snapshot file entry has invalid sha256: %r" % (sha,))
        else:
            target = entry.get("target")
            if not isinstance(target, str) or not target or "\x00" in target:
                raise OtaError("OTA snapshot symlink entry has invalid target")


def load_manifest(root: str) -> dict[str, Any]:
    path = os.path.join(_backup_dir(root), "manifest.json")
    try:
        st = os.lstat(path)
    except OSError as exc:
        raise OtaError("no PhxGPU OTA snapshot at %s" % _backup_dir(root)) from exc
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
        raise OtaError("OTA snapshot manifest is not a regular file")
    with open(path, "r", encoding="utf-8") as fh:
        try:
            manifest = json.load(fh)
        except ValueError as exc:
            raise OtaError("OTA snapshot manifest is not valid JSON: %s" % exc) from exc
    _validate_manifest(manifest)
    return manifest


def verify_backup(root: str, manifest: dict[str, Any] | None = None) -> list[str]:
    """Return every way the snapshot copy differs from its manifest."""
    manifest = manifest or load_manifest(root)
    _validate_manifest(manifest)
    base = os.path.join(_backup_dir(root), "PhxGPU")
    failures: list[str] = []
    for entry in manifest.get("entries", []):
        rel = _validate_rel(entry.get("rel"))
        path = os.path.join(base, rel)
        if not os.path.lexists(path):
            failures.append("%s: missing from the snapshot" % rel)
            continue
        if entry["kind"] == "symlink":
            if not os.path.islink(path) or os.readlink(path) != entry.get("target"):
                failures.append("%s: symlink differs" % rel)
        elif stat.S_ISLNK(os.lstat(path).st_mode) or not stat.S_ISREG(os.lstat(path).st_mode):
            failures.append("%s: not a regular file in snapshot" % rel)
        elif model.sha256_file(path) != entry.get("sha256"):
            failures.append("%s: sha256 differs" % rel)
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



# --------------------------------------------------------------------------- #
# Automatic macOS OTA state machine (prepare / finish / cancel / status)
# --------------------------------------------------------------------------- #

def _sha256_text(value: str) -> str:
    return hashlib.sha256(value.encode("utf-8")).hexdigest()


def _now_epoch() -> float:
    override = os.environ.get("NULLARC_OTA_NOW")
    if override is not None:
        try:
            return float(override)
        except ValueError:
            pass
    return time.time()


def _utc_now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(_now_epoch()))


def _state_path(root: str, live_rel: str) -> str:
    return model.rooted(root, live_rel)


def _trusted_stat(st: os.stat_result, root: str) -> bool:
    if st.st_uid == 0:
        return True
    return bool(root) and st.st_uid == os.geteuid()


def _check_state_file(path: str, root: str) -> None:
    """Reject symlinks/untrusted/group-writable installer state files."""
    st = os.lstat(path)
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
        raise OtaError("installer state is not a regular file: %s" % path)
    if not _trusted_stat(st, root):
        raise OtaError("installer state has an untrusted owner: %s" % path)
    if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
        raise OtaError("installer state is group/world writable: %s" % path)


def _read_state_json(root: str, live_rel: str) -> dict[str, Any] | None:
    path = _state_path(root, live_rel)
    if not os.path.lexists(path):
        return None
    try:
        _check_state_file(path, root)
        with open(path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError) as exc:
        raise OtaError("cannot read %s: %s" % (live_rel, exc)) from exc
    if not isinstance(data, dict):
        raise OtaError("%s is not a JSON object" % live_rel)
    return data


def _atomic_state_write(root: str, live_rel: str, data: dict[str, Any],
                        mode: int = 0o600) -> str:
    path = _state_path(root, live_rel)
    parent = os.path.dirname(path)
    if os.path.islink(parent):
        raise OtaError("state directory is a symlink: %s" % parent)
    model.ensure_dir(parent)
    payload = (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")
    model.atomic_write(path, payload, mode)
    os.chmod(path, mode)
    model.apply_owner(path, 0, 0)
    return live_rel


def _remove_if_present(root: str, live_rel: str) -> bool:
    path = _state_path(root, live_rel)
    if not os.path.lexists(path):
        return False
    st = os.lstat(path)
    if stat.S_ISDIR(st.st_mode) and not stat.S_ISLNK(st.st_mode):
        model.remove_path(path)
    else:
        os.unlink(path)
    return True


def _boot_args(runner: model.Runner) -> str:
    result = runner.run("NVRAM_BIN", ["boot-args"], check=False)
    if not result.ok:
        return ""
    text = result.stdout or ""
    return text.split("\t", 1)[1].rstrip("\n") if "\t" in text else ""


def _macos_version(runner: model.Runner) -> tuple[str, str]:
    pv = runner.run("SW_VERS_BIN", ["-productVersion"], check=False)
    bv = runner.run("SW_VERS_BIN", ["-buildVersion"], check=False)
    if not pv.ok or not bv.ok:
        raise OtaError("sw_vers failed: %s" % (
            (pv.stderr or bv.stderr or pv.stdout or bv.stdout).strip()))
    product = (pv.stdout or "").strip().splitlines()
    build = (bv.stdout or "").strip().splitlines()
    if not product or not build:
        raise OtaError("sw_vers returned no ProductVersion/BuildVersion")
    return product[0].strip(), build[0].strip()


def _efi_partition_uuid(runner: model.Runner, device: str) -> str:
    if not device or device.startswith("-") or not _DEVICE_RE.fullmatch(device):
        raise OtaError("invalid EFI device name: %r" % (device,))
    result = runner.run("DISKUTIL_BIN", ["info", device], check=False)
    if not result.ok:
        raise OtaError("diskutil info %s failed: %s" % (
            device, (result.stderr or result.stdout).strip()))
    fields: dict[str, str] = {}
    for line in (result.stdout or "").splitlines():
        if ":" not in line:
            continue
        key, value = line.split(":", 1)
        fields[key.strip()] = value.strip()
    for label in ("Disk / Partition UUID", "Partition UUID", "Volume UUID", "UUID"):
        value = fields.get(label, "")
        if value:
            if not _UUID_TEXT_RE.fullmatch(value):
                raise OtaError("diskutil info %s returned an invalid UUID: %r" % (device, value))
            return value
    raise OtaError("diskutil info %s did not report an EFI partition UUID" % device)


def _collect_auxkc_kexts(ctx) -> tuple[list[str], list[str]]:
    kc = ctx.r(model.AUXKC)
    warnings: list[str] = []
    if not os.path.exists(kc):
        return [], warnings
    try:
        entries = model.kmutil_inspect(ctx.runner, kc)
    except model.ToolError as exc:
        warnings.append("cannot inspect active AuxKC: %s" % exc)
        return [], warnings
    return sorted(entries), warnings


def _pending_age_seconds(pending: dict[str, Any], now: float) -> float:
    epoch = pending.get("created_epoch")
    if isinstance(epoch, (int, float)):
        return max(0.0, now - float(epoch))
    created = pending.get("created_utc")
    if isinstance(created, str) and created:
        try:
            parsed = time.strptime(created, "%Y-%m-%dT%H:%M:%SZ")
            return max(0.0, now - calendar.timegm(parsed))
        except ValueError:
            pass
    return 0.0


def _gpu_dir_trusted(ctx, *, create: bool) -> tuple[bool, str]:
    gpu_dir = ctx.r(model.GPU_SHARED)
    if os.path.lexists(gpu_dir):
        if os.path.islink(gpu_dir) or not os.path.isdir(gpu_dir):
            return False, "%s is not a real directory" % gpu_dir
        ok, reason = guard.safe_dir(gpu_dir, ctx.root)
        if not ok:
            return False, reason
        return True, ""
    if not create:
        return False, "missing"
    parent = os.path.dirname(gpu_dir)
    if os.path.lexists(parent):
        if os.path.islink(parent) or not os.path.isdir(parent):
            return False, "%s is not a real directory" % parent
    else:
        os.makedirs(parent, mode=0o755, exist_ok=True)
    if os.path.lexists(gpu_dir):
        return _gpu_dir_trusted(ctx, create=False)
    os.mkdir(gpu_dir, 0o755)
    os.chmod(gpu_dir, 0o755)
    model.apply_owner(gpu_dir, 0, 0)
    return True, ""


def _park_ota(ctx) -> dict[str, Any]:
    ok, reason = _gpu_dir_trusted(ctx, create=True)
    if not ok:
        raise OtaError("refusing to park GPU state in %s: %s" % (model.GPU_SHARED, reason))
    live_rel_paths = (model.PHX_OFF, _PHXBOOT_OFF)
    preexisting: list[str] = []
    created: list[str] = []
    for rel in live_rel_paths:
        path = ctx.r(rel)
        if os.path.lexists(path):
            if os.path.islink(path):
                raise OtaError("refusing to touch symlinked kill switch %s" % rel)
            preexisting.append(rel)
    try:
        for rel in live_rel_paths:
            if rel in preexisting:
                continue
            path = ctx.r(rel)
            model.atomic_write(path, b"nullarc ota park\n", 0o600)
            os.chmod(path, 0o600)
            model.apply_owner(path, 0, 0)
            created.append(rel)
    except Exception:
        for rel in created:
            try:
                _remove_if_present(ctx.root, rel)
            except OSError:
                pass
        raise
    return {"enabled": True, "created": created, "preexisting": preexisting}


def _unpark_ota(ctx, park: dict[str, Any] | None) -> list[str]:
    allowed = {model.PHX_OFF, _PHXBOOT_OFF}
    removed: list[str] = []
    if not isinstance(park, dict):
        return removed
    for rel in park.get("created", []) or []:
        if not isinstance(rel, str) or rel not in allowed:
            continue
        path = ctx.r(rel)
        if not os.path.lexists(path):
            continue
        st = os.lstat(path)
        if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
            continue
        if not _trusted_stat(st, ctx.root):
            continue
        os.unlink(path)
        removed.append(rel)
    return removed


class _PathBackup:
    """In-memory/directory backup of a few exact files/directories for rollback."""

    def __init__(self) -> None:
        self.tmpdir = tempfile.mkdtemp(prefix="nullarc-ota-prep-")
        self.items: list[tuple[str, dict[str, Any]]] = []
        self._counter = 0

    def snapshot(self, path: str) -> None:
        if os.path.lexists(path):
            st = os.lstat(path)
            if stat.S_ISLNK(st.st_mode):
                raise OtaError("refusing to replace symlink %s" % path)
            if stat.S_ISDIR(st.st_mode):
                self._counter += 1
                dst = os.path.join(self.tmpdir, "dir-%03d" % self._counter)
                model.copy_tree(path, dst)
                self.items.append((path, {"kind": "dir", "backup": dst}))
                return
            if stat.S_ISREG(st.st_mode):
                with open(path, "rb") as fh:
                    data = fh.read()
                self.items.append((path, {"kind": "file", "bytes": data,
                                          "mode": stat.S_IMODE(st.st_mode),
                                          "uid": st.st_uid, "gid": st.st_gid}))
                return
            raise OtaError("refusing to replace special file %s" % path)
        self.items.append((path, {"kind": "missing"}))

    def restore_all(self) -> None:
        for path, snap in reversed(self.items):
            try:
                if snap["kind"] == "missing":
                    model.remove_path(path)
                elif snap["kind"] == "dir":
                    model.copy_tree(snap["backup"], path)
                else:
                    model.atomic_write(path, snap["bytes"], snap["mode"])
                    os.chmod(path, snap["mode"])
                    model.apply_owner(path, snap["uid"], snap["gid"])
            except OSError:
                pass

    def close(self) -> None:
        try:
            model.remove_path(self.tmpdir)
        except OSError:
            pass


def _install_ota_files(ctx, backup: _PathBackup, *, dry_run: bool = False) -> dict[str, Any]:
    plist_src = guard._template("local.nullarc.ota-finish.plist")
    script_src = guard._template("phx-ota-finish.sh")
    lint = model.plutil_lint(ctx.runner, plist_src)
    if not lint.ok:
        raise OtaError("OTA finish plist fails plutil -lint: %s" % (
            (lint.stderr or lint.stdout).strip()))
    if dry_run:
        ctx.say("  [plan] install OTA finish plist %s + script %s + runtime toolkit" % (
            model.OTA_FINISH_PLIST, model.OTA_FINISH_SCRIPT))
        return {"plist": model.OTA_FINISH_PLIST, "script": model.OTA_FINISH_SCRIPT,
                "planned": True}
    runtime_files = guard.runtime_toolkit_files()
    targets = [ctx.r(model.OTA_FINISH_SCRIPT), ctx.r(model.OTA_FINISH_PLIST),
               ctx.r(guard.NULLARC_RUNTIME_DIR)]
    for target in targets:
        backup.snapshot(target)
    # Script and runtime first, plist last: enabling is the final step.
    guard._install_file_atomic(script_src, ctx.r(model.OTA_FINISH_SCRIPT), 0o755)
    for rel, src, mode in runtime_files:
        guard._install_file_atomic(src, ctx.r(rel), mode)
    guard._install_file_atomic(plist_src, ctx.r(model.OTA_FINISH_PLIST), 0o644)
    return {"plist": model.OTA_FINISH_PLIST, "script": model.OTA_FINISH_SCRIPT,
            "runtime_dir": guard.NULLARC_RUNTIME_DIR,
            "runtime_files": len(runtime_files)}


def prepare(ctx, *, park: bool = False, dry_run: bool = False,
            efi_device: str | None = None) -> dict[str, Any]:
    """Refresh the PhxGPU snapshot and arm the one-shot OTA finish hook."""
    device = efi_device or getattr(ctx, "efi_device", "disk0s1") or "disk0s1"
    # Validate the template plist before touching anything at all.
    plist_src = guard._template("local.nullarc.ota-finish.plist")
    lint = model.plutil_lint(ctx.runner, plist_src)
    if not lint.ok:
        raise OtaError("OTA finish plist fails plutil -lint: %s" % (
            (lint.stderr or lint.stdout).strip()))
    if not os.path.isfile(guard._template("phx-ota-finish.sh")):
        raise OtaError("OTA finish script template missing")

    product_version, build_version = _macos_version(ctx.runner)
    efi_uuid = _efi_partition_uuid(ctx.runner, device)
    boot_args = _boot_args(ctx.runner)
    boot_args_sha = _sha256_text(boot_args)
    auxkc_kexts, warnings = _collect_auxkc_kexts(ctx)

    report: dict[str, Any] = {
        "tool": "nullarc-installer",
        "command": "ota-prepare",
        "root": ctx.root or "/",
        "dry_run": dry_run,
        "phase": "done",
        "status": "prepared",
        "macos": {"product_version": product_version, "build_version": build_version},
        "efi": {"device": device, "partition_uuid": efi_uuid},
        "boot_args": {"value": boot_args, "sha256": boot_args_sha},
        "auxkc_kexts": auxkc_kexts,
        "park": {"enabled": bool(park), "created": [], "preexisting": []},
        "warnings": warnings,
        "pending": model.OTA_PENDING,
        "plist": model.OTA_FINISH_PLIST,
        "script": model.OTA_FINISH_SCRIPT,
        "snapshot": None,
    }
    if dry_run:
        ctx.say("  [plan] ota-prepare: refresh verified PhxGPU snapshot, write %s, "
                "install one-shot %s%s" % (
                    model.OTA_PENDING, model.OTA_FINISH_PLIST,
                    ", park GPU kill switches" if park else ""))
        report["status"] = "planned"
        return report

    backup = _PathBackup()
    pending_existed = False
    park_report: dict[str, Any] = {"enabled": False, "created": [], "preexisting": []}
    try:
        # Validate/capture the refreshed offline copy before arming anything.
        snap_info, _manifest = create_snapshot(ctx.root), load_manifest(ctx.root)
        failures = verify_backup(ctx.root, _manifest)
        if failures:
            raise OtaError("refreshed OTA snapshot failed verification: %s" %
                           "; ".join(failures[:5]))
        report["snapshot"] = snap_info

        backup.snapshot(ctx.r(model.OTA_PENDING))
        backup.snapshot(ctx.r(model.OTA_FINISH_SCRIPT))
        backup.snapshot(ctx.r(model.OTA_FINISH_PLIST))
        backup.snapshot(ctx.r(guard.NULLARC_RUNTIME_DIR))

        if park:
            park_report = _park_ota(ctx)
            report["park"] = park_report
            pending_existed = True

        now_epoch = _now_epoch()
        pending = {
            "schema": OTA_PENDING_SCHEMA,
            "created_utc": _utc_now(),
            "created_epoch": int(now_epoch),
            "macos": {"product_version": product_version, "build_version": build_version},
            "product_version": product_version,
            "build_version": build_version,
            "efi": {"device": device, "partition_uuid": efi_uuid},
            "efi_partition_uuid": efi_uuid,
            "boot_args": {"value": boot_args, "sha256": boot_args_sha},
            "boot_args_sha256": boot_args_sha,
            "auxkc_kexts": auxkc_kexts,
            "park": park_report,
            "tries": 0,
            "snapshot": snap_info,
            "warnings": warnings,
        }
        _atomic_state_write(ctx.root, model.OTA_PENDING, pending)
        pending_existed = True
        files_report = _install_ota_files(ctx, backup, dry_run=False)
        report["files"] = files_report
    except Exception:
        # Undo park and any files/pending we created; leave the verified
        # snapshot refresh in place (it is a clean copy of the live tree).
        if park_report.get("created"):
            try:
                _unpark_ota(ctx, park_report)
            except OSError:
                pass
        backup.restore_all()
        raise
    finally:
        backup.close()
    del pending_existed
    ctx.say("  [ok] ota-prepare complete: pending=%s snapshot=%s" % (
        model.OTA_PENDING, model.OTA_BACKUP))
    return report


def _load_pending(ctx) -> dict[str, Any] | None:
    data = _read_state_json(ctx.root, model.OTA_PENDING)
    if data is None:
        return None
    if data.get("schema") != OTA_PENDING_SCHEMA:
        raise OtaError("unknown ota-pending.json schema %r" % data.get("schema"))
    return data


def _unarm_ota(ctx, pending: dict[str, Any] | None) -> dict[str, Any]:
    park = (pending or {}).get("park") if isinstance(pending, dict) else None
    park_removed = _unpark_ota(ctx, park)
    removed: list[str] = []
    for live in (model.OTA_FINISH_PLIST, model.OTA_FINISH_SCRIPT):
        if _remove_if_present(ctx.root, live):
            removed.append(live)
    if _remove_if_present(ctx.root, model.OTA_PENDING):
        removed.append(model.OTA_PENDING)
    return {"removed": removed, "park_removed": park_removed}


def cancel(ctx, *, dry_run: bool = False) -> dict[str, Any]:
    """Disarm a pending OTA hook; a clean no-op when nothing is armed."""
    report: dict[str, Any] = {
        "tool": "nullarc-installer", "command": "ota-cancel",
        "root": ctx.root or "/", "dry_run": dry_run,
    }
    pending = _load_pending(ctx)
    if pending is None:
        report.update({"status": "not-armed", "mutated": False,
                       "removed": [], "park_removed": []})
        ctx.say("ota-cancel: not armed (no-op)")
        return report
    if dry_run:
        report.update({"status": "would-cancel", "mutated": False,
                       "removed": [model.OTA_PENDING, model.OTA_FINISH_PLIST,
                                   model.OTA_FINISH_SCRIPT],
                       "park_removed": list((pending.get("park") or {}).get("created", [])),
                       "tries": pending.get("tries", 0)})
        return report
    unarmed = _unarm_ota(ctx, pending)
    report.update({"status": "cancelled", "mutated": True,
                   "removed": unarmed["removed"],
                   "park_removed": unarmed["park_removed"],
                   "tries": pending.get("tries", 0)})
    ctx.say("ota-cancel: unarmed pending OTA hook (%s)" %
            (", ".join(unarmed["removed"]) or "no files"))
    return report


def _load_startup_configs(ctx) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    for name in _BOOT_ARGS_CONFIGS:
        live = model.PHX_V2_STARTUP_DIR + "/" + name
        path = ctx.r(live)
        if not os.path.lexists(path):
            continue
        entry: dict[str, Any] = {"path": live, "digests": [], "fields": []}
        try:
            st = os.lstat(path)
            if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
                entry["error"] = "startup config is not a regular file"
                out.append(entry)
                continue
            if not _trusted_stat(st, ctx.root):
                entry["error"] = "startup config has an untrusted owner"
                out.append(entry)
                continue
            with open(path, "r", encoding="utf-8") as fh:
                data = json.load(fh)
            if not isinstance(data, dict):
                entry["error"] = "startup config is not a JSON object"
                out.append(entry)
                continue
            sealed = data.get("sealed_contract")
            if isinstance(sealed, dict):
                value = sealed.get("boot_args_sha256")
                if isinstance(value, str):
                    entry["digests"].append(value.lower())
                    entry["fields"].append("sealed_contract.boot_args_sha256")
            value = data.get("boot_args_sha256")
            if isinstance(value, str):
                entry["digests"].append(value.lower())
                entry["fields"].append("boot_args_sha256")
            entry["data"] = data
        except (OSError, ValueError) as exc:
            entry["error"] = str(exc)
        out.append(entry)
    return out


def _sync_startup_config(ctx, entry: dict[str, Any], live_sha: str) -> bool:
    path = ctx.r(entry["path"])
    try:
        st = os.lstat(path)
    except OSError:
        return False
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
        return False
    if not _trusted_stat(st, ctx.root):
        return False
    if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
        return False
    data = entry.get("data")
    if not isinstance(data, dict):
        return False
    changed = False
    sealed = data.get("sealed_contract")
    if isinstance(sealed, dict) and "boot_args_sha256" in sealed:
        sealed["boot_args_sha256"] = live_sha
        changed = True
    if "boot_args_sha256" in data:
        data["boot_args_sha256"] = live_sha
        changed = True
    if not changed:
        return False
    payload = (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")
    model.atomic_write(path, payload, 0o600)
    os.chmod(path, 0o600)
    model.apply_owner(path, 0, 0)
    return True


def check_boot_args(ctx, *, live_value: str | None = None,
                    live_sha: str | None = None, sync: bool = False) -> dict[str, Any]:
    if live_value is None:
        live_value = _boot_args(ctx.runner)
    if live_sha is None:
        live_sha = _sha256_text(live_value)
    report: dict[str, Any] = {
        "live_value": live_value,
        "live_sha256": live_sha,
        "status": "unknown",
        "configs": [],
        "updated": [],
        "warnings": [],
    }
    entries = _load_startup_configs(ctx)
    if not entries:
        report["status"] = "no-configs"
        report["warnings"].append(
            "no startup-config.{m2,trial}.json found under %s; boot-args digest not checked"
            % model.PHX_V2_STARTUP_DIR)
        return report
    mismatched: list[dict[str, Any]] = []
    errors = False
    for entry in entries:
        item: dict[str, Any] = {"path": entry["path"], "digests": entry.get("digests", [])}
        if entry.get("error"):
            item["status"] = "error"
            item["error"] = entry["error"]
            report["warnings"].append("boot-args config %s: %s" %
                                      (entry["path"], entry["error"]))
            errors = True
        elif not entry.get("digests"):
            item["status"] = "no-digest"
            report["warnings"].append("boot-args config %s has no boot_args_sha256 field" %
                                      entry["path"])
            errors = True
        elif live_sha in entry["digests"]:
            item["status"] = "ok"
        else:
            item["status"] = "mismatch"
            mismatched.append(entry)
            item["expected"] = entry["digests"]
        report["configs"].append(item)

    if not mismatched:
        report["status"] = "ok" if not errors else "warning"
        return report
    if not sync:
        report["status"] = "mismatch"
        for entry in mismatched:
            report["warnings"].append(
                "nvram boot-args sha256 %s does not match %s (%s)" % (
                    live_sha, entry["path"], ", ".join(entry.get("digests", []))))
        return report

    remaining = 0
    for entry in mismatched:
        if _sync_startup_config(ctx, entry, live_sha):
            report["updated"].append(entry["path"])
            for item in report["configs"]:
                if item["path"] == entry["path"]:
                    item["status"] = "synced"
                    item["digests"] = [live_sha]
        else:
            remaining += 1
            report["warnings"].append(
                "could not resync boot-args digest in %s (unsafe/unwritable)" % entry["path"])
    report["status"] = "synced" if not remaining else "mismatch"
    return report


def _repair_trust_and_auxkc(ctx, pending: dict[str, Any]) -> dict[str, Any]:
    """Regenerate NMTrustList.kext and rebuild AuxKC preserving third-party kexts."""
    from . import install as install_mod

    report: dict[str, Any] = {"trust": None, "auxkc": None, "status": "skipped"}
    nmtrust_active = (os.path.lexists(ctx.r(model.NMTRUST_KEXT)) or
                      os.path.lexists(ctx.r(model.NMTRUST_LIST_KEXT)))
    aux_present = (os.path.exists(ctx.r(model.AUXKC)) or
                   os.path.isdir(ctx.r(model.PHXACCEL_KEXT)) or nmtrust_active)
    if not nmtrust_active and not aux_present:
        return report

    txn = Transaction(ctx.backup_root or model.rooted(ctx.root, model.PKG_ROOT),
                      ctx.root, verbose=ctx.verbose)
    preserved: dict[str, dict[str, str]] = {}
    repo_ids = install_mod._repo_bundle_ids(ctx)
    if os.path.exists(ctx.r(model.AUXKC)):
        try:
            preserved = model.preserved_kexts(model.kmutil_inspect(ctx.runner, ctx.r(model.AUXKC)))
        except model.ToolError as exc:
            raise OtaError("cannot inspect existing AuxKC before rebuild: %s" % exc) from exc
    else:
        preserved = model.preserved_kexts(repo_ids)
    preserved_ids = set(preserved.keys())
    extra_bundles: list[str] = []
    def _add_extra(path: str) -> None:
        if not path:
            return
        actual = path if os.path.isabs(path) else ctx.r(path)
        if not os.path.isdir(actual):
            return
        live = model.unrooted(ctx.root, actual)
        if live not in extra_bundles:
            extra_bundles.append(live)

    for bid, info in sorted(preserved.items()):
        path = info.get("path") or (repo_ids.get(bid) or {}).get("path")
        if path:
            _add_extra(path)
    # Also preserve non-nullarc kexts captured in ota-pending.json if still in a repo.
    pending_ids = pending.get("auxkc_kexts") if isinstance(pending, dict) else None
    if isinstance(pending_ids, list):
        for bid in pending_ids:
            if not isinstance(bid, str) or model.is_nullarc_bundle_id(bid):
                continue
            if bid in preserved_ids:
                continue
            info = repo_ids.get(bid)
            if info and os.path.isdir(info["path"]):
                preserved_ids.add(bid)
                _add_extra(info["path"])
    preserved_sorted = sorted(preserved_ids)

    if nmtrust_active:
        report["trust"] = install_mod._regenerate_trust_list(ctx, txn)
    include_phxaccel = os.path.isdir(ctx.r(model.PHXACCEL_KEXT))
    if aux_present:
        report["auxkc"] = install_mod._publish_auxkc(
            ctx, txn, include_phxaccel=include_phxaccel,
            preserved_ids=preserved_sorted, extra_bundles=extra_bundles)
    txn.mark(["ota-finish"])
    txn.write_metadata()
    report["status"] = "ok"
    report["backup_dir"] = txn.backup_dir
    report["preserved_ids"] = preserved_sorted
    return report


def _finish_fail(ctx, pending: dict[str, Any], tries: int, error: str,
                 *, disarm: bool, current_macos: dict[str, str] | None = None) -> dict[str, Any]:
    finished = {
        "schema": OTA_FINISHED_SCHEMA,
        "finished_utc": _utc_now(),
        "status": "failed",
        "ok": False,
        "error": error,
        "tries": tries,
        "max_tries": MAX_OTA_TRIES,
        "pending_created_utc": pending.get("created_utc"),
        "expected_macos": pending.get("macos"),
        "current_macos": current_macos,
    }
    report: dict[str, Any] = {
        "tool": "nullarc-installer", "command": "ota-finish",
        "root": ctx.root or "/", "status": "failed" if disarm else "retry-scheduled",
        "tries": tries, "max_tries": MAX_OTA_TRIES, "error": error,
        "disarmed": disarm, "finished": model.OTA_FINISHED,
    }
    if disarm:
        unarmed = _unarm_ota(ctx, pending)
        report.update(unarmed)
        _atomic_state_write(ctx.root, model.OTA_FINISHED, finished)
    else:
        pending["last_error"] = error
        pending["last_try_utc"] = _utc_now()
        _atomic_state_write(ctx.root, model.OTA_PENDING, pending)
    return report


def finish(ctx, *, dry_run: bool = False, auto_reboot: bool = False,
           sync_boot_args_digest: bool = False) -> dict[str, Any]:
    """Post-OTA self-healing state machine."""
    report: dict[str, Any] = {
        "tool": "nullarc-installer", "command": "ota-finish",
        "root": ctx.root or "/", "dry_run": dry_run,
    }
    pending = _load_pending(ctx)
    if pending is None:
        report.update({"status": "no-pending", "mutated": False})
        ctx.say("ota-finish: no pending OTA state")
        return report

    product_version, build_version = _macos_version(ctx.runner)
    current = {"product_version": product_version, "build_version": build_version}
    expected = pending.get("macos") if isinstance(pending.get("macos"), dict) else {
        "product_version": pending.get("product_version", ""),
        "build_version": pending.get("build_version", ""),
    }
    macos_changed = (current["product_version"] != expected.get("product_version") or
                     current["build_version"] != expected.get("build_version"))
    check_error = ""
    try:
        check = restore(ctx, check_only=True, dry_run=True)
        phxgpu_healthy = check.get("status") == "healthy"
    except OtaError as exc:
        phxgpu_healthy = False
        check_error = str(exc)

    now = _now_epoch()
    age = _pending_age_seconds(pending, now)
    install_data = os.path.exists(ctx.r(_INSTALL_DATA))
    if not macos_changed and phxgpu_healthy:
        if age > STALE_PENDING_SECONDS and not install_data:
            if dry_run:
                report.update({"status": "would-auto-cancel-stale",
                               "mutated": False, "age_seconds": age,
                               "install_data_present": False})
                return report
            unarmed = _unarm_ota(ctx, pending)
            report.update({
                "status": "auto-cancelled-stale", "mutated": True,
                "age_seconds": age, "age_days": round(age / 86400.0, 2),
                "install_data_present": False, "tries": pending.get("tries", 0),
                "removed": unarmed["removed"], "park_removed": unarmed["park_removed"],
            })
            ctx.say("ota-finish: auto-cancelled stale pending OTA state (%d days old)" %
                    int(age // 86400))
            return report
        report.update({
            "status": "waiting", "mutated": False,
            "macos_changed": False, "phxgpu_healthy": True,
            "age_seconds": age, "install_data_present": install_data,
            "tries": pending.get("tries", 0),
            "message": "macOS version/build unchanged and PhxGPU intact; waiting for OTA",
        })
        ctx.say("ota-finish: waiting (macOS unchanged and PhxGPU intact)")
        return report

    try:
        tries = int(pending.get("tries", 0))
    except (TypeError, ValueError):
        tries = 0
    if tries < 0:
        tries = 0
    if tries >= MAX_OTA_TRIES:
        return _finish_fail(ctx, pending, tries,
                            "maximum OTA repair tries (%d) reached" % MAX_OTA_TRIES,
                            disarm=True, current_macos=current)

    if dry_run:
        report.update({
            "status": "dry-run-would-restore", "mutated": False,
            "macos_changed": macos_changed, "phxgpu_healthy": phxgpu_healthy,
            "check_error": check_error, "tries": tries,
            "would_restore_phxgpu": not phxgpu_healthy,
            "would_rebuild_trust_auxkc": True,
            "would_check_boot_args": True,
            "would_sync_boot_args_digest": sync_boot_args_digest,
            "would_auto_reboot": auto_reboot,
        })
        ctx.say("ota-finish --dry-run: would restore/re-sync (no changes)")
        return report

    tries += 1
    pending["tries"] = tries
    pending["last_try_utc"] = _utc_now()
    _atomic_state_write(ctx.root, model.OTA_PENDING, pending)

    try:
        restore_report = restore(ctx, check_only=False, dry_run=False)
        repair_report = _repair_trust_and_auxkc(ctx, pending)
        boot_args_report = check_boot_args(
            ctx, sync=sync_boot_args_digest,
            live_value=_boot_args(ctx.runner))
        park_removed = _unpark_ota(ctx, pending.get("park"))
        finished = {
            "schema": OTA_FINISHED_SCHEMA,
            "finished_utc": _utc_now(),
            "status": "restored" if restore_report.get("restored") else "finished",
            "ok": True,
            "tries": tries,
            "macos_before": expected,
            "macos_after": current,
            "restored": bool(restore_report.get("restored")),
            "restore": restore_report,
            "trust": repair_report.get("trust"),
            "auxkc": repair_report.get("auxkc"),
            "preserved_auxkc_ids": repair_report.get("preserved_ids", []),
            "boot_args": boot_args_report,
            "park_removed": park_removed,
            "pending_created_utc": pending.get("created_utc"),
        }
        reboot_requested = False
        reboot_result: dict[str, Any] | None = None
        if auto_reboot:
            reboot_requested = True
            res = ctx.runner.run("SHUTDOWN_BIN", ["-r", "now"], check=False, mutating=True)
            reboot_result = {"returncode": res.returncode,
                             "stderr": (res.stderr or "").strip()}
            finished["reboot_requested"] = True
            finished["reboot_result"] = reboot_result
        else:
            finished["reboot_requested"] = False
        _atomic_state_write(ctx.root, model.OTA_FINISHED, finished)
        unarmed = _unarm_ota(ctx, pending)
        report.update({
            "status": finished["status"], "mutated": True, "ok": True,
            "tries": tries, "macos_changed": macos_changed,
            "phxgpu_healthy": phxgpu_healthy, "restored": finished["restored"],
            "restore": restore_report, "trust": repair_report.get("trust"),
            "auxkc": repair_report.get("auxkc"),
            "boot_args": boot_args_report,
            "park_removed": park_removed,
            "removed": unarmed["removed"],
            "finished": model.OTA_FINISHED,
            "reboot_requested": reboot_requested,
            "reboot_result": reboot_result,
        })
        ctx.say("ota-finish: %s (tries=%d)" % (finished["status"], tries))
        return report
    except Exception as exc:  # noqa: BLE001 - bounded retry state machine
        return _finish_fail(ctx, pending, tries, str(exc),
                            disarm=(tries >= MAX_OTA_TRIES), current_macos=current)


def status(ctx) -> dict[str, Any]:
    """Read-only OTA summary (never mutates filesystem or NVRAM)."""
    report: dict[str, Any] = {
        "tool": "nullarc-installer", "command": "ota-status",
        "root": ctx.root or "/",
        "pending": None, "pending_present": False,
        "finished": None, "finished_present": False,
        "plist": {"path": model.OTA_FINISH_PLIST, "present": False},
        "script": {"path": model.OTA_FINISH_SCRIPT, "present": False},
        "snapshot": {"path": model.OTA_BACKUP, "present": False, "valid": False},
        "park": None, "tries": 0, "status": "idle",
    }
    pending_error = None
    try:
        pending = _load_pending(ctx)
    except OtaError as exc:
        pending = None
        pending_error = str(exc)
    if pending_error:
        report["pending_error"] = pending_error
    if pending is not None:
        report["pending"] = pending
        report["pending_present"] = True
        report["tries"] = pending.get("tries", 0)
        report["park"] = pending.get("park")
        report["status"] = "armed"
    try:
        finished = _read_state_json(ctx.root, model.OTA_FINISHED)
    except OtaError as exc:
        finished = None
        report["finished_error"] = str(exc)
    if finished is not None:
        report["finished"] = finished
        report["finished_present"] = True
    for key, live in (("plist", model.OTA_FINISH_PLIST),
                      ("script", model.OTA_FINISH_SCRIPT)):
        report[key]["present"] = os.path.lexists(ctx.r(live))

    backup = _backup_dir(ctx.root)
    snap = report["snapshot"]
    if os.path.isfile(os.path.join(backup, "manifest.json")):
        snap["present"] = True
        try:
            manifest = load_manifest(ctx.root)
            failures = verify_backup(ctx.root, manifest)
            snap.update({"valid": not failures, "summary": manifest.get("summary", {}),
                         "created_utc": manifest.get("created_utc", ""),
                         "errors": failures[:10]})
        except (OtaError, OSError, ValueError) as exc:
            snap["errors"] = [str(exc)]
    try:
        pv, bv = _macos_version(ctx.runner)
        report["macos"] = {"product_version": pv, "build_version": bv}
    except OtaError as exc:
        report["macos_error"] = str(exc)
    boot_value = _boot_args(ctx.runner)
    boot_sha = _sha256_text(boot_value)
    report["boot_args"] = {"value": boot_value, "sha256": boot_sha}
    try:
        report["boot_args_configs"] = check_boot_args(
            ctx, live_value=boot_value, live_sha=boot_sha, sync=False)
    except OtaError as exc:
        report["boot_args_config_error"] = str(exc)
    if pending is not None:
        now = _now_epoch()
        report["age_seconds"] = _pending_age_seconds(pending, now)
        report["install_data_present"] = os.path.exists(ctx.r(_INSTALL_DATA))
    return report


def format_status_text(report: dict[str, Any]) -> str:
    command = report.get("command")
    if command == "ota-status":
        lines = ["ota-status (root=%s): %s" % (report.get("root"), report.get("status"))]
        if report.get("pending_present"):
            p = report.get("pending") or {}
            lines.append("  pending  : %s tries=%s" % (
                p.get("created_utc", "?"), p.get("tries", 0)))
            mac = p.get("macos") or {}
            lines.append("  macos    : %s (%s)" % (
                mac.get("product_version", "?"), mac.get("build_version", "?")))
            lines.append("  efi uuid : %s" % p.get("efi_partition_uuid", "?"))
            lines.append("  parked   : %s" % bool((p.get("park") or {}).get("enabled")))
        if report.get("finished_present"):
            f = report.get("finished") or {}
            lines.append("  finished : %s %s" % (f.get("finished_utc", "?"),
                                                 f.get("status", "?")))
        snap = report.get("snapshot") or {}
        lines.append("  snapshot : %s%s" % (
            snap.get("path", ""), " valid" if snap.get("valid") else
            " present" if snap.get("present") else " missing"))
        lines.append("  plist    : %s" % ("present" if (report.get("plist") or {}).get("present")
                                          else "absent"))
        if report.get("boot_args"):
            lines.append("  boot-args: sha256 %s" % report["boot_args"].get("sha256", ""))
        for warning in (report.get("boot_args_configs") or {}).get("warnings", []):
            lines.append("  [--] %s" % warning)
        return "\n".join(lines)
    if command == "ota-prepare":
        lines = ["ota-prepare (root=%s): %s" % (report.get("root"), report.get("status"))]
        mac = report.get("macos") or {}
        lines.append("  macos    : %s (%s)" % (
            mac.get("product_version", "?"), mac.get("build_version", "?")))
        lines.append("  efi uuid : %s" % (report.get("efi") or {}).get("partition_uuid", "?"))
        lines.append("  boot-args: sha256 %s" % (report.get("boot_args") or {}).get("sha256", ""))
        lines.append("  auxkc    : %d kext(s)" % len(report.get("auxkc_kexts", [])))
        if (report.get("park") or {}).get("enabled"):
            lines.append("  parked   : %s" % (", ".join(
                (report.get("park") or {}).get("created", [])) or "already parked"))
        for warning in report.get("warnings", []):
            lines.append("  [--] %s" % warning)
        return "\n".join(lines)
    if command == "ota-cancel":
        lines = ["ota-cancel (root=%s): %s" % (report.get("root"), report.get("status"))]
        for rel in report.get("removed", []):
            lines.append("  removed  : %s" % rel)
        for rel in report.get("park_removed", []):
            lines.append("  unparked : %s" % rel)
        return "\n".join(lines)
    if command == "ota-finish":
        lines = ["ota-finish (root=%s): %s" % (report.get("root"), report.get("status"))]
        if report.get("tries") is not None:
            lines.append("  tries    : %s/%s" % (report.get("tries"), report.get("max_tries", MAX_OTA_TRIES)))
        if report.get("error"):
            lines.append("  error    : %s" % report.get("error"))
        if report.get("restored"):
            lines.append("  restored : PhxGPU from verified snapshot")
        if report.get("trust"):
            lines.append("  trust    : regenerated")
        if report.get("auxkc"):
            lines.append("  auxkc    : rebuilt")
        for warning in (report.get("boot_args") or {}).get("warnings", []):
            lines.append("  [--] %s" % warning)
        if report.get("reboot_requested"):
            lines.append("  reboot   : requested")
        return "\n".join(lines)
    return json.dumps(report, indent=2, sort_keys=True)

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