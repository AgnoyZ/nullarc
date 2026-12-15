# SPDX-License-Identifier: MIT
"""Seamless-upgrade helpers: install lock, config/cache preservation and guards.

Everything here is root-mapped through ``model.rooted`` and uses
``model.Runner`` for external tools.  The security rules are deliberately
strict and fail closed:

* state lives under ``/private/var/db/nullarc-installer/`` (never
  ``/Users/Shared``); lock/backup/cache paths reject symlinks, group/world
  writable directories and owners other than root (or the fake-root test UID
  when ``--root`` is in use);
* a crashed/prerolled install lock is recovered by rolling back the recorded
  root-owned backup before a new transaction starts, while a recorded
  ``restore-incomplete`` marker refuses to proceed;
* ``nvrm610.conf`` keeps the operator block between the two marker lines only
  for syntactically safe ``(NVMTL|NVK|NVRM|PHX)_...`` assignments and is
  written in place so its hardlink inode survives;
* ``app-profiles.conf`` is snapshotted in the transaction manifest;
* shader caches are stashed/restored only when every entry passes ownership,
  permission and symlink containment checks; otherwise they are discarded and
  the next start is clean.
"""

from __future__ import annotations

import json
import os
import pwd
import re
import shutil
import stat
import time
from dataclasses import dataclass, field
from typing import Any, Iterable, Mapping

from . import model
from .manifest import RollbackError, load_manifest, restore_manifest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
LAUNCHD_SOURCE_DIR = os.path.join(REPO_ROOT, "tools", "launchd")

NVRCONF_BEGIN = "# --- my settings, kept on update ---"
NVRCONF_END = "# --- end my settings ---"
_SAFE_SETTING_RE = re.compile(r"^(?:NVMTL|NVK|NVRM|PHX)_[A-Z0-9_]+=[A-Za-z0-9_.,:=+/@%-]+$")
_CACHE_NAMES = ("aircache", "spvcache")


class GuardError(RuntimeError):
    pass


def _ensure_dir(path: str) -> None:
    os.makedirs(path, exist_ok=True)


# --------------------------------------------------------------------------- #
# Ownership / containment helpers
# --------------------------------------------------------------------------- #

def _windowserver_uid() -> int | None:
    try:
        return pwd.getpwnam("_windowserver").pw_uid
    except KeyError:
        return None
    except Exception:  # noqa: BLE001 - pwd database unreadable
        return None


def trusted_owner(st: os.stat_result, root: str, extra_uids: Iterable[int] = ()) -> bool:
    allowed = {0}
    if root:
        allowed.add(os.geteuid())
    allowed.update(extra_uids)
    return st.st_uid in allowed


def _no_symlink_below(path: str, base: str) -> tuple[bool, str]:
    """Reject symlink components between ``base`` and ``path`` (inclusive)."""
    base_abs = os.path.abspath(base)
    path_abs = os.path.abspath(path)
    if path_abs != base_abs and not path_abs.startswith(base_abs.rstrip("/") + "/"):
        return False, "%s is outside %s" % (path, base)
    cur = base_abs
    rel = path_abs[len(base_abs):].lstrip("/")
    for part in [p for p in rel.split("/") if p]:
        cur = os.path.join(cur, part)
        try:
            st = os.lstat(cur)
        except OSError:
            # Missing trailing path is acceptable for creation-time checks.
            continue
        if stat.S_ISLNK(st.st_mode):
            return False, "%s contains a symlink component" % path
    return True, ""


def safe_dir(path: str, root: str, *, extra_uids: Iterable[int] = ()) -> tuple[bool, str]:
    try:
        st = os.lstat(path)
    except OSError as exc:
        return False, "cannot stat %s: %s" % (path, exc)
    if stat.S_ISLNK(st.st_mode):
        return False, "%s is a symlink" % path
    if not stat.S_ISDIR(st.st_mode):
        return False, "%s is not a directory" % path
    if not trusted_owner(st, root, extra_uids):
        return False, "%s is not owned by a trusted UID" % path
    if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
        return False, "%s is group/world writable" % path
    return True, ""


def _ensure_state_dir(path: str, root: str) -> None:
    if os.path.lexists(path):
        ok, reason = safe_dir(path, root)
        if not ok:
            raise GuardError(reason)
        return
    parent = os.path.dirname(path)
    if parent and not os.path.exists(parent):
        os.makedirs(parent, mode=0o755, exist_ok=True)
    if os.path.lexists(path) and os.path.islink(path):
        raise GuardError("%s is a symlink" % path)
    os.mkdir(path, 0o700)
    model.apply_owner(path, 0, 0)


