# SPDX-License-Identifier: MIT
"""Durable transactional backups, rollback and interrupted-setup recovery.

The unified ``setup`` transaction snapshots every artifact it may replace
*before* the first live change, verifies the backup copies, writes a durable
manifest, and records a state marker under
``/private/var/db/nullarc-ctl``.  Every live replacement is atomic (directories
and files are exchanged with ``renamex_np(RENAME_SWAP)``); the displaced
original inode is kept alongside the verified backup copy so rollback can
restore both bytes and inodes when the filesystem allows it.

Backup file data and manifest JSON/TSV are fsynced fail-closed before the first
live change; regular-file fsync never ignores errors.  Only the narrow
platform/filesystem-unsupported directory-fsync errno values (``EINVAL``,
``ENOTSUP``, ``EOPNOTSUPP``) are tolerated for directory descriptors.

If a later step fails, all touched artifacts are restored in reverse order and
verified.  A rollback failure is never masked: evidence and the active marker
stay in place and the error carries a real, usable recovery command.  Cleanup
only removes transaction-created paths and preserves preexisting parents
(including an explicitly supplied empty backup directory and its mode).
"""

from __future__ import annotations

import errno
import hashlib
import json
import os
import pathlib
import shlex
import shutil
import stat
import tempfile
from typing import Any, Iterable, Sequence

from . import common

SETUP_MANIFEST_SCHEMA = "nullarc-ctl-setup/1"
ACTIVE_MARKER_SCHEMA = "nullarc-ctl-active-setup/1"
STATE_DIR_SYSTEM = "/private/var/db/nullarc-ctl"


class RollbackError(common.OpsError):
    """Raised when restoring a transaction backup cannot be verified."""

    def __init__(self, message: str, report: dict[str, Any] | None = None) -> None:
        super().__init__(message)
        self.report = report or {}


# --------------------------------------------------------------------------- #
# Small I/O / hashing helpers
# --------------------------------------------------------------------------- #

def _utc_compact() -> str:
    return common.utc_now_iso().replace("-", "").replace(":", "").replace("+0000", "Z")


def _safe_name(name: str) -> str:
    cleaned = "".join(ch if ch.isalnum() or ch in "._-" else "_" for ch in name)
    return cleaned or "entry"


# Directory fsync is not supported on every platform/filesystem.  Only these
# narrow, explicitly documented "unsupported operation" errno values are
# tolerated for directory descriptors; regular-file fsync and every other
# directory fsync error (EIO, ENOSPC, EACCES, ...) fail closed.
_DIR_SYNC_UNSUPPORTED_ERRNOS = frozenset({
    errno.EINVAL,
    errno.ENOTSUP,
    errno.EOPNOTSUPP,
})


def _wrap_io_error(path: str, operation: str, exc: OSError) -> OSError:
    err = exc.errno if exc.errno is not None else errno.EIO
    detail = exc.strerror or str(exc)
    return OSError(err, f"{operation} failed for {path}: {detail}", path)


def _fsync_fd(
    fd: int,
    path: str,
    *,
    kind: str = "file",
    allow_unsupported_dir: bool = False,
) -> bool:
    """fsync ``fd`` fail-closed; optionally tolerate unsupported dir sync only."""
    try:
        os.fsync(fd)
    except OSError as exc:
        if allow_unsupported_dir and exc.errno in _DIR_SYNC_UNSUPPORTED_ERRNOS:
            return False
        raise _wrap_io_error(path, f"fsync({kind})", exc) from exc
    return True


def _fsync_file(path: str) -> None:
    """fsync a regular file; every open/fsync error fails closed."""
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError as exc:
        raise _wrap_io_error(path, "open for fsync(file)", exc) from exc
    try:
        _fsync_fd(fd, path, kind="file")
    finally:
        os.close(fd)


def _fsync_dir(path: str) -> bool:
    """fsync a directory fd fail-closed, except documented unsupported dir sync.

    Only ``EINVAL`` / ``ENOTSUP`` / ``EOPNOTSUPP`` returned by ``fsync(2)`` on a
    directory descriptor are tolerated (platform/filesystem does not support
    directory fsync); in that narrow case ``False`` is returned.  Open errors
    and all other fsync errors (EIO/ENOSPC/...) propagate.  ``_fsync_file``
    never ignores any error.
    """
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError as exc:
        raise _wrap_io_error(path, "open for fsync(directory)", exc) from exc
    try:
        return _fsync_fd(fd, path, kind="directory", allow_unsupported_dir=True)
    finally:
        os.close(fd)


def _fsync_tree(root: str) -> None:
    def _raise_walk_error(exc: OSError) -> None:
        raise _wrap_io_error(root, "walk for fsync", exc) from exc

    for dirpath, dirnames, filenames in os.walk(
        root, followlinks=False, onerror=_raise_walk_error
    ):
        dirnames.sort()
        for name in sorted(filenames):
            full = os.path.join(dirpath, name)
            if not os.path.islink(full):
                _fsync_file(full)
        _fsync_dir(dirpath)


def _sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _tree_state(path: str) -> dict[str, str]:
    """Map every path below ``path`` to a type/content/mode/target signature."""
    out: dict[str, str] = {}

    def walk(current: str, rel: str) -> None:
        st = os.lstat(current)
        if stat.S_ISLNK(st.st_mode):
            out[rel or "."] = "symlink:" + os.readlink(current)
            return
        if stat.S_ISDIR(st.st_mode):
            out[rel or "."] = "dir:%04o" % stat.S_IMODE(st.st_mode)
            with os.scandir(current) as it:
                entries = sorted(it, key=lambda e: e.name)
            for entry in entries:
                child_rel = f"{rel}/{entry.name}" if rel else entry.name
                walk(entry.path, child_rel)
            return
        if stat.S_ISREG(st.st_mode):
            out[rel or "."] = "file:%s:%04o:%d" % (
                _sha256_file(current), stat.S_IMODE(st.st_mode), st.st_size
            )
            return
        out[rel or "."] = "other:%o" % stat.S_IFMT(st.st_mode)

    walk(path, "")
    return out


def _tree_digest(path: str) -> str:
    state = _tree_state(path)
    h = hashlib.sha256()
    for key in sorted(state):
        h.update(key.encode("utf-8"))
        h.update(b"\0")
        h.update(state[key].encode("utf-8"))
        h.update(b"\n")
    return h.hexdigest()


def _remove_any(path: str) -> None:
    if not os.path.lexists(path):
        return
    if os.path.islink(path) or not os.path.isdir(path):
        os.unlink(path)
    else:
        shutil.rmtree(path)


def _atomic_write_json(path: str, data: dict[str, Any]) -> None:
    parent = os.path.dirname(path)
    os.makedirs(parent, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".nullarc-tx.", dir=parent)
    try:
        payload = (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")
        with os.fdopen(fd, "wb") as fh:
            fh.write(payload)
            fh.flush()
            _fsync_fd(fh.fileno(), path, kind="json")
        os.chmod(tmp, 0o600)
        os.replace(tmp, path)
        _fsync_dir(parent)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def _copy_file_verified(src: str, dst: str) -> str:
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)
    _fsync_file(dst)
    _fsync_dir(os.path.dirname(dst))
    return _sha256_file(dst)


def _copy_tree_verified(src: str, dst: str) -> str:
    if os.path.lexists(dst):
        _remove_any(dst)
    shutil.copytree(src, dst, symlinks=True)
    _fsync_tree(dst)
    _fsync_dir(os.path.dirname(dst))
    return _tree_digest(dst)


def _strip_root(runner: common.CommandRunner, live_path: str) -> str:
    root = runner.root
    if root and (live_path == root or live_path.startswith(root.rstrip("/") + "/")):
        rel = live_path[len(root):]
        return rel if rel.startswith("/") else "/" + rel
    return live_path


def recovery_command(runner: common.CommandRunner, backup_dir: str) -> str:
    parts = ["sudo", "./nullarc-ctl", "rollback", "--backup-dir", backup_dir]
    if runner.root:
        parts.extend(["--root", runner.root])
    parts.append("--apply")
    return " ".join(shlex.quote(p) for p in parts)


# --------------------------------------------------------------------------- #
# Active state marker (lock + interrupted-setup detection)
# --------------------------------------------------------------------------- #

def state_dir(runner: common.CommandRunner) -> str:
    return runner.path(STATE_DIR_SYSTEM)


