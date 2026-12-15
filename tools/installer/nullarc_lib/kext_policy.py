# SPDX-License-Identifier: MIT
"""Single-reboot ``KextPolicy`` CDHash synchronisation.

macOS keeps its kext approval policy and load history in a SQLite database at
``/var/db/SystemPolicyConfiguration/KextPolicy``.  When an upgrade replaces an
already-approved ad-hoc signed kext, the user-approved ``kext_policy`` row
stays ``allowed = 1`` but ``kext_load_history_v3.cdhash`` still carries the
previous build's CDHash.  Synchronising that history column lets the upgraded
kext load on the next boot without a separate approval prompt/reboot.

Security invariants:

* only an existing, explicitly approved row (``allowed = 1``, empty/absent
  ``team_id``) authorises a history update; this module never creates or
  changes an approval row;
* bundle IDs (``^[A-Za-z0-9.]+$``) and CDHashes (``^[0-9a-f]{40}$``) are
  validated before use and every SQL statement is parameterised -- no value is
  ever interpolated into SQL;
* the database is opened read/write only when it already exists, is a regular
  file owned by root (or the fake-root test UID), is not group/world writable
  and no path component is a symlink;
* a read-only database, a missing table or an unexpected schema is reported
  as a warning and never fails an otherwise successful install.
"""

from __future__ import annotations

import os
import plistlib
import re
import sqlite3
import stat
import urllib.parse
from typing import Any, Iterable

from . import model

_BUNDLE_ID_RE = re.compile(r"^[A-Za-z0-9.]+$")
_CDHASH_RE = re.compile(r"^[0-9a-f]{40}$")
_NULLARC_KEXTS = (model.PHXACCEL_KEXT, model.NMTRUST_KEXT, model.NMTRUST_LIST_KEXT)


def _trusted_owner(st: os.stat_result, root: str) -> bool:
    if st.st_uid == 0:
        return True
    # Offline tests run as an unprivileged UID inside a temporary fake root.
    return bool(root) and st.st_uid == os.geteuid()


def _path_is_safe(db_path: str, root: str) -> tuple[bool, str]:
    try:
        st = os.lstat(db_path)
    except FileNotFoundError:
        return False, "missing"
    except OSError as exc:
        return False, str(exc)
    if stat.S_ISLNK(st.st_mode):
        return False, "KextPolicy is a symlink"
    if not stat.S_ISREG(st.st_mode):
        return False, "KextPolicy is not a regular file"
    if not _trusted_owner(st, root):
        return False, "KextPolicy is not owned by root"
    if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
        return False, "KextPolicy is group/world writable"
    # Reject a symlinked parent below the root boundary.  On a live macOS
    # host ``/var`` is the standard alias for ``/private/var``; canonicalise
    # that single system alias before walking the components so the real
    # KextPolicy database is not misclassified as an unsafe symlink.
    raw = os.path.abspath(db_path)
    root_abs = os.path.abspath(root) if root else "/"
    if root_abs != "/":
        guard = root_abs
        cur = raw
        if cur != guard and not cur.startswith(guard.rstrip("/") + "/"):
            return False, "KextPolicy path is outside root"
    else:
        cur = raw
        if cur == "/var" or cur.startswith("/var/"):
            cur = "/private" + cur
        guard = "/private/var"
        if cur != guard and not cur.startswith(guard.rstrip("/") + "/"):
            return False, "KextPolicy path is outside /private/var"
    while cur != guard:
        if os.path.islink(cur):
            return False, "KextPolicy path contains a symlink"
        cur = os.path.dirname(cur)
    return True, ""


def _read_bundle_id(kext_path: str) -> str:
    info = os.path.join(kext_path, "Contents/Info.plist")
    try:
        with open(info, "rb") as fh:
            data = plistlib.load(fh)
    except (OSError, plistlib.InvalidFileException):
        return ""
    bundle_id = data.get("CFBundleIdentifier")
    return bundle_id if isinstance(bundle_id, str) else ""


def _cdhash_from_codesign(runner: model.Runner, path: str) -> str:
    result = runner.run("CODESIGN_BIN", ["-dvvv", path], check=False)
    text = (result.stdout or "") + "\n" + (result.stderr or "")
    for line in text.splitlines():
        if line.startswith("CDHash="):
            value = line.split("=", 1)[1].strip().lower()
            if _CDHASH_RE.fullmatch(value):
                return value
    return ""


def collect_targets(root: str, runner: model.Runner) -> list[dict[str, str]]:
    """Installed nullarc kexts and the CDHash of each current binary."""
    targets: list[dict[str, str]] = []
    seen: set[str] = set()
    for live_path in _NULLARC_KEXTS:
        path = model.rooted(root, live_path)
        if not os.path.isdir(path):
            continue
        bundle_id = _read_bundle_id(path)
        if not bundle_id or bundle_id in seen:
            continue
        if not model.is_nullarc_bundle_id(bundle_id):
            continue
        seen.add(bundle_id)
        targets.append({
            "bundle_id": bundle_id,
            "path": live_path,
            "cdhash": _cdhash_from_codesign(runner, path),
        })
    return targets


def db_available(root: str) -> bool:
    db_path = model.rooted(root, model.KEXTPOLICY_DB)
    ok, _ = _path_is_safe(db_path, root)
    if not ok:
        return False
    return os.access(db_path, os.W_OK)