def safe_backup_dir(ctx, backup_dir: str, *, require_manifest: bool = True) -> tuple[bool, str]:
    """Validate a backup directory is contained, un-symlinked and root-owned."""
    if not backup_dir or not os.path.isabs(backup_dir):
        return False, "backup path must be absolute: %r" % (backup_dir,)
    bases = []
    if getattr(ctx, "backup_root", ""):
        bases.append(os.path.abspath(ctx.backup_root))
    default_base = model.rooted(ctx.root, model.PKG_ROOT)
    if default_base not in bases:
        bases.append(default_base)
    matched = False
    for base in bases:
        if os.path.isdir(base):
            ok, reason = safe_dir(base, ctx.root)
            if not ok:
                return False, reason
            no_link, reason = _no_symlink_below(backup_dir, base)
            if not no_link:
                # A path outside this base is not necessarily invalid; try the
                # other allowed base before rejecting.
                continue
            if os.path.realpath(backup_dir).startswith(os.path.realpath(base).rstrip("/") + "/") or \
                    os.path.realpath(backup_dir) == os.path.realpath(base):
                matched = True
                break
    if not matched:
        return False, "%s is outside the allowed backup roots" % backup_dir
    ok, reason = safe_dir(backup_dir, ctx.root)
    if not ok:
        return False, reason
    manifest = os.path.join(backup_dir, "manifest.json")
    if os.path.lexists(manifest):
        try:
            st = os.lstat(manifest)
        except OSError as exc:
            return False, "cannot stat %s: %s" % (manifest, exc)
        if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
            return False, "backup manifest is not a regular file"
        if not trusted_owner(st, ctx.root):
            return False, "backup manifest is not owned by a trusted UID"
        if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
            return False, "backup manifest is group/world writable"
    elif require_manifest:
        return False, "backup directory has no manifest.json: %s" % backup_dir
    return True, ""


# --------------------------------------------------------------------------- #
# Install lock and stale-guard recovery
# --------------------------------------------------------------------------- #

def lock_path(ctx) -> str:
    base = getattr(ctx, "backup_root", "") or model.rooted(ctx.root, model.PKG_ROOT)
    return os.path.join(base, "install.lock")


def current_boot_uuid(runner: model.Runner) -> str:
    override = os.environ.get("NULLARC_BOOT_UUID")
    if override is not None:
        return override.strip()
    try:
        result = runner.run("SYSCTL_BIN", ["-n", "kern.bootsessionuuid"], check=False)
    except model.ToolError:
        return ""
    if not result.ok:
        return ""
    value = (result.stdout or "").strip().splitlines()
    return value[0].strip() if value else ""


def _read_lock_meta(lock_dir: str, name: str) -> str | None:
    path = os.path.join(lock_dir, name)
    if not os.path.lexists(path):
        return None
    try:
        st = os.lstat(path)
    except OSError:
        return None
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode) or st.st_size > 8192:
        return None
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            return fh.read().strip()
    except OSError:
        return None


def _write_lock_meta(lock_dir: str, name: str, value: str) -> None:
    path = os.path.join(lock_dir, name)
    if os.path.islink(lock_dir):
        raise GuardError("install lock is a symlink")
    if os.path.lexists(path) and os.path.islink(path):
        raise GuardError("install lock metadata is a symlink")
    model.atomic_write(path, (value + "\n").encode("utf-8"), 0o600)
    model.apply_owner(path, 0, 0)


def _pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False
    return True


@dataclass
class LockHandle:
    path: str
    boot_uuid: str
    root: str
    recovered: dict[str, Any] = field(default_factory=dict)
    released: bool = False


def _write_marker_file(path: str, stamp: str) -> None:
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    if os.path.islink(path):
        return
    try:
        model.atomic_write(path, (stamp + "\n").encode("utf-8"), 0o600)
        model.apply_owner(path, 0, 0)
    except OSError:
        pass


def _mark_restore_incomplete(lock_dir: str, backup_dir: str | None,
                             global_path: str | None = None) -> None:
    stamp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    for base in (lock_dir, backup_dir):
        if not base or not os.path.isdir(base) or os.path.islink(base):
            continue
        _write_marker_file(os.path.join(base, "restore-incomplete"), stamp)
    if global_path:
        _write_marker_file(global_path, stamp)


