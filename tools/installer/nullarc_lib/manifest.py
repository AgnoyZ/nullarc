# SPDX-License-Identifier: MIT
"""Backup manifest, transaction rollback and generated ``rollback.sh``.

A transaction snapshots every path *before* it is mutated.  The snapshot is a
timestamped directory containing ``manifest.json``, ``manifest.tsv``, a
self-contained ``rollback.sh`` (validated with ``bash -n``) and a ``files/``
copy of every replaced file or directory.  If any later step fails, the same
restore routine runs automatically in reverse order.
"""

from __future__ import annotations

import json
import os
import shlex
import stat
import subprocess
import time
from dataclasses import asdict, dataclass, field
from typing import Iterable, Mapping

from . import model


class RollbackError(RuntimeError):
    pass


@dataclass
class Entry:
    component: str
    rel: str                  # unrooted live path
    kind: str                 # file | dir | symlink | hardlink | missing
    action: str = "replace"   # replace | remove
    inplace: bool = False     # restore bytes without replacing the inode
    mode: int = 0
    uid: int = -1
    gid: int = -1
    sha256: str = ""
    inode: int = 0
    link_target: str = ""     # symlink target, or canonical path for a hardlink
    backup_rel: str = ""      # relative path inside the backup directory
    referenced_by: str = ""   # for a hardlink entry: canonical rel path
    restore_inode: bool = True  # enforce the recorded inode after restore

    def path(self, root: str) -> str:
        return model.rooted(root, self.rel)


@dataclass
class Manifest:
    version: int = 1
    tool: str = "nullarc-installer"
    created: str = ""
    root: str = "/"
    components: list[str] = field(default_factory=list)
    preserved_auxkc: list[str] = field(default_factory=list)
    entries: list[Entry] = field(default_factory=list)

    def to_dict(self) -> dict:
        data = asdict(self)
        data["entries"] = [asdict(e) for e in self.entries]
        return data

    @classmethod
    def from_dict(cls, data: Mapping) -> "Manifest":
        entries = [Entry(**e) for e in data.get("entries", [])]
        return cls(
            version=int(data.get("version", 1)),
            tool=data.get("tool", "nullarc-installer"),
            created=data.get("created", ""),
            root=data.get("root", "/"),
            components=list(data.get("components", [])),
            preserved_auxkc=list(data.get("preserved_auxkc", [])),
            entries=entries,
        )


def new_backup_dir(backup_root: str, root: str) -> str:
    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    candidate = os.path.join(backup_root, stamp)
    n = 1
    while os.path.exists(candidate):
        candidate = os.path.join(backup_root, "%s-%d" % (stamp, n))
        n += 1
    return candidate