def sync(root: str, runner: model.Runner, *, dry_run: bool = False,
         targets: Iterable[dict[str, str]] | None = None) -> dict[str, Any]:
    """Update load-history CDHashes for already-approved nullarc kexts."""
    report: dict[str, Any] = {
        "db": model.KEXTPOLICY_DB,
        "status": "skipped",
        "updated": [],
        "skipped": [],
        "warnings": [],
    }
    db_path = model.rooted(root, model.KEXTPOLICY_DB)
    if not os.path.exists(db_path):
        report["status"] = "absent"
        return report
    safe, reason = _path_is_safe(db_path, root)
    if not safe:
        report["status"] = "unsafe"
        report["warnings"].append("KextPolicy not synchronised: %s" % reason)
        return report

    items = list(targets) if targets is not None else collect_targets(root, runner)
    valid: list[dict[str, str]] = []
    for item in items:
        bundle_id = str(item.get("bundle_id", ""))
        cdhash = str(item.get("cdhash", "")).lower()
        if not _BUNDLE_ID_RE.fullmatch(bundle_id) or not model.is_nullarc_bundle_id(bundle_id):
            report["skipped"].append({"bundle_id": bundle_id, "reason": "invalid bundle id"})
            continue
        if not _CDHASH_RE.fullmatch(cdhash):
            report["skipped"].append({"bundle_id": bundle_id, "reason": "invalid or missing CDHash"})
            continue
        valid.append({"bundle_id": bundle_id, "cdhash": cdhash})
    if not valid:
        report["status"] = "no-targets"
        return report

    uri = "file:%s?mode=%s" % (
        urllib.parse.quote(db_path, safe="/"), "ro" if dry_run else "rw")
    conn: sqlite3.Connection | None = None
    try:
        conn = sqlite3.connect(uri, uri=True, timeout=2.0)
        tables = {row[0] for row in conn.execute(
            "SELECT name FROM sqlite_master WHERE type='table'")}
        if not {"kext_policy", "kext_load_history_v3"} <= tables:
            report["status"] = "schema-mismatch"
            report["warnings"].append(
                "KextPolicy schema differs (missing kext_policy or kext_load_history_v3)")
            return report
        policy_cols = {row[1] for row in conn.execute("PRAGMA table_info(kext_policy)")}
        hist_cols = {row[1] for row in conn.execute("PRAGMA table_info(kext_load_history_v3)")}
        if not {"bundle_id", "allowed", "team_id"} <= policy_cols or \
                not {"bundle_id", "cdhash"} <= hist_cols:
            report["status"] = "schema-mismatch"
            report["warnings"].append("KextPolicy schema differs (unexpected columns)")
            return report
        hist_has_team = "team_id" in hist_cols
        if dry_run:
            # Still evaluate approvals so the dry-run report is meaningful.
            for item in valid:
                row = conn.execute(
                    "SELECT team_id, allowed FROM kext_policy WHERE bundle_id = ?",
                    (item["bundle_id"],)).fetchall()
                allowed = False
                for team, flag in row:
                    if team not in ("", None):
                        continue
                    try:
                        if int(flag) == 1:
                            allowed = True
                            break
                    except (TypeError, ValueError):
                        continue
                report["updated" if allowed else "skipped"].append(
                    {"bundle_id": item["bundle_id"],
                     "cdhash": item["cdhash"],
                     "action": "would-update" if allowed else "not-approved"})
            report["status"] = "dry-run"
            return report

        with conn:
            for item in valid:
                bundle_id = item["bundle_id"]
                cdhash = item["cdhash"]
                rows = conn.execute(
                    "SELECT team_id, allowed FROM kext_policy WHERE bundle_id = ?",
                    (bundle_id,)).fetchall()
                approved = False
                for team, flag in rows:
                    if team not in ("", None):
                        continue
                    try:
                        if int(flag) == 1:
                            approved = True
                            break
                    except (TypeError, ValueError):
                        continue
                if not approved:
                    report["skipped"].append({"bundle_id": bundle_id, "reason": "not-approved"})
                    continue
                if hist_has_team:
                    cur = conn.execute(
                        "UPDATE kext_load_history_v3 SET cdhash = ? "
                        "WHERE bundle_id = ? AND (team_id = '' OR team_id IS NULL)",
                        (cdhash, bundle_id))
                else:
                    cur = conn.execute(
                        "UPDATE kext_load_history_v3 SET cdhash = ? WHERE bundle_id = ?",
                        (cdhash, bundle_id))
                report["updated"].append(
                    {"bundle_id": bundle_id, "cdhash": cdhash, "rows": cur.rowcount})
        report["status"] = "synced"
        return report
    except sqlite3.OperationalError as exc:
        report["status"] = "read-only"
        report["warnings"].append("KextPolicy is not writable: %s" % exc)
        return report
    except sqlite3.DatabaseError as exc:
        report["status"] = "schema-mismatch"
        report["warnings"].append("KextPolicy database error: %s" % exc)
        return report
    except (OSError, model.ToolError) as exc:
        report["status"] = "error"
        report["warnings"].append("KextPolicy sync failed: %s" % exc)
        return report
    finally:
        if conn is not None:
            try:
                conn.close()
            except sqlite3.Error:
                pass


def format_text(report: dict[str, Any]) -> str:
    lines = ["kext-policy sync (db=%s): %s" % (report.get("db"), report.get("status"))]
    for row in report.get("updated", []):
        if "rows" in row:
            lines.append("  updated %s -> %s (%d row(s))" %
                         (row["bundle_id"], row["cdhash"], row["rows"]))
        else:
            lines.append("  %s %s -> %s" %
                         (row.get("action", "update"), row["bundle_id"], row["cdhash"]))
    for row in report.get("skipped", []):
        lines.append("  skipped %s: %s" %
                     (row.get("bundle_id", "?"), row.get("reason", "not-approved")))
    for warning in report.get("warnings", []):
        lines.append("  [--] %s" % warning)
    return "\n".join(lines)