def _recover_stale_lock(ctx, lock_dir: str) -> dict[str, Any]:
    global_marker = model.rooted(ctx.root, model.RESTORE_INCOMPLETE)
    if os.path.lexists(global_marker) or os.path.lexists(
            os.path.join(lock_dir, "restore-incomplete")):
        raise GuardError(
            "prior install/rollback is marked restore-incomplete; refusing to "
            "auto-recover (inspect and restore manually)")
    pid_text = _read_lock_meta(lock_dir, "pid") or ""
    boot_uuid = _read_lock_meta(lock_dir, "boot_uuid") or ""
    backup_dir = _read_lock_meta(lock_dir, "backup_dir") or ""
    installing = os.path.lexists(os.path.join(lock_dir, "installing"))
    if backup_dir and os.path.lexists(os.path.join(backup_dir, "restore-incomplete")):
        raise GuardError(
            "prior install/rollback is marked restore-incomplete in %s; refusing to "
            "auto-recover" % backup_dir)
    report: dict[str, Any] = {"stale": True, "pid": pid_text, "boot_uuid": boot_uuid,
                              "backup_dir": backup_dir, "installing": installing,
                              "recovered": False}
    if not installing:
        report["action"] = "cleared-stale-lock"
    else:
        if not backup_dir:
            raise GuardError(
                "stale install lock has an installing marker but no recorded backup_dir; "
                "refusing to continue")
        ok, reason = safe_backup_dir(ctx, backup_dir, require_manifest=True)
        if not ok:
            raise GuardError(
                "stale install backup failed containment/ownership checks: %s" % reason)
        try:
            manifest = load_manifest(backup_dir)
        except RollbackError as exc:
            raise GuardError("stale install backup manifest is unreadable: %s" % exc) from exc
        recorded_root = manifest.root or "/"
        current_root = ctx.root or "/"
        if os.path.abspath(recorded_root) != os.path.abspath(current_root):
            raise GuardError(
                "stale install backup root %s does not match --root %s" %
                (recorded_root, current_root))
        try:
            restore_manifest(manifest, backup_dir, manifest.root, verbose=ctx.verbose)
        except (RollbackError, OSError) as exc:
            _mark_restore_incomplete(lock_dir, backup_dir, global_marker)
            raise GuardError(
                "automatic recovery of crashed install failed: %s (restore-incomplete "
                "marker written)" % exc) from exc
        report["recovered"] = True
        report["action"] = "rolled-back-crashed-install"
        ctx.say("  [recover] rolled back crashed install from %s" % backup_dir)
    # Remove the stale lock directory (never follow a symlink).
    try:
        st = os.lstat(lock_dir)
    except OSError:
        st = None
    if st is not None:
        if stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode):
            raise GuardError("stale install lock is not a directory")
        model.remove_path(lock_dir)
    return report


def acquire_install_lock(ctx) -> LockHandle:
    global_marker = model.rooted(ctx.root, model.RESTORE_INCOMPLETE)
    if os.path.lexists(global_marker):
        raise GuardError(
            "restore-incomplete marker present at %s; refusing to install/upgrade "
            "until the operator repairs the state manually" % model.RESTORE_INCOMPLETE)
    lock_dir = lock_path(ctx)
    parent = os.path.dirname(lock_dir)
    _ensure_state_dir(parent, ctx.root)
    boot_uuid = current_boot_uuid(ctx.runner)
    recovered: dict[str, Any] = {}
    if os.path.lexists(lock_dir):
        try:
            st = os.lstat(lock_dir)
        except OSError as exc:
            raise GuardError("cannot stat install lock: %s" % exc) from exc
        if stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode):
            raise GuardError("install lock %s is not a real directory" % lock_dir)
        pid_text = _read_lock_meta(lock_dir, "pid") or ""
        recorded_boot = _read_lock_meta(lock_dir, "boot_uuid") or ""
        try:
            pid = int(pid_text)
        except ValueError:
            pid = 0
        same_boot = not (recorded_boot and boot_uuid and recorded_boot != boot_uuid)
        active = bool(pid > 0 and _pid_alive(pid) and same_boot)
        if active:
            raise GuardError(
                "another nullarc install is running (pid %d, lock %s)" % (pid, lock_dir))
        recovered = _recover_stale_lock(ctx, lock_dir)
        if os.path.lexists(lock_dir):
            raise GuardError("install lock %s could not be cleared" % lock_dir)
    try:
        os.mkdir(lock_dir, 0o700)
    except FileExistsError:
        raise GuardError("another nullarc install acquired lock %s" % lock_dir)
    model.apply_owner(lock_dir, 0, 0)
    _write_lock_meta(lock_dir, "pid", str(os.getpid()))
    _write_lock_meta(lock_dir, "boot_uuid", boot_uuid or "unknown")
    _write_lock_meta(lock_dir, "root", ctx.root or "/")
    _write_lock_meta(lock_dir, "started_utc", time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()))
    return LockHandle(path=lock_dir, boot_uuid=boot_uuid, root=ctx.root, recovered=recovered)