class Transaction:
    def __init__(self, backup_root: str, root: str, *, dry_run: bool = False,
                 verbose: bool = False, tool_path: str | None = None):
        self.root = root
        self.dry_run = dry_run
        self.verbose = verbose
        self.tool_path = tool_path
        self.created = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        self.backup_dir = new_backup_dir(backup_root, root)
        self.files_dir = os.path.join(self.backup_dir, "files")
        self.entries: list[Entry] = []
        self._by_path: dict[str, Entry] = {}
        self.components: list[str] = []
        self.preserved_auxkc: list[str] = []
        self._counter = 0
        if not dry_run:
            os.makedirs(self.files_dir, exist_ok=True)
            os.chmod(self.backup_dir, 0o700)

    # -- snapshots ---------------------------------------------------------
    def _allocate(self, name: str) -> str:
        self._counter += 1
        safe = name.replace("/", "_") or "entry"
        return "files/%03d-%s" % (self._counter, safe)

    def snapshot(self, component: str, rel: str, *, inplace: bool = False,
                 restore_inode: bool = True) -> Entry:
        """Record ``rel`` before it is touched.  Idempotent per path."""
        rel = os.path.normpath(rel)
        if rel in self._by_path:
            return self._by_path[rel]
        path = model.rooted(self.root, rel)
        kind = model.kind_of(path)
        entry = Entry(component=component, rel=rel, kind=kind, inplace=inplace,
                      restore_inode=restore_inode)
        if kind == "missing":
            entry.action = "remove"
        else:
            st = os.lstat(path)
            entry.mode = stat.S_IMODE(st.st_mode)
            entry.uid, entry.gid = st.st_uid, st.st_gid
            entry.inode = st.st_ino
            if kind == "symlink":
                entry.link_target = os.readlink(path)
            elif kind == "file":
                entry.sha256 = model.sha256_file(path)
                entry.backup_rel = self._allocate(os.path.basename(rel))
                if not self.dry_run:
                    model.copy_file(path, os.path.join(self.backup_dir, entry.backup_rel))
            elif kind == "dir":
                entry.sha256 = model.tree_digest(path)
                entry.backup_rel = self._allocate(os.path.basename(rel))
                if not self.dry_run:
                    model.copy_tree(path, os.path.join(self.backup_dir, entry.backup_rel))
        self.entries.append(entry)
        self._by_path[rel] = entry
        return entry

    def snapshot_hardlink_pair(self, component: str, canonical_rel: str, partner_rel: str) -> None:
        """Snapshot a canonical file (restored in place) and its hardlink partner.

        On the live system the "partner" is usually the same file reached
        through a symlinked directory (`/Library/GPUBundles/nvmtl` ->
        `.../PhxGPU/nvmtl`).  That is an alias, not a second inode: recording
        it as a hardlink would make the rollback unlink the canonical file
        itself.  Only a genuinely different realpath with the same inode is
        recorded as a hardlink.
        """
        canonical = self.snapshot(component, canonical_rel, inplace=True)
        if partner_rel in self._by_path:
            return
        partner_path = model.rooted(self.root, partner_rel)
        canonical_path = model.rooted(self.root, canonical_rel)
        if model.realpath_or_none(partner_path) == model.realpath_or_none(canonical_path):
            # Directory alias: one inode, one path to restore.  The partner
            # sees every in-place write without a manifest entry.
            return
        partner_kind = model.kind_of(partner_path)
        entry = Entry(component=component, rel=partner_rel, kind="hardlink",
                      referenced_by=canonical_rel, inplace=True)
        if partner_kind == "missing":
            entry.kind = "missing"
            entry.action = "remove"
        else:
            st = os.lstat(partner_path)
            entry.inode = st.st_ino
            entry.link_target = canonical_rel
            if canonical.kind != "file" or st.st_ino != canonical.inode:
                # Pre-existing broken hardlink: record it as an ordinary file so
                # a rollback restores the exact original bytes and inode state.
                entry.kind = "file"
                entry.inplace = False
                entry.sha256 = model.sha256_file(partner_path)
                entry.backup_rel = self._allocate(os.path.basename(partner_rel))
                if not self.dry_run:
                    model.copy_file(partner_path, os.path.join(self.backup_dir, entry.backup_rel))
        self.entries.append(entry)
        self._by_path[partner_rel] = entry

    def mark(self, components: Iterable[str], preserved_auxkc: Iterable[str] = ()) -> None:
        self.components = list(components)
        self.preserved_auxkc = list(preserved_auxkc)

    # -- metadata ----------------------------------------------------------
    def manifest(self) -> Manifest:
        return Manifest(created=self.created, root=self.root, components=self.components,
                        preserved_auxkc=self.preserved_auxkc, entries=self.entries)

    def write_metadata(self) -> None:
        if self.dry_run:
            return
        manifest = self.manifest()
        with open(os.path.join(self.backup_dir, "manifest.json"), "w", encoding="utf-8") as fh:
            json.dump(manifest.to_dict(), fh, indent=2, sort_keys=True)
            fh.write("\n")
        with open(os.path.join(self.backup_dir, "manifest.tsv"), "w", encoding="utf-8") as fh:
            fh.write("component\tkind\taction\tinplace\tpath\tbackup\tsha256\tinode\tmode\tlink_target\n")
            for e in self.entries:
                fh.write("\t".join([e.component, e.kind, e.action, "1" if e.inplace else "0",
                                    e.rel, e.backup_rel, e.sha256, str(e.inode), oct(e.mode),
                                    e.link_target]) + "\n")
        script = os.path.join(self.backup_dir, "rollback.sh")
        generate_rollback_script(manifest, script)
        validate_shell_script(script)

    # -- restore -----------------------------------------------------------
    def rollback(self, reason: str = "") -> None:
        if self.dry_run:
            return
        if reason:
            print("rollback: %s" % reason, flush=True)
        restore_manifest(self.manifest(), self.backup_dir, self.root, verbose=self.verbose)
        print("rollback: restored %d entries from %s" % (len(self.entries), self.backup_dir), flush=True)

    def cleanup(self) -> None:
        """Remove an empty/unused backup directory (e.g. nothing was changed)."""
        if self.dry_run:
            return
        try:
            if not self.entries:
                model.remove_path(self.backup_dir)
        except OSError:
            pass


