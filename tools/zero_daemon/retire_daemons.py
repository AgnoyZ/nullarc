#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline journaled retirement and verified rollback for NullArc daemons."""

import argparse
import hashlib
import json
import os
import shutil
import stat
import subprocess
import uuid
from pathlib import Path

FOUR_DAEMONS = (
    "local.nullarc.phx-m2-rearm.plist",
    "local.nullarc.phx-zerocopy.plist",
    "local.nullarc.phx-vcn.plist",
    "local.nullarc.phx-power-tune.plist",
)
FIVE_DAEMONS = ("local.phxv2startup.plist",) + FOUR_DAEMONS
SCRIPTS = ("phx-m2-rearm.sh", "phx-zerocopy.sh", "phx-vcn.sh", "phx-power-tune.sh")
KEXTS = ("PhxBringup.kext", "PhxAccel.kext", "PhxCPPC.kext", "NMTrustList.kext")


def sha256(path):
    digest = hashlib.sha256()
    if path.is_symlink():
        return hashlib.sha256(os.readlink(path).encode()).hexdigest()
    if path.is_file():
        with path.open("rb") as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(chunk)
    elif path.is_dir():
        for child in sorted(path.rglob("*")):
            digest.update(str(child.relative_to(path)).encode() + b"\0")
            digest.update(sha256(child).encode())
    return digest.hexdigest()


def journal_write(tx_dir, journal):
    tx_dir.mkdir(parents=True, exist_ok=True)
    temporary = tx_dir / "journal.json.tmp"
    with temporary.open("w") as stream:
        json.dump(journal, stream, indent=2, sort_keys=True)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    os.replace(temporary, tx_dir / "journal.json")
    descriptor = os.open(tx_dir, os.O_RDONLY)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def entry_paths(root, scope, private_dir):
    daemon_names = FOUR_DAEMONS if scope == "four-kernel-owned" else FIVE_DAEMONS
    paths = [(root / "Library/LaunchDaemons" / name, "retire") for name in daemon_names]
    paths.extend((root / "Library/Application Support/Nullarc" / name, "retire") for name in SCRIPTS)
    paths.extend((root / "Library/Extensions" / name, "snapshot_only") for name in KEXTS)
    if scope == "all-five":
        paths.append((root / "Users/Shared/phx-v2", "retire"))
    if private_dir:
        paths.append((root / private_dir.lstrip("/"), "retire"))
    return paths


def inventory(root, paths):
    entries = []
    for path, action in paths:
        if not path.exists() and not path.is_symlink():
            continue
        details = path.lstat()
        entry_type = "symlink" if stat.S_ISLNK(details.st_mode) else "directory" if stat.S_ISDIR(details.st_mode) else "file"
        entries.append({
            "path": str(path.relative_to(root)),
            "action": action,
            "type": entry_type,
            "mode": stat.S_IMODE(details.st_mode),
            "sha256": sha256(path),
        })
    return entries


def remove(path):
    if path.is_symlink() or path.is_file():
        path.unlink(missing_ok=True)
    elif path.is_dir():
        shutil.rmtree(path)