def lock_set_backup(lock: LockHandle, backup_dir: str) -> None:
    _write_lock_meta(lock.path, "backup_dir", backup_dir)
    if os.path.lexists(os.path.join(lock.path, "restore-incomplete")):
        raise GuardError("restore-incomplete marker present in %s" % lock.path)
    _write_lock_meta(lock.path, "installing", "1")


def lock_clear_installing(lock: LockHandle) -> None:
    path = os.path.join(lock.path, "installing")
    if os.path.lexists(path):
        try:
            os.unlink(path)
        except OSError:
            pass


def mark_restore_incomplete(lock: LockHandle, backup_dir: str) -> None:
    _mark_restore_incomplete(lock.path, backup_dir,
                             model.rooted(lock.root, model.RESTORE_INCOMPLETE))


def release_install_lock(lock: LockHandle) -> None:
    if lock.released:
        return
    if os.path.lexists(os.path.join(lock.path, "restore-incomplete")):
        # Leave the lock and marker in place so the next run refuses to
        # proceed until the operator repairs the state manually.
        lock.released = True
        return
    try:
        st = os.lstat(lock.path)
    except OSError:
        st = None
    if st is not None and stat.S_ISDIR(st.st_mode) and not stat.S_ISLNK(st.st_mode):
        model.remove_path(lock.path)
    lock.released = True


# --------------------------------------------------------------------------- #
# User config preservation: nvrm610.conf and app-profiles.conf
# --------------------------------------------------------------------------- #

def _extract_marked_lines(text: str) -> tuple[list[str], list[str], list[str], bool]:
    """Return (kept, dropped, notes, terminated) for the first marked block."""
    lines = text.splitlines()
    kept: list[str] = []
    dropped: list[str] = []
    notes: list[str] = []
    in_block = False
    found_start = False
    terminated = True
    for line in lines:
        stripped = line.strip()
        if not in_block and stripped == NVRCONF_BEGIN:
            in_block = True
            found_start = True
            continue
        if in_block:
            if stripped == NVRCONF_END:
                in_block = False
                terminated = True
                break
            if not stripped:
                continue
            if _SAFE_SETTING_RE.fullmatch(stripped):
                kept.append(stripped)
            else:
                dropped.append(stripped)
                notes.append("dropped unsafe line from nvrm610.conf user block")
    if found_start and in_block:
        # Never trust an unterminated block: it may be a truncated/forged tail.
        notes.append("unterminated nvrm610.conf user block ignored")
        dropped.extend(kept)
        kept = []
        terminated = False
    elif not found_start:
        terminated = True
    return kept, dropped, notes, terminated


def _strip_marked_block(text: str) -> str:
    lines = text.splitlines()
    out: list[str] = []
    in_block = False
    for line in lines:
        stripped = line.strip()
        if not in_block and stripped == NVRCONF_BEGIN:
            in_block = True
            continue
        if in_block:
            if stripped == NVRCONF_END:
                in_block = False
            continue
        out.append(line)
    result = "\n".join(out)
    if text.endswith("\n") and result:
        result += "\n"
    return result


def merge_nvrm_conf(staged_text: str, existing_text: str) -> tuple[str, dict[str, Any]]:
    """Merge the operator's safe marked settings into a staged config."""
    kept, dropped, notes, terminated = _extract_marked_lines(existing_text)
    staged_clean = _strip_marked_block(staged_text) if NVRCONF_BEGIN in staged_text else staged_text
    info: dict[str, Any] = {"kept": kept, "dropped": dropped, "notes": notes,
                            "terminated": terminated}
    if kept:
        base = staged_clean.rstrip("\n")
        merged = (base + "\n" if base else "") + NVRCONF_BEGIN + "\n" + \
            "\n".join(kept) + "\n" + NVRCONF_END + "\n"
    else:
        merged = staged_clean
    return merged, info


def snapshot_app_profiles(ctx, txn) -> dict[str, Any]:
    """Snapshot existing app-profiles.conf in the transaction manifest."""
    report: dict[str, Any] = {"present": False, "entries": []}
    seen_real: set[str] = set()
    for rel in (model.APP_PROFILES_ALIAS, model.APP_PROFILES):
        path = ctx.r(rel)
        if not os.path.lexists(path):
            continue
        real = os.path.realpath(path) if not os.path.islink(path) else path
        if real in seen_real:
            continue
        seen_real.add(real)
        try:
            entry = txn.snapshot("nvmtl", rel)
        except OSError as exc:
            report.setdefault("warnings", []).append(
                "cannot snapshot %s: %s" % (rel, exc))
            continue
        report["present"] = True
        report["entries"].append({"rel": rel, "kind": entry.kind})
    return report