# --------------------------------------------------------------------------- #
# Restore
# --------------------------------------------------------------------------- #

_VALID_KINDS = {"file", "dir", "symlink", "hardlink", "missing"}
_VALID_ACTIONS = {"replace", "remove"}


def _validate_live_path(value: object, what: str) -> None:
    if not isinstance(value, str) or not value.startswith("/"):
        raise RollbackError("manifest %s must be an absolute live path: %r" % (what, value))
    if "\x00" in value or os.path.normpath(value) != value or value == "/":
        raise RollbackError("manifest %s is not a normalised path: %r" % (what, value))
    if ".." in value.split("/"):
        raise RollbackError("manifest %s contains a traversal segment: %r" % (what, value))


def _validate_backup_rel(value: object, backup_dir: str | None, what: str) -> None:
    if not isinstance(value, str) or not value or os.path.isabs(value):
        raise RollbackError("manifest %s must be a relative backup path: %r" % (what, value))
    if "\x00" in value or os.path.normpath(value) != value:
        raise RollbackError("manifest %s is not a normalised path: %r" % (what, value))
    parts = value.split("/")
    if any(part in ("", ".", "..") for part in parts):
        raise RollbackError("manifest %s contains a traversal segment: %r" % (what, value))
    if backup_dir is None:
        return
    base = os.path.abspath(backup_dir)
    candidate = os.path.abspath(os.path.join(base, value))
    if not candidate.startswith(base.rstrip("/") + "/"):
        raise RollbackError("manifest %s escapes the backup directory: %r" % (what, value))
    # Reject a symlinked component anywhere between the backup root and the
    # recorded file/directory: copy/restore must only read the backup itself.
    cur = base
    for part in parts:
        cur = os.path.join(cur, part)
        if os.path.lexists(cur):
            try:
                st = os.lstat(cur)
            except OSError as exc:
                raise RollbackError("cannot stat manifest %s path %s: %s" % (
                    what, cur, exc)) from exc
            if stat.S_ISLNK(st.st_mode):
                raise RollbackError("manifest %s follows a symlink: %s" % (what, cur))


def validate_manifest_paths(manifest: Manifest, backup_dir: str | None = None) -> None:
    """Fail closed on traversal/unsafe manifest entries before any restore."""
    for entry in manifest.entries:
        if entry.kind not in _VALID_KINDS:
            raise RollbackError("manifest entry has invalid kind %r" % (entry.kind,))
        if entry.action not in _VALID_ACTIONS:
            raise RollbackError("manifest entry has invalid action %r" % (entry.action,))
        _validate_live_path(entry.rel, "entry path")
        if entry.referenced_by:
            _validate_live_path(entry.referenced_by, "hardlink reference")
        if entry.link_target and entry.kind == "hardlink":
            _validate_live_path(entry.link_target, "hardlink target")
        if entry.backup_rel:
            _validate_backup_rel(entry.backup_rel, backup_dir, "backup path")


def load_manifest(backup_dir: str) -> Manifest:
    path = os.path.join(backup_dir, "manifest.json")
    if os.path.islink(path) or not os.path.isfile(path):
        raise RollbackError("no manifest.json in %s" % backup_dir)
    with open(path, "r", encoding="utf-8") as fh:
        try:
            data = json.load(fh)
        except json.JSONDecodeError as exc:
            raise RollbackError("manifest.json is not valid JSON: %s" % exc) from exc
    if data.get("tool") != "nullarc-installer":
        raise RollbackError("manifest.json was not written by nullarc-installer")
    manifest = Manifest.from_dict(data)
    validate_manifest_paths(manifest, backup_dir)
    return manifest