def active_marker_path(runner: common.CommandRunner) -> str:
    return os.path.join(state_dir(runner), "active-setup.json")


def read_active_marker(runner: common.CommandRunner) -> dict[str, Any] | None:
    path = active_marker_path(runner)
    if not os.path.lexists(path):
        return None
    try:
        with open(path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        if not isinstance(data, dict):
            raise ValueError("marker is not an object")
        data["_path"] = path
        return data
    except (OSError, ValueError) as exc:
        return {"_path": path, "corrupt": True, "error": str(exc)}


def _ensure_dirs_tracked(path: str, mode: int, created: list[str]) -> None:
    """Create missing directories and record only the directories we created.

    Existing parents are never chmod'ed or recorded, so cleanup can only touch
    paths that did not exist before this transaction.
    """
    target = os.path.abspath(path)
    missing: list[str] = []
    cur = target
    while cur and cur != "/" and not os.path.lexists(cur):
        missing.append(cur)
        nxt = os.path.dirname(cur)
        if nxt == cur:
            break
        cur = nxt
    if cur and os.path.lexists(cur) and not os.path.isdir(cur):
        raise OSError(errno.ENOTDIR, f"path exists and is not a directory: {cur}", cur)
    for directory in reversed(missing):
        try:
            os.mkdir(directory, mode)
        except FileExistsError:
            if os.path.islink(directory) or not os.path.isdir(directory):
                raise OSError(
                    errno.ENOTDIR,
                    f"path exists and is not a directory: {directory}",
                    directory,
                )
            continue
        created.append(directory)
        os.chmod(directory, mode)


def try_acquire_active_marker(
    runner: common.CommandRunner,
    *,
    backup_dir: str,
    purpose: str,
) -> dict[str, Any] | None:
    """Atomically create the active marker; return None if one already exists.

    Only directories created for this marker are recorded in the marker's
    ``created_dirs`` list for later targeted cleanup.  If marker write/fsync
    fails, the newly created marker (and empty created parents) are removed on
    a best-effort basis; prior directories are never touched.
    """
    path = active_marker_path(runner)
    parent = os.path.dirname(path)
    created_dirs: list[str] = []
    marker_created = False
    try:
        _ensure_dirs_tracked(parent, 0o700, created_dirs)
        for created_parent in sorted({os.path.dirname(d) for d in created_dirs}):
            _fsync_dir(created_parent)
        payload = {
            "schema": ACTIVE_MARKER_SCHEMA,
            "backup_dir": os.path.abspath(backup_dir),
            "manifest_path": os.path.join(os.path.abspath(backup_dir), "manifest.json"),
            "pid": os.getpid(),
            "root": runner.root or "/",
            "purpose": purpose,
            "started_utc": common.utc_now_iso(),
            "status": "starting",
            "created_dirs": list(created_dirs),
        }
        try:
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        except FileExistsError:
            return None
        marker_created = True
        try:
            data = (json.dumps(payload, indent=2, sort_keys=True) + "\n").encode("utf-8")
            os.write(fd, data)
            _fsync_fd(fd, path, kind="active-marker")
        finally:
            os.close(fd)
        _fsync_dir(parent)
        return payload
    except BaseException:
        if marker_created:
            try:
                if os.path.lexists(path):
                    os.unlink(path)
            except OSError:
                pass
            try:
                _fsync_dir(parent)
            except OSError:
                pass
        _prune_created_dirs(created_dirs)
        raise


def update_active_marker(runner: common.CommandRunner, payload: dict[str, Any]) -> None:
    marker = read_active_marker(runner)
    if marker is None:
        return
    if marker.get("backup_dir") not in (None, payload.get("backup_dir")):
        return
    clean = {k: v for k, v in payload.items() if not k.startswith("_")}
    _atomic_write_json(active_marker_path(runner), clean)


def _prune_created_dirs(created: Iterable[str]) -> list[str]:
    """Remove only listed directories that are empty and still directories.

    Never climbs to parents and never removes preexisting paths or non-empty
    evidence directories.  Returns the directories actually removed.
    """
    removed: list[str] = []
    unique = sorted(
        {os.path.abspath(p) for p in created if p},
        key=lambda p: (p.count(os.sep), len(p)),
        reverse=True,
    )
    for directory in unique:
        try:
            if os.path.islink(directory) or not os.path.isdir(directory):
                continue
            if os.listdir(directory):
                continue
            os.rmdir(directory)
            removed.append(directory)
        except OSError:
            continue
    return removed


def clear_active_marker(
    runner: common.CommandRunner,
    *,
    backup_dir: str | None = None,
) -> None:
    path = active_marker_path(runner)
    if not os.path.lexists(path):
        return
    marker = read_active_marker(runner) or {}
    if backup_dir is not None:
        if marker.get("backup_dir") not in (None, os.path.abspath(backup_dir)):
            return
    created_dirs = marker.get("created_dirs") or []
    if not isinstance(created_dirs, list):
        created_dirs = []
    parent = os.path.dirname(path)
    parent_abs = os.path.abspath(parent)
    safe_created: list[str] = []
    for item in created_dirs:
        if not isinstance(item, str) or not os.path.isabs(item):
            continue
        candidate = os.path.abspath(item)
        # Marker-created state directories must be ancestors of the marker
        # directory itself (never arbitrary paths from a tampered marker).
        if candidate == parent_abs or parent_abs.startswith(candidate.rstrip("/") + "/"):
            safe_created.append(candidate)
    created_dirs = safe_created
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
    fsync_error: OSError | None = None
    try:
        _fsync_dir(parent)
    except OSError as exc:
        fsync_error = exc
    _prune_created_dirs([str(d) for d in created_dirs])
    if fsync_error is not None:
        raise fsync_error


# --------------------------------------------------------------------------- #
# Backup directory selection & snapshot capture
# --------------------------------------------------------------------------- #

def choose_backup_dir(
    runner: common.CommandRunner,
    explicit: str | None = None,
    *,
    purpose: str = "setup",
) -> str:
    """Return a fresh, unique backup directory (never reuses non-empty evidence)."""
    if explicit:
        cand = os.path.abspath(explicit)
        if os.path.lexists(cand):
            if not os.path.isdir(cand) or os.path.islink(cand):
                raise common.OpsError(f"backup path exists and is not a directory: {cand}")
            if not os.listdir(cand):
                return cand
        else:
            return cand
        base = f"{cand.rstrip('/')}-{_utc_compact()}-{os.getpid()}"
    else:
        root = os.path.join(state_dir(runner), f"{purpose}-backups")
        base = os.path.join(root, f"{purpose}-{_utc_compact()}-{os.getpid()}")
    cand = base
    n = 1
    while os.path.lexists(cand):
        cand = f"{base}-{n}"
        n += 1
    return cand


def _missing_ancestors(runner: common.CommandRunner, live_path: str) -> list[str]:
    """Return not-yet-existing parent directories (shallow -> deep)."""
    root = os.path.abspath(runner.root) if runner.root else "/"
    missing: list[str] = []
    cur = os.path.dirname(os.path.abspath(live_path))
    while cur and cur != root and cur != "/":
        if runner.root and not (cur == root or cur.startswith(root.rstrip("/") + "/")):
            break
        if os.path.lexists(cur):
            break
        missing.append(cur)
        nxt = os.path.dirname(cur)
        if nxt == cur:
            break
        cur = nxt
    missing.reverse()
    return missing


class SetupTransaction:
    """Snapshot-before-change transaction with durable manifest and rollback."""

    def __init__(
        self,
        runner: common.CommandRunner,
        *,
        backup_dir: str | None = None,
        purpose: str = "setup",
        dry_run: bool = False,
    ) -> None:
        self.runner = runner
        self.purpose = purpose
        self.dry_run = dry_run
        self.backup_dir = choose_backup_dir(runner, backup_dir, purpose=purpose)
        self.files_dir = os.path.join(self.backup_dir, "files")
        self.displaced_dir = os.path.join(self.backup_dir, "displaced")
        self.staging_dir = os.path.join(self.backup_dir, "staging")
        self.rolled_back_dir = os.path.join(self.backup_dir, "rolled-back")
        self.manifest_path = os.path.join(self.backup_dir, "manifest.json")
        self.entries: list[dict[str, Any]] = []
        self._by_live: dict[str, dict[str, Any]] = {}
        self._counter = 0
        self.data: dict[str, Any] = {}
        self._marker_payload: dict[str, Any] | None = None
        self._prepared = False
        self._backup_dir_preexisting = (
            os.path.isdir(self.backup_dir) and not os.path.islink(self.backup_dir)
        )
        self._created_dirs: list[str] = []
        self.cleanup_report: dict[str, Any] = {}

    # -- lifecycle ---------------------------------------------------------
    def acquire(self) -> None:
        try:
            marker = try_acquire_active_marker(
                self.runner,
                backup_dir=self.backup_dir,
                purpose=self.purpose,
            )
        except OSError as exc:
            raise common.OpsError(
                f"failed to create durable setup transaction marker: {exc}"
            ) from exc
        if marker is None:
            raise common.OpsError(
                "another setup transaction is already active "
                f"({active_marker_path(self.runner)}); run recovery first"
            )
        self._marker_payload = marker

    def prepare(self, targets: Sequence[dict[str, Any]]) -> dict[str, Any]:
        """Snapshot every target path (and absent parents) before any live change."""
        if self.dry_run:
            raise common.OpsError("internal: dry-run transaction cannot write backups")
        if not self._marker_payload:
            self.acquire()
        if self._backup_dir_preexisting:
            if os.path.islink(self.backup_dir) or not os.path.isdir(self.backup_dir):
                raise common.OpsError(
                    f"backup path changed while preparing transaction: {self.backup_dir}"
                )
            if os.listdir(self.backup_dir):
                raise common.OpsError(
                    f"previously empty backup directory became non-empty; refusing to mix evidence: "
                    f"{self.backup_dir}"
                )
        else:
            if os.path.lexists(self.backup_dir):
                raise common.OpsError(
                    f"backup path appeared concurrently; refusing to touch it: {self.backup_dir}"
                )
            _ensure_dirs_tracked(self.backup_dir, 0o700, self._created_dirs)
        for directory in (
            self.files_dir,
            self.displaced_dir,
            self.staging_dir,
            self.rolled_back_dir,
        ):
            _ensure_dirs_tracked(directory, 0o700, self._created_dirs)
        # Make created directory entries durable before any backup or manifest.
        for parent in sorted({os.path.dirname(d) for d in self._created_dirs}):
            _fsync_dir(parent)

        normalized: list[dict[str, Any]] = []
        seen_live: set[str] = set()
        for t in targets:
            live = os.path.abspath(t["live_path"])
            if live in seen_live:
                continue
            seen_live.add(live)
            normalized.append({
                "live_path": live,
                "system_path": t.get("system_path") or _strip_root(self.runner, live),
                "restore": t.get("restore") or "atomic",
                "label": t.get("label") or os.path.basename(live),
                "preserve": bool(t.get("preserve", False)),
                "hardlink_backup": bool(t.get("hardlink_backup", False)),
            })
            for parent in _missing_ancestors(self.runner, live):
                if parent in seen_live:
                    continue
                seen_live.add(parent)
                normalized.insert(len(normalized) - 1, {
                    "live_path": parent,
                    "system_path": _strip_root(self.runner, parent),
                    "restore": "remove_dir",
                    "label": "created parent directory",
                    "preserve": False,
                    "auto_parent": True,
                })

        for desc in normalized:
            self._capture(desc)

        self.data = {
            "schema": SETUP_MANIFEST_SCHEMA,
            "created_utc": common.utc_now_iso(),
            "root": self.runner.root or "/",
            "backup_dir": self.backup_dir,
            "purpose": self.purpose,
            "pid": os.getpid(),
            "status": "prepared",
            "phase": "snapshot",
            "steps": [],
            "changes": [],
            "entries": self.entries,
            "rollback": None,
            "recovery_command": recovery_command(self.runner, self.backup_dir),
            "backup_verified": True,
        }
        self._write_manifest()
        if self._marker_payload is not None:
            self._marker_payload.update({
                "manifest_path": self.manifest_path,
                "status": "prepared",
            })
            update_active_marker(self.runner, self._marker_payload)
        self._prepared = True
        return self.data

    def begin(self) -> None:
        if not self._prepared:
            raise common.OpsError("internal: transaction has not been prepared")
        self.data["status"] = "in_progress"
        self.data["phase"] = "apply"
        self._write_manifest()
        if self._marker_payload is not None:
            self._marker_payload["status"] = "in_progress"
            update_active_marker(self.runner, self._marker_payload)

    def commit(self) -> None:
        _detach_hardlink_backups(self.backup_dir, self.entries)
        self.data["status"] = "committed"
        self.data["phase"] = "done"
        self.data["completed_utc"] = common.utc_now_iso()
        self._write_manifest()
        try:
            clear_active_marker(self.runner, backup_dir=self.backup_dir)
        except OSError as exc:
            # The committed manifest is durable; a marker cleanup failure must
            # not roll back a completed transaction.  The stale marker is
            # safely recognised/cleared by the next setup recovery.
            self.cleanup_report = {
                "commit_marker_cleanup_warning": str(exc),
                "backup_dir": self.backup_dir,
            }

    def abort_before_change(self) -> dict[str, Any]:
        """Clean up only transaction-created paths after a pre-live failure.

        Preexisting parents (including an explicitly supplied empty backup
        directory) keep their modes and are never deleted; prior evidence is
        never touched.  If cleanup fails, the active marker and remaining
        evidence are preserved for interrupted-setup recovery and no exception
        masks the original failure.
        """
        report: dict[str, Any] = {
            "skipped": False,
            "removed": [],
            "errors": [],
            "marker_cleared": False,
        }
        if any(e.get("dirty") for e in self.entries):
            report["skipped"] = True
            self.cleanup_report = report
            return report
        marker = read_active_marker(self.runner)
        # Detach hardlink backup snapshots first so a cleanup failure cannot
        # leave extra links (nlink/metadata drift) on live originals while
        # still preserving independent backup evidence.
        try:
            _detach_hardlink_backups(self.backup_dir, self.entries)
        except OSError as exc:
            report["errors"].append(f"backup hardlink detach failed: {exc}")
        backup_cleanup_error: BaseException | None = None
        created_abs = {os.path.abspath(d) for d in self._created_dirs}
        backup_owned = os.path.abspath(self.backup_dir) in created_abs
        try:
            if self._backup_dir_preexisting:
                # The directory existed empty before this transaction: remove
                # only entries this transaction creates, keep the directory
                # itself and its mode untouched.  Unknown files are preserved.
                for name in (
                    "files",
                    "displaced",
                    "staging",
                    "rolled-back",
                    "manifest.json",
                    "manifest.tsv",
                ):
                    target = os.path.join(self.backup_dir, name)
                    if os.path.lexists(target):
                        _remove_any(target)
                        report["removed"].append(target)
            elif backup_owned and os.path.lexists(self.backup_dir):
                if os.path.islink(self.backup_dir) or not os.path.isdir(self.backup_dir):
                    raise OSError(
                        errno.ENOTDIR,
                        f"transaction backup path is not a directory: {self.backup_dir}",
                        self.backup_dir,
                    )
                shutil.rmtree(self.backup_dir)
                report["removed"].append(self.backup_dir)
            elif not backup_owned and os.path.lexists(self.backup_dir):
                raise OSError(
                    errno.EEXIST,
                    f"backup path was not created by this transaction; preserved: {self.backup_dir}",
                    self.backup_dir,
                )
        except BaseException as exc:
            backup_cleanup_error = exc
            report["errors"].append(f"backup cleanup failed: {exc}")
        _prune_created_dirs(self._created_dirs)
        if backup_cleanup_error is None:
            try:
                clear_active_marker(self.runner, backup_dir=self.backup_dir)
                report["marker_cleared"] = True
            except BaseException as exc:
                report["errors"].append(f"active marker cleanup failed: {exc}")
        else:
            report["marker_preserved"] = marker is not None
        self.cleanup_report = report
        return report

    def _write_manifest(self) -> None:
        self.data["entries"] = self.entries
        self.data["recovery_command"] = recovery_command(self.runner, self.backup_dir)
        data = dict(self.data)
        data.pop("_path", None)
        _atomic_write_json(self.manifest_path, data)
        # human-readable index
        tsv = os.path.join(self.backup_dir, "manifest.tsv")
        fd, tmp = tempfile.mkstemp(prefix=".manifest.", dir=self.backup_dir)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                fh.write("id\tkind\trestore\tdirty\tpath\tbackup\tsha256\tinode\tmode\tlink_target\n")
                for e in self.entries:
                    fh.write("\t".join([
                        str(e["id"]),
                        str(e["kind"]),
                        str(e["restore"]),
                        "1" if e.get("dirty") else "0",
                        str(e["system_path"]),
                        str(e.get("backup_rel") or ""),
                        str(e.get("sha256") or e.get("tree_digest") or ""),
                        str(e.get("inode") if e.get("inode") is not None else ""),
                        oct(e["mode"]) if e.get("mode") is not None else "",
                        str(e.get("symlink_target") or ""),
                    ]) + "\n")
                fh.flush()
                _fsync_fd(fh.fileno(), tsv, kind="manifest-tsv")
            os.chmod(tmp, 0o600)
            os.replace(tmp, tsv)
            _fsync_dir(self.backup_dir)
        finally:
            if os.path.exists(tmp):
                os.unlink(tmp)

    def mark_step(self, step: str, status: str = "done", **extra: Any) -> None:
        rec = {"step": step, "status": status, "utc": common.utc_now_iso()}
        rec.update(extra)
        self.data.setdefault("steps", []).append(rec)
        self.data["phase"] = step
        self._write_manifest()
        if self._marker_payload is not None:
            self._marker_payload["phase"] = step
            update_active_marker(self.runner, self._marker_payload)

    def record_change(self, step: str, live_path: str, action: str, **extra: Any) -> None:
        rec = {
            "step": step,
            "path": _strip_root(self.runner, live_path),
            "live_path": live_path,
            "action": action,
            "utc": common.utc_now_iso(),
        }
        rec.update(extra)
        self.data.setdefault("changes", []).append(rec)
        self._write_manifest()

    def _capture(self, desc: dict[str, Any]) -> dict[str, Any]:
        live = desc["live_path"]
        self._counter += 1
        eid = f"{self._counter:03d}"
        name = os.path.basename(live.rstrip("/")) or "path"
        entry: dict[str, Any] = {
            "id": eid,
            "label": desc.get("label") or name,
            "system_path": desc["system_path"],
            "live_path": live,
            "kind": "missing",
            "restore": desc["restore"],
            "preserve": bool(desc.get("preserve", False)),
            "mode": None,
            "uid": None,
            "gid": None,
            "inode": None,
            "nlink": None,
            "size": None,
            "mtime_ns": None,
            "symlink_target": None,
            "link_target": None,
            "sha256": None,
            "tree_digest": None,
            "backup_rel": None,
            "backup_path": None,
            "backup_verified": True,
            "existed": False,
            "dirty": False,
            "displaced_rel": None,
            "displaced_inode": None,
        }
        if os.path.lexists(live):
            entry["existed"] = True
            st = os.lstat(live)
            entry["mode"] = stat.S_IMODE(st.st_mode)
            entry["uid"] = st.st_uid
            entry["gid"] = st.st_gid
            entry["inode"] = st.st_ino
            entry["nlink"] = st.st_nlink
            entry["mtime_ns"] = st.st_mtime_ns
            if stat.S_ISLNK(st.st_mode):
                entry["kind"] = "symlink"
                entry["symlink_target"] = os.readlink(live)
                entry["link_target"] = entry["symlink_target"]
            elif stat.S_ISDIR(st.st_mode):
                entry["kind"] = "dir"
                digest = _tree_digest(live)
                rel = f"files/{eid}-{_safe_name(name)}"
                backup_abs = os.path.join(self.backup_dir, rel)
                copied = _copy_tree_verified(live, backup_abs)
                if copied != digest:
                    raise common.OpsError(
                        f"backup verification failed for directory {live}: "
                        f"{copied} != {digest}"
                    )
                entry["tree_digest"] = digest
                entry["backup_rel"] = rel
                entry["backup_path"] = backup_abs
            elif stat.S_ISREG(st.st_mode):
                entry["kind"] = "file"
                entry["size"] = st.st_size
                digest = _sha256_file(live)
                rel = f"files/{eid}-{_safe_name(name)}"
                backup_abs = os.path.join(self.backup_dir, rel)
                os.makedirs(os.path.dirname(backup_abs), exist_ok=True)
                copied = None
                if desc.get("hardlink_backup"):
                    # For artifacts replaced atomically (configs, startup JSON)
                    # a hardlink snapshot keeps the original inode reachable
                    # for exact rollback while the live path is replaced.
                    # Only unsupported hardlink creation falls back; fsync
                    # failures must fail closed.
                    try:
                        os.link(live, backup_abs)
                    except OSError:
                        if os.path.lexists(backup_abs):
                            os.unlink(backup_abs)
                    else:
                        _fsync_file(backup_abs)
                        copied = _sha256_file(backup_abs)
                        entry["backup_hardlinked"] = True
                if copied is None:
                    copied = _copy_file_verified(live, backup_abs)
                if copied != digest:
                    raise common.OpsError(
                        f"backup verification failed for file {live}: {copied} != {digest}"
                    )
                entry["sha256"] = digest
                entry["backup_rel"] = rel
                entry["backup_path"] = backup_abs
            else:
                raise common.OpsError(f"unsupported artifact type for backup: {live}")
        self.entries.append(entry)
        self._by_live[live] = entry
        return entry

    # -- dirty tracking ----------------------------------------------------
    def _entry(self, live_path: str) -> dict[str, Any]:
        live = os.path.abspath(live_path)
        entry = self._by_live.get(live)
        if entry is None:
            raise common.OpsError(f"internal error: path was not snapshotted: {live}")
        return entry

    def mark_dirty(self, live_paths: Iterable[str]) -> None:
        changed = False
        for path in live_paths:
            entry = self._entry(path)
            if not entry.get("dirty"):
                entry["dirty"] = True
                changed = True
        if changed:
            self._write_manifest()

    def _ensure_parent(self, live_path: str) -> None:
        parent = os.path.dirname(os.path.abspath(live_path))
        missing: list[str] = []
        cur = parent
        while cur and not os.path.lexists(cur):
            missing.append(cur)
            root = os.path.abspath(self.runner.root) if self.runner.root else "/"
            if cur == root or cur == "/":
                break
            nxt = os.path.dirname(cur)
            if nxt == cur:
                break
            cur = nxt
        for path in reversed(missing):
            if path in self._by_live:
                entry = self._by_live[path]
                if not entry.get("dirty"):
                    entry["dirty"] = True
                    self._write_manifest()
            os.mkdir(path, 0o755)

    def ensure_dir(self, live_path: str) -> None:
        live = os.path.abspath(live_path)
        entry = self._by_live.get(live)
        if entry is not None and entry["kind"] == "missing" and not entry.get("dirty"):
            entry["dirty"] = True
            self._write_manifest()
        self._ensure_parent(live)
        if not os.path.isdir(live) or os.path.islink(live):
            os.makedirs(live, exist_ok=True)
        if entry is not None and entry["kind"] != "missing":
            return

    def _displaced_abs(self, entry: dict[str, Any]) -> str:
        name = os.path.basename(entry["live_path"].rstrip("/")) or "path"
        return os.path.join(self.displaced_dir, f"{entry['id']}-{_safe_name(name)}")

    def _move_displaced(self, tmp_path: str, entry: dict[str, Any], old_ino: int | None) -> None:
        dst = self._displaced_abs(entry)
        if os.path.lexists(dst):
            _remove_any(dst)
        os.makedirs(self.displaced_dir, exist_ok=True)
        preserved_ino: int | None = None
        try:
            os.rename(tmp_path, dst)
            preserved_ino = os.lstat(dst).st_ino
        except OSError:
            # Cross-device backup directory: keep a copy; the verified files/
            # snapshot remains the canonical backup.
            if os.path.isdir(tmp_path) and not os.path.islink(tmp_path):
                shutil.copytree(tmp_path, dst, symlinks=True)
            else:
                shutil.copy2(tmp_path, dst)
            _remove_any(tmp_path)
            preserved_ino = os.lstat(dst).st_ino
        rel = os.path.relpath(dst, self.backup_dir)
        entry["displaced_rel"] = rel
        entry["displaced_inode"] = preserved_ino
        entry["displaced_matches_original_inode"] = (
            old_ino is not None and preserved_ino == old_ino
        )
        entry["pending_tmp"] = None
        self._write_manifest()

    def _swap_in(self, tmp_path: str, live_path: str, entry: dict[str, Any]) -> bool:
        """Install ``tmp_path`` at ``live_path``; returns whether a previous path existed."""
        existed = os.path.lexists(live_path)
        if not existed:
            os.rename(tmp_path, live_path)
            self._fsync_parent(live_path)
            return False
        old_l = os.lstat(live_path)
        old_ino = old_l.st_ino
        old_is_dir = stat.S_ISDIR(old_l.st_mode)
        new_is_dir = os.path.isdir(tmp_path) and not os.path.islink(tmp_path)
        if old_is_dir == new_is_dir and not stat.S_ISLNK(old_l.st_mode):
            # Record the sibling staging path before the atomic swap so an
            # abrupt interruption can recover the displaced original inode.
            entry["pending_tmp"] = tmp_path
            self._write_manifest()
            common.renamex_swap(tmp_path, live_path)
            self._move_displaced(tmp_path, entry, old_ino)
            return True
        # Type change (rare): keep the old inode in the backup before replacing.
        displaced = self._displaced_abs(entry)
        if os.path.lexists(displaced):
            _remove_any(displaced)
        os.rename(live_path, displaced)
        entry["displaced_rel"] = os.path.relpath(displaced, self.backup_dir)
        entry["displaced_inode"] = os.lstat(displaced).st_ino
        entry["displaced_matches_original_inode"] = (os.lstat(displaced).st_ino == old_ino)
        self._write_manifest()
        os.rename(tmp_path, live_path)
        self._fsync_parent(live_path)
        return True

    def _fsync_parent(self, live_path: str) -> None:
        _fsync_dir(os.path.dirname(os.path.abspath(live_path)))

    def install_tree(self, live_path: str, src_dir: str, *, step: str) -> dict[str, Any]:
        live = os.path.abspath(live_path)
        entry = self._entry(live)
        if not os.path.isdir(src_dir):
            raise common.OpsError(f"staged directory missing: {src_dir}")
        src_digest = _tree_digest(src_dir)
        if (
            os.path.isdir(live)
            and not os.path.islink(live)
            and _tree_digest(live) == src_digest
        ):
            entry["skipped_no_change"] = True
            return entry
        self.mark_dirty([live])
        self._ensure_parent(live)
        parent = os.path.dirname(live)
        tmp = os.path.join(
            parent, f".nullarc-tx-{os.getpid()}-{entry['id']}-{os.path.basename(live)}"
        )
        if os.path.lexists(tmp):
            _remove_any(tmp)
        try:
            shutil.copytree(src_dir, tmp, symlinks=True)
            _fsync_tree(tmp)
            self._swap_in(tmp, live, entry)
        except BaseException:
            if os.path.lexists(tmp):
                _remove_any(tmp)
            raise
        digest = _tree_digest(live)
        if digest != src_digest:
            raise common.OpsError(f"installed tree verification failed: {live}")
        entry["installed"] = True
        self.record_change(step, live, "atomic_tree_install", tree_digest=digest)
        return entry

    def install_file(
        self,
        live_path: str,
        *,
        src_file: str | None = None,
        data: bytes | None = None,
        mode: int = 0o644,
        step: str,
    ) -> dict[str, Any]:
        live = os.path.abspath(live_path)
        entry = self._entry(live)
        if (src_file is None) == (data is None):
            raise common.OpsError("internal: install_file requires exactly one of src_file/data")
        if src_file is not None:
            want = _sha256_file(src_file)
            try:
                desired_mode = stat.S_IMODE(os.stat(src_file).st_mode)
            except OSError:
                desired_mode = mode
        else:
            want = hashlib.sha256(data or b"").hexdigest()
            desired_mode = mode
        if (
            os.path.isfile(live)
            and not os.path.islink(live)
            and _sha256_file(live) == want
            and stat.S_IMODE(os.lstat(live).st_mode) == desired_mode
        ):
            entry["skipped_no_change"] = True
            return entry
        self.mark_dirty([live])
        self._ensure_parent(live)
        parent = os.path.dirname(live)
        fd, tmp = tempfile.mkstemp(prefix=f".nullarc-tx-{entry['id']}-", dir=parent)
        try:
            with os.fdopen(fd, "wb") as fh:
                if data is None:
                    assert src_file is not None
                    with open(src_file, "rb") as src_fh:
                        shutil.copyfileobj(src_fh, fh)
                else:
                    fh.write(data)
                fh.flush()
                _fsync_fd(fh.fileno(), tmp, kind="staged-file")
            os.chmod(tmp, desired_mode)
            self._swap_in(tmp, live, entry)
        except BaseException:
            if os.path.lexists(tmp):
                _remove_any(tmp)
            raise
        got = _sha256_file(live)
        if got != want:
            raise common.OpsError(f"installed file verification failed: {live}")
        entry["installed"] = True
        self.record_change(step, live, "atomic_file_install", sha256=got)
        return entry

    def write_inplace(self, live_path: str, data: bytes, *, step: str) -> dict[str, Any]:
        live = os.path.abspath(live_path)
        entry = self._entry(live)
        self.mark_dirty([live])
        self._ensure_parent(live)
        existed = os.path.exists(live) and not os.path.islink(live)
        ino_before = os.lstat(live).st_ino if existed else None
        if existed:
            fd = os.open(live, os.O_WRONLY | os.O_TRUNC)
        else:
            fd = os.open(live, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
        try:
            os.write(fd, data)
            _fsync_fd(fd, live, kind="in-place-file")
        finally:
            os.close(fd)
        st_after = os.lstat(live)
        if existed and st_after.st_ino != ino_before:
            raise common.OpsError(
                f"in-place write changed inode for {live} ({ino_before} -> {st_after.st_ino})"
            )
        self.record_change(
            step, live, "inplace_write",
            inode_preserved=bool(existed and st_after.st_ino == ino_before),
        )
        return entry

    def ensure_symlink(self, live_path: str, target: str, *, step: str) -> bool:
        live = os.path.abspath(live_path)
        entry = self._entry(live)
        if os.path.islink(live) and os.readlink(live) == target:
            return False
        self.mark_dirty([live])
        self._ensure_parent(live)
        if os.path.lexists(live) and not os.path.islink(live):
            displaced = self._displaced_abs(entry)
            if os.path.lexists(displaced):
                _remove_any(displaced)
            os.makedirs(self.displaced_dir, exist_ok=True)
            old_ino = os.lstat(live).st_ino
            os.rename(live, displaced)
            entry["displaced_rel"] = os.path.relpath(displaced, self.backup_dir)
            entry["displaced_inode"] = os.lstat(displaced).st_ino
            entry["displaced_matches_original_inode"] = entry["displaced_inode"] == old_ino
            self._write_manifest()
        parent = os.path.dirname(live)
        tmp = os.path.join(parent, f".nullarc-tx-link-{os.getpid()}-{entry['id']}")
        if os.path.lexists(tmp):
            os.unlink(tmp)
        os.symlink(target, tmp)
        os.replace(tmp, live)
        self._fsync_parent(live)
        if os.readlink(live) != target:
            raise common.OpsError(f"symlink verification failed: {live}")
        self.record_change(step, live, "symlink_replace", target=target)
        return True

    # -- rollback ----------------------------------------------------------
    def rollback(self, reason: str = "") -> dict[str, Any]:
        report = restore_manifest(
            self.runner,
            self.backup_dir,
            self.data,
            reason=reason,
            dry_run=False,
            write_manifest=True,
        )
        return report


def _detach_hardlink_backups(backup_dir: str, entries: Sequence[dict[str, Any]]) -> None:
    """Replace hardlink backup snapshots with independent copies after commit/rollback.

    Keeping the backup entry hardlinked to a live file would alter its ``nlink``
    metadata and let a future in-place write corrupt the backup.
    """
    for entry in entries:
        if not entry.get("backup_hardlinked"):
            continue
        rel = entry.get("backup_rel")
        if not rel:
            continue
        backup_abs = os.path.join(backup_dir, rel)
        if not os.path.isfile(backup_abs) or os.path.islink(backup_abs):
            continue
        live = entry.get("live_path")
        # If the live path was atomically replaced, the hardlink snapshot is
        # already an independent original inode; keep it so a later explicit
        # rollback can restore the exact inode.  Only detach when the backup
        # path still shares the live inode (which would change nlink / risk
        # backup corruption on an in-place write).
        try:
            if live and os.path.exists(live) and os.lstat(live).st_ino == os.lstat(backup_abs).st_ino:
                pass
            else:
                continue
        except OSError:
            continue
        parent = os.path.dirname(backup_abs)
        fd, tmp = tempfile.mkstemp(prefix=".detach-", dir=parent)
        os.close(fd)
        try:
            shutil.copy2(backup_abs, tmp)
            _fsync_file(tmp)
            os.replace(tmp, backup_abs)
        finally:
            if os.path.exists(tmp):
                os.unlink(tmp)
        entry["backup_hardlinked"] = False
        entry["backup_detached"] = True
        _fsync_dir(parent)


# --------------------------------------------------------------------------- #
# Restore / rollback
# --------------------------------------------------------------------------- #

def _state_matches_entry(runner: common.CommandRunner, entry: dict[str, Any]) -> bool:
    live = entry["live_path"]
    kind = entry["kind"]
    if kind == "missing":
        return not os.path.lexists(live)
    if not os.path.lexists(live):
        return False
    try:
        st = os.lstat(live)
    except OSError:
        return False
    if kind == "symlink":
        return stat.S_ISLNK(st.st_mode) and os.readlink(live) == entry.get("symlink_target")
    if entry.get("mode") is not None and not stat.S_ISLNK(st.st_mode):
        if stat.S_IMODE(st.st_mode) != int(entry["mode"]):
            return False
    if kind == "file":
        if not stat.S_ISREG(st.st_mode):
            return False
        return _sha256_file(live) == entry.get("sha256")
    if kind == "dir":
        if not stat.S_ISDIR(st.st_mode):
            return False
        return _tree_digest(live) == entry.get("tree_digest")
    return False


def _backup_source_for_entry(
    backup_dir: str, entry: dict[str, Any]
) -> tuple[str | None, bool]:
    """Return ``(path, is_displaced_original)`` for an existing original kind."""
    kind = entry["kind"]
    displaced_abs: str | None = None
    if entry.get("displaced_rel"):
        cand = os.path.join(backup_dir, entry["displaced_rel"])
        if os.path.lexists(cand):
            displaced_abs = cand
    backup_abs: str | None = None
    if entry.get("backup_rel"):
        cand = os.path.join(backup_dir, entry["backup_rel"])
        if os.path.lexists(cand):
            backup_abs = cand

    def valid(path: str) -> bool:
        if kind == "file":
            return os.path.isfile(path) and not os.path.islink(path) and _sha256_file(path) == entry.get("sha256")
        if kind == "dir":
            return os.path.isdir(path) and not os.path.islink(path) and _tree_digest(path) == entry.get("tree_digest")
        return False

    if displaced_abs is not None and valid(displaced_abs):
        # Prefer the displaced original when it still carries the original inode
        # (or at least matches the recorded contents).
        return displaced_abs, True
    pending_tmp = entry.get("pending_tmp")
    if pending_tmp and os.path.lexists(pending_tmp) and valid(pending_tmp):
        return pending_tmp, True
    if backup_abs is not None and valid(backup_abs):
        return backup_abs, False
    return None, False


def _apply_metadata(path: str, entry: dict[str, Any]) -> None:
    if entry.get("mode") is not None and not os.path.islink(path):
        try:
            os.chmod(path, int(entry["mode"]))
        except OSError:
            pass
    uid = entry.get("uid")
    gid = entry.get("gid")
    if uid is not None and gid is not None and not os.path.islink(path):
        try:
            st = os.lstat(path)
            if st.st_uid != uid or st.st_gid != gid:
                if os.geteuid() == 0 or uid == os.geteuid():
                    os.chown(path, uid, gid)
        except OSError:
            pass
    mtime_ns = entry.get("mtime_ns")
    if mtime_ns is not None and not os.path.islink(path):
        try:
            os.utime(path, ns=(int(mtime_ns), int(mtime_ns)))
        except OSError:
            pass


def _move_aside_rolled_back(backup_dir: str, entry: dict[str, Any], path: str) -> None:
    rb_dir = os.path.join(backup_dir, "rolled-back")
    os.makedirs(rb_dir, exist_ok=True)
    name = os.path.basename(entry["live_path"].rstrip("/")) or "path"
    dst = os.path.join(rb_dir, f"{entry['id']}-{_safe_name(name)}")
    n = 1
    while os.path.lexists(dst):
        dst = os.path.join(rb_dir, f"{entry['id']}-{_safe_name(name)}-{n}")
        n += 1
    try:
        os.rename(path, dst)
    except OSError:
        try:
            if os.path.isdir(path) and not os.path.islink(path):
                shutil.copytree(path, dst, symlinks=True)
            else:
                shutil.copy2(path, dst)
            _remove_any(path)
        except OSError:
            pass


def _restore_entry(
    runner: common.CommandRunner,
    backup_dir: str,
    entry: dict[str, Any],
    *,
    dry_run: bool = False,
) -> dict[str, Any]:
    live = entry["live_path"]
    kind = entry["kind"]
    rec: dict[str, Any] = {
        "id": entry["id"],
        "path": entry["system_path"],
        "live_path": live,
        "kind": kind,
        "restore": entry.get("restore"),
        "status": "pending",
        "inode_restored": None,
    }
    if _state_matches_entry(runner, entry):
        pending_tmp = entry.get("pending_tmp")
        if pending_tmp and os.path.lexists(pending_tmp):
            try:
                _remove_any(pending_tmp)
            except OSError:
                pass
        rec["status"] = "already_restored"
        if entry.get("inode") is not None and os.path.lexists(live):
            try:
                rec["inode_restored"] = os.lstat(live).st_ino == int(entry["inode"])
            except OSError:
                rec["inode_restored"] = None
        return rec

    if dry_run:
        if kind in ("file", "dir"):
            source, _is_displaced = _backup_source_for_entry(backup_dir, entry)
            if source is None:
                raise RollbackError(
                    f"verified backup artifact missing or corrupt for {live} (entry {entry['id']})"
                )
            rec["backup_checked"] = True
        rec["status"] = "would_restore"
        return rec

    if kind == "missing":
        _remove_any(live)
        if os.path.lexists(live):
            raise RollbackError(f"failed to remove originally absent path: {live}")
        rec["status"] = "restored"
        return rec

    if kind == "symlink":
        target = entry.get("symlink_target") or ""
        if os.path.lexists(live) and not os.path.islink(live):
            _remove_any(live)
        elif os.path.islink(live):
            os.unlink(live)
        os.makedirs(os.path.dirname(live), exist_ok=True)
        os.symlink(target, live)
        if not os.path.islink(live) or os.readlink(live) != target:
            raise RollbackError(f"failed to restore symlink: {live} -> {target}")
        _fsync_dir(os.path.dirname(live))
        rec["status"] = "restored"
        return rec

    source, is_displaced = _backup_source_for_entry(backup_dir, entry)
    if source is None:
        raise RollbackError(
            f"verified backup artifact missing or corrupt for {live} (entry {entry['id']})"
        )

    if kind == "file" and entry.get("restore") == "inplace":
        live_st = os.lstat(live) if os.path.lexists(live) and not os.path.islink(live) else None
        if live_st is not None and (
            entry.get("inode") is None or live_st.st_ino == int(entry["inode"])
        ):
            with open(source, "rb") as fh:
                payload = fh.read()
            fd = os.open(live, os.O_WRONLY | os.O_TRUNC)
            try:
                os.write(fd, payload)
                _fsync_fd(fd, live, kind="restored-in-place-file")
            finally:
                os.close(fd)
            _apply_metadata(live, entry)
            after_st = os.lstat(live)
            if _sha256_file(live) != entry.get("sha256"):
                raise RollbackError(f"in-place restore content mismatch: {live}")
            rec["status"] = "restored"
            rec["inode_restored"] = (
                entry.get("inode") is not None and after_st.st_ino == int(entry["inode"])
            )
            return rec
        # Fall through to atomic replacement if the original inode was lost.

    if kind == "file":
        backup_abs = os.path.join(backup_dir, entry.get("backup_rel") or "")
        hardlink_backup = bool(entry.get("backup_hardlinked")) and os.path.abspath(source) == os.path.abspath(backup_abs)
        if os.path.lexists(live) and os.path.isdir(live) and not os.path.islink(live):
            _remove_any(live)
        if hardlink_backup and _same_device(source, os.path.dirname(live)):
            # Re-materialise the original inode at the live path using a fresh
            # hardlink, then detach the backup directory entry with an
            # independent copy so backup evidence stays durable.
            if os.path.lexists(live):
                parent = os.path.dirname(live)
                tmp = os.path.join(parent, f".nullarc-restore-link-{os.getpid()}-{entry['id']}")
                if os.path.lexists(tmp):
                    os.unlink(tmp)
                os.link(source, tmp)
                common.renamex_swap(tmp, live)
                _move_aside_rolled_back(backup_dir, entry, tmp)
            else:
                os.makedirs(os.path.dirname(live), exist_ok=True)
                os.link(source, live)
                _fsync_dir(os.path.dirname(live))
            # Detach the backup path from the restored live inode.
            detach = os.path.join(backup_dir, "files", f".detach-{entry['id']}")
            if os.path.lexists(detach):
                os.unlink(detach)
            shutil.copy2(live, detach)
            _fsync_file(detach)
            os.replace(detach, source)
            entry["backup_hardlinked"] = False
            _apply_metadata(live, entry)
        elif os.path.lexists(live):
            if is_displaced and _same_device(source, os.path.dirname(live)):
                common.renamex_swap(source, live)
                _move_aside_rolled_back(backup_dir, entry, source)
            else:
                # Copy to a sibling staging path (same volume as live) and swap.
                parent = os.path.dirname(live)
                os.makedirs(parent, exist_ok=True)
                fd, tmp = tempfile.mkstemp(prefix=f".nullarc-restore-{entry['id']}-", dir=parent)
                os.close(fd)
                try:
                    shutil.copy2(source, tmp)
                    _fsync_file(tmp)
                    common.renamex_swap(tmp, live)
                except BaseException:
                    if os.path.lexists(tmp):
                        os.unlink(tmp)
                    raise
                _move_aside_rolled_back(backup_dir, entry, tmp)
            _apply_metadata(live, entry)
        else:
            os.makedirs(os.path.dirname(live), exist_ok=True)
            if is_displaced and _same_device(source, os.path.dirname(live)):
                os.rename(source, live)
                _apply_metadata(live, entry)
            else:
                parent = os.path.dirname(live)
                fd, tmp = tempfile.mkstemp(prefix=f".nullarc-restore-{entry['id']}-", dir=parent)
                os.close(fd)
                os.unlink(tmp)
                shutil.copy2(source, tmp)
                _fsync_file(tmp)
                os.rename(tmp, live)
                _apply_metadata(live, entry)
            _fsync_dir(os.path.dirname(live))
        if _sha256_file(live) != entry.get("sha256"):
            raise RollbackError(f"restored file verification failed: {live}")
        rec["status"] = "restored"
        rec["inode_restored"] = (
            entry.get("inode") is not None and os.lstat(live).st_ino == int(entry["inode"])
        )
        return rec

    if kind == "dir":
        # Remove a non-directory at the live path (rare type change).
        if os.path.lexists(live) and (os.path.islink(live) or not os.path.isdir(live)):
            _remove_any(live)
        if os.path.isdir(live):
            if is_displaced and _same_device(source, os.path.dirname(live)):
                common.renamex_swap(source, live)
                _move_aside_rolled_back(backup_dir, entry, source)
            else:
                parent = os.path.dirname(live)
                os.makedirs(parent, exist_ok=True)
                tmp = os.path.join(
                    parent, f".nullarc-restore-{os.getpid()}-{entry['id']}-{os.path.basename(live)}"
                )
                if os.path.lexists(tmp):
                    _remove_any(tmp)
                shutil.copytree(source, tmp, symlinks=True)
                try:
                    common.renamex_swap(tmp, live)
                except BaseException:
                    if os.path.lexists(tmp):
                        _remove_any(tmp)
                    raise
                _move_aside_rolled_back(backup_dir, entry, tmp)
            _apply_metadata(live, entry)
        else:
            os.makedirs(os.path.dirname(live), exist_ok=True)
            if is_displaced and _same_device(source, os.path.dirname(live)):
                os.rename(source, live)
            else:
                parent = os.path.dirname(live)
                tmp = os.path.join(
                    parent, f".nullarc-restore-{os.getpid()}-{entry['id']}-{os.path.basename(live)}"
                )
                if os.path.lexists(tmp):
                    _remove_any(tmp)
                shutil.copytree(source, tmp, symlinks=True)
                os.rename(tmp, live)
            _apply_metadata(live, entry)
            _fsync_dir(os.path.dirname(live))
        if _tree_digest(live) != entry.get("tree_digest"):
            raise RollbackError(f"restored directory verification failed: {live}")
        rec["status"] = "restored"
        rec["inode_restored"] = (
            entry.get("inode") is not None and os.lstat(live).st_ino == int(entry["inode"])
        )
        return rec

    raise RollbackError(f"unsupported restore kind {kind!r} for {live}")


def _same_device(path_a: str, path_b: str) -> bool:
    try:
        return os.stat(path_a).st_dev == os.stat(path_b).st_dev
    except OSError:
        return False


def restore_manifest(
    runner: common.CommandRunner,
    backup_dir: str,
    manifest: dict[str, Any],
    *,
    reason: str = "",
    dry_run: bool = False,
    write_manifest: bool = True,
) -> dict[str, Any]:
    """Restore every dirty entry in ``manifest`` (reverse snapshot order) and verify."""
    backup_abs = os.path.abspath(backup_dir)
    entries = manifest.get("entries") or []
    dirty_entries = [e for e in entries if e.get("dirty")]
    # A rollback report is always written; dry runs never touch disk.
    report: dict[str, Any] = {
        "schema": SETUP_MANIFEST_SCHEMA,
        "backup_dir": backup_abs,
        "reason": reason,
        "started_utc": common.utc_now_iso(),
        "entries": [],
        "errors": [],
        "verified": False,
        "dry_run": dry_run,
    }
    for entry in reversed(dirty_entries):
        try:
            rec = _restore_entry(runner, backup_abs, entry, dry_run=dry_run)
            report["entries"].append(rec)
        except Exception as exc:  # keep restoring other entries, preserve evidence
            report["entries"].append({
                "id": entry.get("id"),
                "path": entry.get("system_path"),
                "live_path": entry.get("live_path"),
                "status": "failed",
                "error": str(exc),
            })
            report["errors"].append(f"entry {entry.get('id')} ({entry.get('system_path')}): {exc}")

    # Verify every dirty entry is back to its recorded original state.
    if not dry_run:
        for entry in dirty_entries:
            if _state_matches_entry(runner, entry):
                continue
            msg = f"post-rollback verification failed for {entry.get('live_path')}"
            if msg not in report["errors"]:
                report["errors"].append(msg)

    report["verified"] = len(report["errors"]) == 0
    report["completed_utc"] = common.utc_now_iso()
    report["recovery_command"] = recovery_command(runner, backup_abs)

    if dry_run:
        return report

    if report["verified"]:
        try:
            _detach_hardlink_backups(backup_abs, entries)
            manifest["status"] = "rolled_back"
            manifest["phase"] = "rolled_back"
            manifest["rollback"] = report
            manifest["rolled_back_utc"] = report["completed_utc"]
            if write_manifest:
                _atomic_write_json(os.path.join(backup_abs, "manifest.json"), manifest)
        except BaseException as exc:
            report["errors"].append(f"rollback finalization durability failed: {exc}")
            report["verified"] = False
        else:
            try:
                clear_active_marker(runner, backup_dir=backup_abs)
            except OSError as exc:
                # Restore itself is verified; leave any remaining marker for
                # the next interrupted-setup recovery instead of masking it.
                report.setdefault("warnings", []).append(
                    f"active marker cleanup failed: {exc}"
                )
                if write_manifest:
                    try:
                        _atomic_write_json(
                            os.path.join(backup_abs, "manifest.json"), manifest
                        )
                    except OSError:
                        pass
            return report

    manifest["status"] = "rollback_failed"
    manifest["phase"] = "rollback_failed"
    manifest["rollback"] = report
    manifest["rollback_failed_utc"] = report["completed_utc"]
    if write_manifest:
        try:
            _atomic_write_json(os.path.join(backup_abs, "manifest.json"), manifest)
            _atomic_write_json(os.path.join(backup_abs, "rollback-failed.json"), report)
        except OSError as exc:
            report["errors"].append(f"rollback failure evidence write failed: {exc}")
        # Make a failed explicit rollback visible to the next setup so it
        # cannot silently stack changes on top of unresolved evidence.
        try:
            marker = read_active_marker(runner)
            if marker is None:
                marker = try_acquire_active_marker(
                    runner, backup_dir=backup_abs, purpose=manifest.get("purpose", "setup")
                )
            if marker is not None and marker.get("backup_dir") in (None, backup_abs):
                marker = dict(marker)
                marker["manifest_path"] = os.path.join(backup_abs, "manifest.json")
                marker["status"] = "rollback_failed"
                update_active_marker(runner, marker)
        except OSError as exc:
            report["errors"].append(f"active marker update failed: {exc}")
    # Never delete the backup directory or active marker on failure: the
    # evidence and recovery path must survive for the operator.
    raise RollbackError(
        f"rollback incomplete for backup {backup_abs} ({len(report['errors'])} issue(s)); "
        f"evidence preserved at {backup_abs}; recovery: {report['recovery_command']}; "
        + "; ".join(report["errors"][:4]),
        report=report,
    )


def load_manifest(backup_dir: str) -> dict[str, Any]:
    backup_abs = os.path.abspath(backup_dir)
    manifest_path = os.path.join(backup_abs, "manifest.json")
    if not os.path.isfile(manifest_path):
        raise common.OpsError(f"setup transaction manifest not found: {manifest_path}")
    try:
        with open(manifest_path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError) as exc:
        raise common.OpsError(f"cannot read setup manifest {manifest_path}: {exc}") from exc
    if data.get("schema") != SETUP_MANIFEST_SCHEMA:
        raise common.OpsError(
            f"unsupported setup manifest schema {data.get('schema')!r} in {manifest_path}"
        )
    return data


def rollback_from_backup_dir(
    runner: common.CommandRunner,
    backup_dir: str,
    *,
    dry_run: bool = True,
    reason: str = "explicit rollback",
) -> dict[str, Any]:
    manifest = load_manifest(backup_dir)
    manifest_root = manifest.get("root") or "/"
    runner_root = runner.root or "/"
    if manifest_root != runner_root:
        raise common.OpsError(
            f"backup root mismatch: manifest root {manifest_root!r} != runner root {runner_root!r}"
        )
    report = restore_manifest(
        runner,
        os.path.abspath(backup_dir),
        manifest,
        reason=reason,
        dry_run=dry_run,
        write_manifest=True,
    )
    if dry_run and not report.get("verified"):
        raise RollbackError(
            f"rollback dry-run verification failed for {os.path.abspath(backup_dir)}: "
            + "; ".join(report.get("errors", [])),
            report=report,
        )
    report["backup_dir"] = os.path.abspath(backup_dir)
    report["manifest_path"] = os.path.join(os.path.abspath(backup_dir), "manifest.json")
    report["status"] = "rolled_back" if not dry_run else "would_rollback"
    report["command"] = "rollback"
    report["rollback_command"] = report.get("recovery_command") or recovery_command(
        runner, os.path.abspath(backup_dir)
    )
    return report


# --------------------------------------------------------------------------- #
# Interrupted setup handling
# --------------------------------------------------------------------------- #

def detect_interrupted_setup(runner: common.CommandRunner) -> dict[str, Any] | None:
    marker = read_active_marker(runner)
    if marker is None:
        return None
    if marker.get("corrupt"):
        return {
            "marker": marker,
            "marker_path": marker.get("_path"),
            "corrupt": True,
            "backup_dir": None,
            "manifest": None,
            "error": marker.get("error"),
        }
    backup_dir = marker.get("backup_dir")
    if not backup_dir:
        return {
            "marker": marker,
            "marker_path": marker.get("_path"),
            "corrupt": True,
            "backup_dir": None,
            "manifest": None,
            "error": "active marker lacks backup_dir",
        }
    manifest_path = os.path.join(backup_dir, "manifest.json")
    manifest: dict[str, Any] | None = None
    manifest_error: str | None = None
    if os.path.isfile(manifest_path):
        try:
            manifest = load_manifest(backup_dir)
        except common.OpsError as exc:
            manifest_error = str(exc)
    return {
        "marker": marker,
        "marker_path": marker.get("_path"),
        "backup_dir": backup_dir,
        "manifest_path": manifest_path,
        "manifest": manifest,
        "manifest_error": manifest_error,
    }


def _pid_is_alive(pid: Any) -> bool:
    try:
        int_pid = int(pid)
    except (TypeError, ValueError):
        return False
    if int_pid <= 0:
        return False
    try:
        os.kill(int_pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False


def recover_interrupted_setup(
    runner: common.CommandRunner,
    *,
    dry_run: bool = False,
) -> dict[str, Any] | None:
    """Detect an interrupted previous setup and recover it safely.

    Dry-run is strictly read-only and fails closed with a recovery command.
    Apply verifies the recorded backup first, performs the reverse rollback,
    and clears the marker only after verification.  If verification or
    rollback fails, all evidence and the marker are preserved.
    """
    info = detect_interrupted_setup(runner)
    if info is None:
        return None
    backup_dir = info.get("backup_dir")
    cmd = recovery_command(runner, backup_dir) if backup_dir else "manual inspection required"
    if info.get("corrupt"):
        raise common.OpsError(
            "interrupted setup state is unreadable "
            f"({info.get('error')}); evidence preserved at {info.get('marker_path')}; "
            f"recovery: {cmd}"
        )
    marker = info["marker"]
    pid = marker.get("pid")
    if not dry_run and pid and int(pid) != os.getpid() and _pid_is_alive(pid):
        raise common.OpsError(
            f"another setup appears to be running (pid {pid}, backup {backup_dir}); "
            "refusing to start a concurrent transaction"
        )
    def _clear_marker() -> None:
        try:
            clear_active_marker(runner, backup_dir=backup_dir)
        except OSError as exc:
            raise common.OpsError(
                f"failed to clear interrupted setup marker for {backup_dir}: {exc}; "
                f"evidence preserved at {backup_dir}; recovery: {cmd}"
            ) from exc

    manifest = info.get("manifest")
    if manifest is None:
        # The manifest is written before the first live change.  If it is
        # absent, nothing could have been mutated: only a stale marker exists.
        if manifest_exists(info.get("manifest_path")):
            raise common.OpsError(
                f"interrupted setup manifest is unreadable ({info.get('manifest_error')}); "
                f"evidence preserved at {backup_dir}; recovery: {cmd}"
            )
        if marker.get("status") in ("starting", "prepared"):
            if dry_run:
                raise common.OpsError(
                    "interrupted setup marker found with no completed backup manifest; "
                    f"dry-run made no changes. Re-run with --apply to clear stale state ({backup_dir})"
                )
            _clear_marker()
            return {
                "action": "cleared_stale_marker",
                "backup_dir": backup_dir,
                "recovered": True,
                "recovery_command": cmd,
            }
        raise common.OpsError(
            f"interrupted setup has no readable manifest; evidence preserved at {backup_dir}; "
            f"recovery: {cmd}"
        )
    status = manifest.get("status")
    if status in ("committed", "rolled_back"):
        if dry_run:
            return {
                "action": f"stale_{status}_marker",
                "backup_dir": backup_dir,
                "recovered": False,
                "dry_run": True,
                "recovery_command": cmd,
            }
        _clear_marker()
        return {
            "action": f"cleared_{status}_marker",
            "backup_dir": backup_dir,
            "recovered": True,
            "recovery_command": cmd,
        }
    if dry_run:
        raise common.OpsError(
            f"interrupted previous setup detected at {backup_dir} "
            f"(status={status!r}, phase={manifest.get('phase')!r}); "
            f"dry-run made no changes. Recover with: {cmd}"
        )
    try:
        report = rollback_from_backup_dir(
            runner,
            backup_dir,
            dry_run=False,
            reason=f"automatic recovery of interrupted setup (status={status!r})",
        )
    except RollbackError as exc:
        raise common.OpsError(
            f"failed to recover interrupted previous setup at {backup_dir}: {exc}; "
            f"evidence preserved at {backup_dir}; recovery: {cmd}"
        ) from exc
    if read_active_marker(runner) is not None:
        raise common.OpsError(
            f"interrupted previous setup at {backup_dir} was rolled back but the "
            f"active marker could not be cleared; evidence preserved at {backup_dir}; "
            f"recovery: {cmd}"
        )
    return {
        "action": "rolled_back_interrupted_setup",
        "backup_dir": backup_dir,
        "recovered": True,
        "status": "rolled_back",
        "rollback": report,
        "recovery_command": cmd,
    }


def manifest_exists(path: str | None) -> bool:
    return bool(path) and os.path.lexists(path)