# --------------------------------------------------------------------------- #
# Shader cache safety, stash and restore
# --------------------------------------------------------------------------- #

def _candidate_cache_dirs(root: str) -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    seen_real: set[str] = set()
    for base_rel in (model.NVMTL_DIR, model.NVMTL_ALIAS):
        base = model.rooted(root, base_rel)
        for name in _CACHE_NAMES:
            path = os.path.join(base, name)
            if not os.path.lexists(path):
                continue
            real = os.path.realpath(path) if not os.path.islink(path) else path
            if real in seen_real:
                continue
            seen_real.add(real)
            out.append((name, path))
    return out


def validate_cache_dir(path: str, root: str, *, extra_uids: Iterable[int] = ()) -> tuple[bool, list[str]]:
    """Check every entry of a shader cache tree before trusting it."""
    issues: list[str] = []
    allowed = set(extra_uids)
    ws = _windowserver_uid()
    if ws is not None:
        allowed.add(ws)
    if os.path.islink(path):
        return False, ["cache root is a symlink"]
    ok, reason = safe_dir(path, root, extra_uids=allowed)
    if not ok:
        return False, [reason]
    root_real = os.path.realpath(path)
    for dirpath, dirnames, filenames in os.walk(path, followlinks=False):
        kept: list[str] = []
        for name in sorted(dirnames):
            entry = os.path.join(dirpath, name)
            rel = os.path.relpath(entry, path)
            try:
                st = os.lstat(entry)
            except OSError as exc:
                issues.append("%s: %s" % (rel, exc))
                continue
            if stat.S_ISLNK(st.st_mode):
                target = os.path.realpath(entry)
                if not (target == root_real or target.startswith(root_real + "/")):
                    issues.append("%s: symlink escapes cache root" % rel)
                continue
            if not stat.S_ISDIR(st.st_mode):
                issues.append("%s: unexpected directory entry type" % rel)
                continue
            if not trusted_owner(st, root, allowed):
                issues.append("%s: untrusted owner %d" % (rel, st.st_uid))
            if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
                issues.append("%s: group/world writable" % rel)
            kept.append(name)
        dirnames[:] = kept
        for name in sorted(filenames):
            entry = os.path.join(dirpath, name)
            rel = os.path.relpath(entry, path)
            try:
                st = os.lstat(entry)
            except OSError as exc:
                issues.append("%s: %s" % (rel, exc))
                continue
            if stat.S_ISLNK(st.st_mode):
                target = os.path.realpath(entry)
                if not (target == root_real or target.startswith(root_real + "/")):
                    issues.append("%s: symlink escapes cache root" % rel)
                continue
            if not stat.S_ISREG(st.st_mode):
                issues.append("%s: not a regular file" % rel)
                continue
            if not trusted_owner(st, root, allowed):
                issues.append("%s: untrusted owner %d" % (rel, st.st_uid))
            if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
                issues.append("%s: group/world writable" % rel)
    return not issues, issues


def _cache_entries(src: str, root: str) -> list[dict[str, Any]]:
    entries: list[dict[str, Any]] = []
    for dirpath, dirnames, filenames in os.walk(src, followlinks=False):
        kept: list[str] = []
        for name in sorted(dirnames):
            p = os.path.join(dirpath, name)
            rel = os.path.relpath(p, src)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                entries.append({"rel": rel, "kind": "symlink", "target": os.readlink(p)})
            else:
                entries.append({"rel": rel, "kind": "dir",
                                "mode": stat.S_IMODE(st.st_mode),
                                "uid": st.st_uid, "gid": st.st_gid})
                kept.append(name)
        dirnames[:] = kept
        for name in sorted(filenames):
            p = os.path.join(dirpath, name)
            rel = os.path.relpath(p, src)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                entries.append({"rel": rel, "kind": "symlink", "target": os.readlink(p)})
            else:
                entries.append({"rel": rel, "kind": "file",
                                "mode": stat.S_IMODE(st.st_mode),
                                "uid": st.st_uid, "gid": st.st_gid})
    return entries


def _copy_cache_out(src: str, dst: str, entries: list[dict[str, Any]]) -> None:
    _ensure_dir(dst)
    st = os.lstat(src)
    os.chmod(dst, stat.S_IMODE(st.st_mode))
    for entry in entries:
        p = os.path.join(dst, entry["rel"])
        if entry["kind"] == "dir":
            _ensure_dir(p)
            os.chmod(p, entry["mode"])
        elif entry["kind"] == "file":
            _ensure_dir(os.path.dirname(p))
            shutil.copy2(os.path.join(src, entry["rel"]), p)
            os.chmod(p, entry["mode"])
            model.apply_owner(p, entry["uid"], entry["gid"])
        elif entry["kind"] == "symlink":
            _ensure_dir(os.path.dirname(p))
            if os.path.lexists(p):
                model.remove_path(p)
            os.symlink(entry["target"], p)
    for entry in entries:
        if entry["kind"] == "dir":
            p = os.path.join(dst, entry["rel"])
            model.apply_owner(p, entry["uid"], entry["gid"])
    model.apply_owner(dst, st.st_uid, st.st_gid)