def restore_manifest(manifest: Manifest, backup_dir: str, root: str, *, dry_run: bool = False,
                     verbose: bool = False) -> list[str]:
    """Restore entries in reverse order; returns verification failures."""
    validate_manifest_paths(manifest, backup_dir)
    failures: list[str] = []
    hardlinks: list[Entry] = []

    for entry in reversed(manifest.entries):
        if entry.kind == "hardlink":
            hardlinks.append(entry)
            continue
        path = model.rooted(root, entry.rel)
        if dry_run:
            print("[dry-run] restore %s (%s)" % (path, entry.kind))
            continue
        try:
            if entry.kind == "missing" or entry.action == "remove":
                model.remove_path(path)
            elif entry.kind == "symlink":
                model.remove_path(path)
                model.ensure_dir(os.path.dirname(path) or ".")
                os.symlink(entry.link_target, path)
            elif entry.kind == "file":
                backup = os.path.join(backup_dir, entry.backup_rel)
                if not os.path.isfile(backup):
                    raise RollbackError("backup file missing: %s" % backup)
                if entry.inplace and os.path.exists(path):
                    inode = model.write_in_place(path, open(backup, "rb").read(), entry.mode or None)
                    if entry.inode and inode != entry.inode:
                        raise RollbackError("in-place restore of %s changed its inode (%d -> %d)" %
                                            (path, entry.inode, inode))
                else:
                    model.copy_file(backup, path)
                    if entry.mode:
                        os.chmod(path, entry.mode)
                model.apply_owner(path, entry.uid, entry.gid)
            elif entry.kind == "dir":
                backup = os.path.join(backup_dir, entry.backup_rel)
                if not os.path.isdir(backup):
                    raise RollbackError("backup directory missing: %s" % backup)
                model.copy_tree(backup, path)
            if verbose:
                print("[rollback] %s" % path)
        except (OSError, RollbackError) as exc:
            failures.append("%s: %s" % (entry.rel, exc))

    # Hardlink partners after their canonical file has been restored.
    for entry in hardlinks:
        canonical_rel = entry.referenced_by or entry.link_target
        canonical = model.rooted(root, canonical_rel)
        path = model.rooted(root, entry.rel)
        if dry_run:
            print("[dry-run] relink %s -> %s" % (path, canonical))
            continue
        try:
            if not os.path.exists(canonical):
                model.remove_path(path)
                continue
            model.link_or_replace(canonical, path)
            model.apply_owner(path, entry.uid, entry.gid)
        except OSError as exc:
            failures.append("%s: %s" % (entry.rel, exc))

    if not dry_run:
        failures.extend(verify_manifest(manifest, root))

    # Hardlink inode invariant is checked explicitly.
    same = [e for e in manifest.entries if e.kind == "hardlink"]
    for entry in same:
        canonical = model.rooted(root, entry.referenced_by or entry.link_target)
        path = model.rooted(root, entry.rel)
        if os.path.exists(path) and os.path.exists(canonical):
            if os.stat(path).st_ino != os.stat(canonical).st_ino:
                failures.append("%s: hardlink partner lost its inode link" % entry.rel)

    if failures:
        raise RollbackError("rollback verification failed:\n  " + "\n  ".join(failures))
    return failures


def verify_manifest(manifest: Manifest, root: str) -> list[str]:
    validate_manifest_paths(manifest)
    failures: list[str] = []
    for entry in manifest.entries:
        path = model.rooted(root, entry.rel)
        try:
            if entry.kind == "missing":
                if os.path.lexists(path):
                    failures.append("%s: should not exist" % entry.rel)
                continue
            if entry.kind == "symlink":
                if os.readlink(path) != entry.link_target:
                    failures.append("%s: symlink target differs" % entry.rel)
                continue
            if not os.path.lexists(path):
                failures.append("%s: missing after restore" % entry.rel)
                continue
            if entry.kind == "file" and entry.sha256:
                if model.sha256_file(path) != entry.sha256:
                    failures.append("%s: sha256 differs" % entry.rel)
                if entry.inplace and entry.inode and os.stat(path).st_ino != entry.inode:
                    failures.append("%s: inode changed" % entry.rel)
            elif entry.kind == "dir" and entry.sha256:
                if model.tree_digest(path) != entry.sha256:
                    failures.append("%s: tree digest differs" % entry.rel)
        except OSError as exc:
            failures.append("%s: %s" % (entry.rel, exc))
    return failures