def copy_entry(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    if source.is_symlink():
        destination.symlink_to(os.readlink(source))
    elif source.is_dir():
        shutil.copytree(source, destination, symlinks=True)
    else:
        shutil.copy2(source, destination)


def load_journal(tx_dir, root, scope, private_dir):
    journal_path = tx_dir / "journal.json"
    if journal_path.exists():
        journal = json.loads(journal_path.read_text())
        if journal.get("scope") != scope:
            raise SystemExit("transaction scope mismatch")
        return journal
    return {
        "transaction_id": uuid.uuid4().hex,
        "scope": scope,
        "state": "preflight",
        "entries": inventory(root, entry_paths(root, scope, private_dir)),
        "launchctl_log": [],
    }


def verify_backup(tx_dir, entry):
    backup = tx_dir / "backup" / entry["path"]
    if not backup.exists() and not backup.is_symlink():
        return False
    return sha256(backup) == entry["sha256"]


def retire(args, root, tx_dir):
    journal = load_journal(tx_dir, root, args.scope, args.private_dir)
    if not args.apply or args.dry_run:
        print(json.dumps(journal, indent=2, sort_keys=True))
        return 0
    journal_write(tx_dir, journal)
    if journal["state"] in ("backed_up", "disabled"):
        for entry in journal["entries"]:
            if not verify_backup(tx_dir, entry):
                raise SystemExit(f"backup verification failed, sources preserved: {entry['path']}")
    if journal["state"] == "preflight":
        for entry in journal["entries"]:
            source = root / entry["path"]
            backup = tx_dir / "backup" / entry["path"]
            if not backup.exists() and not backup.is_symlink():
                if not source.exists() and not source.is_symlink():
                    raise SystemExit(f"source missing before backup: {entry['path']}")
                copy_entry(source, backup)
            if not verify_backup(tx_dir, entry):
                raise SystemExit(f"backup verification failed, sources preserved: {entry['path']}")
        journal["state"] = "backed_up"
        journal_write(tx_dir, journal)
    if journal["state"] == "backed_up":
        for entry in journal["entries"]:
            if entry["action"] != "retire" or not entry["path"].startswith("Library/LaunchDaemons/"):
                continue
            command = args.launchctl_cmd
            if command is None and root.resolve() == Path("/"):
                command = ("launchctl", "bootout", "system")
            if command is None:
                continue
            invocation = list(command) + [str(root / entry["path"])]
            completed = subprocess.run(invocation, check=False)
            journal["launchctl_log"].append({"command": invocation, "returncode": completed.returncode})
            if completed.returncode != 0:
                journal_write(tx_dir, journal)
                raise SystemExit(f"launchctl failed for {entry['path']}")
        journal["state"] = "disabled"
        journal_write(tx_dir, journal)
    if journal["state"] == "disabled":
        for entry in journal["entries"]:
            if entry["action"] == "retire":
                remove(root / entry["path"])
        journal["state"] = "removed"
        journal_write(tx_dir, journal)
    if journal["state"] == "removed":
        journal["state"] = "committed"
        journal_write(tx_dir, journal)
    return 0


def rollback(args, root, tx_dir):
    journal = load_journal(tx_dir, root, args.scope, args.private_dir)
    if not args.apply or args.dry_run:
        print("rollback dry-run")
        return 0
    selected = [entry for entry in journal["entries"] if entry["action"] == "retire" or args.restore_kexts]
    for entry in selected:
        if not verify_backup(tx_dir, entry):
            raise SystemExit(f"backup verification failed: {entry['path']}")
    for entry in selected:
        backup = tx_dir / "backup" / entry["path"]
        destination = root / entry["path"]
        remove(destination)
        copy_entry(backup, destination)
        if sha256(destination) != entry["sha256"]:
            raise SystemExit(f"restore verification failed: {entry['path']}")
        if not destination.is_symlink() and stat.S_IMODE(destination.lstat().st_mode) != entry["mode"]:
            raise SystemExit(f"restore permission verification failed: {entry['path']}")
    journal["state"] = "rolled_back"
    journal_write(tx_dir, journal)
    return 0


def main():
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="command", required=True)
    for command in ("preflight", "retire", "rollback"):
        subparser = subparsers.add_parser(command)
        subparser.add_argument("--root", required=True)
        subparser.add_argument("--tx-dir", required=True)
        subparser.add_argument("--scope", choices=("four-kernel-owned", "all-five"), default="four-kernel-owned")
        subparser.add_argument("--private-dir")
        if command in ("retire", "rollback"):
            subparser.add_argument("--apply", action="store_true")
            subparser.add_argument("--dry-run", action="store_true")
        if command == "retire":
            subparser.add_argument("--confirm-live-root", action="store_true")
            subparser.add_argument("--launchctl-cmd", nargs="+")
        if command == "rollback":
            subparser.add_argument("--restore-kexts", action="store_true")
            subparser.add_argument("--confirm-live-root", action="store_true")
    verify_parser = subparsers.add_parser("verify")
    verify_parser.add_argument("--tx-dir", required=True)
    args = parser.parse_args()
    tx_dir = Path(args.tx_dir)
    if args.command == "verify":
        journal = json.loads((tx_dir / "journal.json").read_text())
        for entry in journal["entries"]:
            if not verify_backup(tx_dir, entry):
                raise SystemExit(f"backup verification failed: {entry['path']}")
        print("verified")
        return 0
    root = Path(args.root)
    if args.command in ("retire", "rollback") and root.resolve() == Path("/") and args.apply and not args.confirm_live_root:
        raise SystemExit("refusing root without --confirm-live-root")
    if args.command == "preflight":
        journal = load_journal(tx_dir, root, args.scope, args.private_dir)
        journal_write(tx_dir, journal)
        print(json.dumps(journal, indent=2, sort_keys=True))
        return 0
    if args.command == "retire":
        return retire(args, root, tx_dir)
    return rollback(args, root, tx_dir)


if __name__ == "__main__":
    raise SystemExit(main())