def _copy_cache_back(src: str, dst: str, entries: list[dict[str, Any]]) -> None:
    _ensure_dir(dst)
    for entry in entries:
        srcp = os.path.join(src, entry["rel"])
        dstp = os.path.join(dst, entry["rel"])
        if entry["kind"] == "dir":
            _ensure_dir(dstp)
            os.chmod(dstp, entry["mode"])
        elif entry["kind"] == "file":
            _ensure_dir(os.path.dirname(dstp))
            shutil.copy2(srcp, dstp)
            os.chmod(dstp, entry["mode"])
            model.apply_owner(dstp, entry["uid"], entry["gid"])
        elif entry["kind"] == "symlink":
            _ensure_dir(os.path.dirname(dstp))
            if os.path.lexists(dstp):
                model.remove_path(dstp)
            os.symlink(entry["target"], dstp)
    for entry in entries:
        if entry["kind"] == "dir":
            os.chmod(os.path.join(dst, entry["rel"]), entry["mode"])
            model.apply_owner(os.path.join(dst, entry["rel"]), entry["uid"], entry["gid"])
    model.apply_owner(dst, 0, 0)


def inspect_caches(root: str) -> dict[str, Any]:
    """Read-only validation report for the shader caches (used by dry-run)."""
    report: dict[str, Any] = {"stashed": [], "unsafe": [], "notes": [], "restored": []}
    for name, path in _candidate_cache_dirs(root):
        ok, issues = validate_cache_dir(path, root)
        if ok:
            report["stashed"].append({"name": name, "path": model.unrooted(root, path),
                                      "entries": 0})
        else:
            report["unsafe"].append({"name": name, "path": model.unrooted(root, path),
                                     "issues": issues})
            report["notes"].append(
                "cache %s would be rejected (%s); next install starts clean" %
                (name, "; ".join(issues[:3])))
    return report


def stash_caches(root: str, stash_dir: str, *, clean_unsafe: bool = True) -> dict[str, Any]:
    """Copy safe ``aircache``/``spvcache`` trees into ``stash_dir``.

    Any cache tree that fails validation is removed when ``clean_unsafe`` is
    true so the next start is clean; a note explains why.
    """
    report: dict[str, Any] = {"stash_dir": stash_dir, "stashed": [], "unsafe": [],
                              "notes": [], "restored": []}
    candidates = _candidate_cache_dirs(root)
    if not candidates:
        return report
    os.makedirs(stash_dir, mode=0o700, exist_ok=True)
    os.chmod(stash_dir, 0o700)
    model.apply_owner(stash_dir, 0, 0)
    for name, path in candidates:
        ok, issues = validate_cache_dir(path, root)
        if not ok:
            report["unsafe"].append({"name": name, "path": model.unrooted(root, path),
                                     "issues": issues})
            report["notes"].append(
                "cache %s rejected (%s); starting clean" % (name, "; ".join(issues[:3])))
            if clean_unsafe:
                try:
                    model.remove_path(path)
                except OSError as exc:
                    report["notes"].append("could not remove unsafe cache %s: %s" % (name, exc))
            continue
        entries = _cache_entries(path, root)
        dst = os.path.join(stash_dir, name)
        model.remove_path(dst)
        _copy_cache_out(path, dst, entries)
        meta = {"name": name, "live_rel": model.unrooted(root, path), "entries": entries}
        with open(os.path.join(stash_dir, name + ".json"), "w", encoding="utf-8") as fh:
            json.dump(meta, fh, indent=2, sort_keys=True)
            fh.write("\n")
        report["stashed"].append({"name": name, "path": model.unrooted(root, path),
                                  "entries": len(entries)})
    return report