# --------------------------------------------------------------------------- #
# Generated one-click rollback.sh
# --------------------------------------------------------------------------- #

_SCRIPT_HEADER = r'''#!/bin/bash
# Generated by nullarc-installer. Restores every component recorded in
# manifest.json in reverse order, verifying SHA-256 and the nvrm610.conf
# hardlink inode. Run as root:  sudo bash rollback.sh
set -euo pipefail
B={backup_dir}
ROOT={root}
SHASUM="${{SHASUM_BIN:-shasum}}"
say() {{ printf '%s\n' "$*"; }}
fail() {{ say "rollback: $*" >&2; exit 1; }}
verify() {{
    local path=$1 want=$2
    [ -e "$path" ] || fail "missing after restore: $path"
    got=$("$SHASUM" -a 256 "$path" | awk '{{print $1}}')
    [ "$got" = "$want" ] || fail "sha256 mismatch: $path"
}}
same_inode() {{
    local a=$1 b=$2
    [ "$(stat -f %i "$a")" = "$(stat -f %i "$b")" ] || fail "hardlink broken: $a $b"
}}
say "rollback from $B"
'''


def _p(rel: str) -> str:
    return '"$ROOT"/' + shlex.quote(rel.lstrip("/"))


def _line_for(entry: Entry) -> str:
    p = _p(entry.rel)
    if entry.kind == "hardlink":
        canonical = _p(entry.referenced_by or entry.link_target)
        return "rm -f %s; ln %s %s 2>/dev/null || true; same_inode %s %s" % (
            p, canonical, p, canonical, p)
    if entry.kind == "missing" or entry.action == "remove":
        return "rm -rf %s" % p
    if entry.kind == "symlink":
        return "rm -rf %s; ln -s %s %s" % (p, shlex.quote(entry.link_target), p)
    backup = '"$B/"' + shlex.quote(entry.backup_rel)
    if entry.kind == "file":
        if entry.inplace:
            body = ("if [ -e %s ]; then cat %s > %s; else cp -p %s %s; fi"
                    % (p, backup, p, backup, p))
        else:
            body = "rm -f %s; cp -p %s %s" % (p, backup, p)
        if entry.sha256:
            body += "; verify %s %s" % (p, shlex.quote(entry.sha256))
        return body
    if entry.kind == "dir":
        body = "rm -rf %s; cp -Rp %s %s" % (p, backup, p)
        return body
    return ":"


def generate_rollback_script(manifest: Manifest, path: str) -> None:
    lines = [_SCRIPT_HEADER.format(backup_dir=shlex.quote(os.path.dirname(path)),
                                   root=shlex.quote(manifest.root))]
    order = list(reversed(manifest.entries))
    # Partners after canonical files.
    order = [e for e in order if e.kind != "hardlink"] + [e for e in order if e.kind == "hardlink"]
    for entry in order:
        lines.append(_line_for(entry))
    lines.append('say "rollback complete"')
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")
    os.chmod(path, 0o700)


def validate_shell_script(path: str) -> None:
    proc = subprocess.run(["bash", "-n", path], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RollbackError("generated rollback.sh is not valid bash: %s" %
                            (proc.stderr.strip() or proc.stdout.strip()))


def rollback_from_backup(backup_dir: str, root: str, *, dry_run: bool = False,
                         verbose: bool = False) -> None:
    manifest = load_manifest(backup_dir)
    restore_manifest(manifest, backup_dir, root, dry_run=dry_run, verbose=verbose)
    if not dry_run:
        print("rollback: %d entries verified" % len(manifest.entries))