def restore_caches(root: str, stash_dir: str, report: dict[str, Any]) -> dict[str, Any]:
    """Restore previously stashed safe caches; keep existing live trees."""
    for item in list(report.get("stashed", [])):
        name = item["name"]
        meta_path = os.path.join(stash_dir, name + ".json")
        src = os.path.join(stash_dir, name)
        if not os.path.isfile(meta_path) or not os.path.isdir(src):
            continue
        try:
            with open(meta_path, "r", encoding="utf-8") as fh:
                meta = json.load(fh)
        except (OSError, ValueError) as exc:
            report.setdefault("notes", []).append("cache metadata unreadable for %s: %s" % (name, exc))
            continue
        live_rel = meta.get("live_rel", "")
        if not isinstance(live_rel, str) or not live_rel.startswith("/"):
            report.setdefault("notes", []).append("cache metadata path invalid for %s" % name)
            continue
        dest = model.rooted(root, live_rel)
        if os.path.lexists(dest):
            report.setdefault("notes", []).append(
                "cache %s already present after upgrade; kept existing" % name)
            continue
        try:
            _copy_cache_back(src, dest, meta.get("entries", []))
            report.setdefault("restored", []).append({"name": name, "path": live_rel})
        except OSError as exc:
            report.setdefault("notes", []).append("could not restore cache %s: %s" % (name, exc))
            model.remove_path(dest)
    try:
        model.remove_path(stash_dir)
    except OSError:
        pass
    return report


# --------------------------------------------------------------------------- #
# Guard daemon installation
# --------------------------------------------------------------------------- #

def _template_dir() -> str:
    return os.environ.get("NULLARC_LAUNCHD_DIR") or LAUNCHD_SOURCE_DIR


def _template(name: str) -> str:
    path = os.path.join(_template_dir(), name)
    if not os.path.isfile(path):
        raise GuardError("guard template missing: %s" % path)
    return path


def _install_file_atomic(src: str, dest: str, mode: int) -> int:
    _ensure_dir(os.path.dirname(dest))
    tmp = "%s.nullarc-new.%d" % (dest, os.getpid())
    model.remove_path(tmp)
    shutil.copy2(src, tmp)
    os.chmod(tmp, mode)
    os.replace(tmp, dest)
    model.apply_owner(dest, 0, 0)
    return os.stat(dest).st_ino


def _install_guard_pair(ctx, txn, *, plist_live: str, script_live: str,
                        plist_template: str, script_template: str,
                        component: str, dry_run: bool) -> dict[str, Any]:
    plist_src = _template(plist_template)
    script_src = _template(script_template)
    res = model.plutil_lint(ctx.runner, plist_src)
    if not res.ok:
        raise GuardError("guard plist %s fails plutil -lint: %s" % (
            plist_template, (res.stderr or res.stdout).strip()))
    if dry_run:
        ctx.say("  [plan] guard %s -> %s + %s" % (plist_template, plist_live, script_live))
        return {"plist": plist_live, "script": script_live, "planned": True}
    # Snapshot before installing so a failed transaction removes or restores it.
    txn.snapshot(component, plist_live)
    txn.snapshot(component, script_live)
    plist_inode = _install_file_atomic(plist_src, ctx.r(plist_live), 0o644)
    script_inode = _install_file_atomic(script_src, ctx.r(script_live), 0o755)
    return {"plist": plist_live, "plist_inode": plist_inode,
            "script": script_live, "script_inode": script_inode}


def _write_state_file(ctx, txn, live_rel: str, data: bytes, mode: int = 0o600,
                      dry_run: bool = False) -> dict[str, Any]:
    if dry_run:
        ctx.say("  [plan] write installer state %s" % live_rel)
        return {"path": live_rel, "planned": True}
    txn.snapshot("daemons", live_rel)
    path = ctx.r(live_rel)
    model.atomic_write(path, data, mode)
    model.apply_owner(path, 0, 0)
    return {"path": live_rel, "mode": oct(mode)}


def _remove_state_file(ctx, txn, live_rel: str, dry_run: bool = False) -> None:
    path = ctx.r(live_rel)
    if not os.path.lexists(path):
        return
    if dry_run:
        ctx.say("  [plan] remove installer state %s" % live_rel)
        return
    txn.snapshot("daemons", live_rel)
    model.remove_path(path)


def arm_bootguard(ctx, txn, *, dry_run: bool = False) -> dict[str, Any]:
    report = _install_guard_pair(
        ctx, txn,
        plist_live=model.BOOTGUARD_PLIST,
        script_live=model.BOOTGUARD_SCRIPT,
        plist_template="local.nullarc.bootguard.plist",
        script_template="phx-bootguard.sh",
        component="daemons", dry_run=dry_run)
    if dry_run:
        report["armed_marker"] = model.BOOTGUARD_ARMED
        return report
    _write_state_file(ctx, txn, model.BOOTGUARD_ARMED,
                      b"nullarc-bootguard/1\n", 0o600)
    # A fresh upgrade starts a fresh health window.
    for rel in (model.BOOT_OK, model.LASTGOOD_TRIGGER, model.BOOTGUARD_REBOOTED):
        _remove_state_file(ctx, txn, rel)
    _write_state_file(ctx, txn, model.FAIL_COUNT, b"0\n", 0o600)
    report["armed_marker"] = model.BOOTGUARD_ARMED
    return report


def arm_lastgood(ctx, txn, backup_dir: str, *, dry_run: bool = False) -> dict[str, Any]:
    ok, reason = safe_backup_dir(ctx, backup_dir, require_manifest=True)
    if not ok:
        raise GuardError("refusing to arm lastgood against unsafe backup: %s" % reason)
    manifest_path = os.path.join(backup_dir, "manifest.json")
    manifest_sha = model.sha256_file(manifest_path)
    report = _install_guard_pair(
        ctx, txn,
        plist_live=model.LASTGOOD_PLIST,
        script_live=model.LASTGOOD_SCRIPT,
        plist_template="local.nullarc.lastgood.plist",
        script_template="phx-lastgood.sh",
        component="daemons", dry_run=dry_run)
    state_text = "\n".join([
        "VERSION=1",
        "BACKUP_DIR=%s" % backup_dir,
        "ROOT=%s" % (ctx.root or ""),
        "MANIFEST_SHA256=%s" % manifest_sha,
        "ARMED_UTC=%s" % time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    ]) + "\n"
    try:
        data = state_text.encode("utf-8")
    except UnicodeEncodeError as exc:
        raise GuardError("backup path is not encodable in the lastgood state file") from exc
    state = _write_state_file(ctx, txn, model.LASTGOOD_STATE, data, 0o600,
                              dry_run=dry_run)
    report.update({"backup_dir": backup_dir, "manifest_sha256": manifest_sha,
                   "state": state})
    return report


def install_guards(ctx, txn, *, bootguard: bool = True, lastgood: bool = False,
                   backup_dir: str | None = None, dry_run: bool = False) -> dict[str, Any]:
    report: dict[str, Any] = {}
    if bootguard:
        report["bootguard"] = arm_bootguard(ctx, txn, dry_run=dry_run)
    if lastgood:
        if not backup_dir:
            raise GuardError("lastgood requested without a recorded backup directory")
        report["lastgood"] = arm_lastgood(ctx, txn, backup_dir, dry_run=dry_run)
    return report


# --------------------------------------------------------------------------- #
# Runtime toolkit copy (used by the boot-time guard/OTA scripts)
# --------------------------------------------------------------------------- #

NULLARC_RUNTIME_DIR = model.NULLARC_SUPPORT + "/nullarc"
_INSTALLER_SOURCE_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def runtime_toolkit_files() -> list[tuple[str, str, int]]:
    """(live_rel, source_abs, mode) for the Python runtime shipped to target."""
    ctl = os.path.join(_INSTALLER_SOURCE_DIR, "nullarc_ctl.py")
    if not os.path.isfile(ctl):
        raise GuardError("runtime toolkit source missing: %s" % ctl)
    out: list[tuple[str, str, int]] = [(NULLARC_RUNTIME_DIR + "/nullarc_ctl.py", ctl, 0o755)]
    lib_dir = os.path.join(_INSTALLER_SOURCE_DIR, "nullarc_lib")
    try:
        names = sorted(os.listdir(lib_dir))
    except OSError as exc:
        raise GuardError("runtime toolkit library missing: %s" % exc) from exc
    for name in names:
        if not name.endswith(".py"):
            continue
        src = os.path.join(lib_dir, name)
        if not os.path.isfile(src):
            continue
        out.append((NULLARC_RUNTIME_DIR + "/nullarc_lib/" + name, src, 0o644))
    return out


def install_runtime_toolkit(ctx, txn, *, dry_run: bool = False) -> dict[str, Any]:
    files = runtime_toolkit_files()
    if dry_run:
        ctx.say("  [plan] runtime toolkit -> %s (%d files)" % (NULLARC_RUNTIME_DIR, len(files)))
        return {"dir": NULLARC_RUNTIME_DIR, "files": [rel for rel, _, _ in files],
                "planned": True}
    dest_root = ctx.r(NULLARC_RUNTIME_DIR)
    for component_path in (ctx.r(model.NULLARC_SUPPORT), dest_root,
                           os.path.join(dest_root, "nullarc_lib")):
        if os.path.islink(component_path):
            raise GuardError("runtime toolkit path is a symlink: %s" % component_path)
    txn.snapshot("daemons", NULLARC_RUNTIME_DIR)
    for rel, src, mode in files:
        dest = ctx.r(rel)
        _install_file_atomic(src, dest, mode)
    return {"dir": NULLARC_RUNTIME_DIR, "files": [rel for rel, _, _ in files]}
