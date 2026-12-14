#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Stage the v2 startup cutover across a reboot without ever running two startup jobs in one boot.

The owner's old supervisor (`local.phxboot`) and every job that shares its private runner (the live
`local.nullarc.build34-startup-admission` guardian) are enabled in launchd's persistent override store
and carry `RunAtLoad=true`, so `launchctl bootout` alone only affects the current domain: the next boot
registers them again and they would run beside `local.phxv2startup`.  This tool therefore:

  backup    records the original labels (enable/disable, loaded), their plists, the power-tune script,
            the owner's power-tune config and any pre-existing v2 gate file under one backup directory
  prepare   persistently DISABLES the old startup labels (and boots out any loaded copy), installs the
            new plists/files without bootstrapping, and persistently ENABLES only the new labels: the
            whole cutover is staged to the next boot, with no GPU or sysctl action now
  rollback  persistently disables and boots out the new labels BEFORE any reboot, restores the backed-up
            plists, power-tune script and owner config byte-for-byte (never `uninstall.sh`, which deletes
            the live config), and restores every original enable/disable state
  verify    checks the prepared or rolled-back state against explicit backout criteria

Every mutation is idempotent and verified through `launchctl print-disabled` / `launchctl print`.  The
tool never runs the supervisor, the runner or the power-tune daemon, and never writes a sysctl.

`--root` prefixes every absolute path and `--launchctl` names the launchd client; the offline tests use a
temporary root and a fake launchctl, so this tool performs no system change when tested.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import time

TOOL = "phx-v2-startup-cutover/1"
OLD_SUPERVISOR = "local.phxboot"
NEW_LABEL = "local.phxv2startup"
POWER_LABEL = "local.nullarc.phx-power-tune"
LAUNCHD_DIR = "/Library/LaunchDaemons"
POWER_FILES = ("/Library/Application Support/Nullarc/phx-power-tune.sh",
               "/Library/Preferences/" + POWER_LABEL + ".conf")
# The trial installs its own gate file. It is backed up and restored like the owner config, because a
# pre-existing gate (an earlier package or a build-34 entry) must come back byte-for-byte on rollback.
GATE_FILE = "/Users/Shared/phx-v2/startup/pm-gate.conf"
BACKUP_FILES = POWER_FILES + (GATE_FILE,)
DISABLED_RE = re.compile(r'^\s*"([^"]+)"\s*=>\s*(disabled|enabled)\s*$')
V2_PLIST_TEMPLATE = "startup/local.phxv2startup.plist.example"


class CutoverError(Exception):
    pass


def under(root, path):
    return Path(root) / str(path).lstrip("/")


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(launchctl, *args, check=False):
    result = subprocess.run([str(launchctl)] + [str(a) for a in args],
                            stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if check and result.returncode:
        raise CutoverError("%s %s failed (%d): %s" % (launchctl, " ".join(map(str, args)),
                                                      result.returncode,
                                                      (result.stderr or result.stdout).strip()[-300:]))
    return result


def disabled_map(launchctl):
    """label -> enabled (True) / disabled (False) from the persistent override store."""
    result = run(launchctl, "print-disabled", "system")
    if result.returncode:
        raise CutoverError("launchctl print-disabled system failed: %s"
                           % (result.stderr or result.stdout).strip()[-300:])
    states = {}
    for line in result.stdout.splitlines():
        match = DISABLED_RE.match(line)
        if match:
            states[match.group(1)] = match.group(2) == "enabled"
    return states


def is_loaded(launchctl, label):
    return run(launchctl, "print", "system/" + label).returncode == 0


def load_plists(root):
    jobs = {}
    directory = under(root, LAUNCHD_DIR)
    if not directory.is_dir():
        return jobs
    for path in sorted(directory.glob("*.plist")):
        try:
            data = plistlib.loads(path.read_bytes())
        except Exception:
            continue
        label = data.get("Label")
        if not isinstance(label, str):
            continue
        program = [str(a) for a in data.get("ProgramArguments") or []]
        jobs[label] = {"path": path, "data": data, "program": program}
    return jobs


def runner_of(program):
    for arg in program[1:]:
        if arg.startswith("/") and arg.endswith(".py"):
            return arg
    return None


def old_startup_labels(jobs):
    """The old supervisor and every job that shares its private runner (the live guardian helper)."""
    supervisor = jobs.get(OLD_SUPERVISOR)
    if supervisor is None:
        raise CutoverError("%s.plist not found under %s" % (OLD_SUPERVISOR, LAUNCHD_DIR))
    runner = runner_of(supervisor["program"])
    if not runner:
        raise CutoverError("%s does not name a private python runner" % OLD_SUPERVISOR)
    peers = sorted(label for label, job in jobs.items()
                   if label not in (OLD_SUPERVISOR, NEW_LABEL, POWER_LABEL)
                   and runner_of(job["program"]) == runner)
    return runner, [OLD_SUPERVISOR] + peers


def load_manifest(backup):
    path = Path(backup) / "manifest.json"
    if not path.is_file():
        raise CutoverError("no backup manifest at %s" % path)
    manifest = json.loads(path.read_text())
    if manifest.get("tool") != TOOL:
        raise CutoverError("backup was written by %r, not %r" % (manifest.get("tool"), TOOL))
    return manifest


def install_file(source, destination, mode):
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    data = Path(source).read_bytes()
    destination.write_bytes(data)
    os.chmod(destination, mode)
    if os.geteuid() == 0:
        os.chown(destination, 0, 0)
    return data


def require_root_scope(root):
    if str(Path(root)) == "/" and os.geteuid() != 0:
        raise CutoverError("this command writes system paths; run it as root")


def verify_disabled(launchctl, label, want_disabled):
    states = disabled_map(launchctl)
    enabled = states.get(label, True)
    if enabled == want_disabled:
        raise CutoverError("%s is %s, expected %s" % (label, "enabled" if enabled else "disabled",
                                                     "disabled" if want_disabled else "enabled"))
    return True


def set_enabled(launchctl, label, enabled):
    run(launchctl, "enable" if enabled else "disable", "system/" + label, check=True)
    verify_disabled(launchctl, label, not enabled)


def bootout(launchctl, label):
    run(launchctl, "bootout", "system/" + label)
    if is_loaded(launchctl, label):
        raise CutoverError("%s is still loaded after bootout" % label)


def cmd_inspect(args):
    jobs = load_plists(args.root)
    runner, old_labels = old_startup_labels(jobs)
    states = disabled_map(args.launchctl)
    report = {"old_runner": runner, "old_labels": old_labels, "new_label": NEW_LABEL,
              "power_label": POWER_LABEL, "labels": {}}
    for label in old_labels + [NEW_LABEL, POWER_LABEL]:
        job = jobs.get(label)
        report["labels"][label] = {
            "present": job is not None,
            "plist": str(job["path"]) if job else None,
            "runner": runner_of(job["program"]) if job else None,
            "enabled": states.get(label, True),
            "loaded": is_loaded(args.launchctl, label) if job else False,
        }
    print(json.dumps(report, indent=2, sort_keys=True))
    return 0


def cmd_backup(args):
    require_root_scope(args.root)
    backup = Path(args.backup).resolve()
    if backup.exists():
        raise CutoverError("backup destination already exists: %s" % backup)
    jobs = load_plists(args.root)
    runner, old_labels = old_startup_labels(jobs)
    states = disabled_map(args.launchctl)
    managed = old_labels + [NEW_LABEL, POWER_LABEL]
    backup.mkdir(parents=True, mode=0o700)
    (backup / "plists").mkdir()
    (backup / "files").mkdir()

    labels = {}
    for label in managed:
        job = jobs.get(label)
        record = {"plist": str(job["path"]) if job else None, "present": job is not None,
                  "enabled": states.get(label, True)}
        if job:
            record["loaded"] = is_loaded(args.launchctl, label)
            record["sha256"] = sha(job["path"])
            destination = backup / "plists" / (label + ".plist")
            shutil.copy2(job["path"], destination)
            os.chmod(destination, 0o600)
            record["backup"] = str(destination.relative_to(backup))
        labels[label] = record

    files = {}
    for path in BACKUP_FILES:
        source = under(args.root, path)
        record = {"path": path, "present": source.is_file()}
        if source.is_file():
            record["sha256"] = sha(source)
            record["mode"] = "%04o" % (source.stat().st_mode & 0o777)
            destination = backup / "files" / source.name
            shutil.copy2(source, destination)
            os.chmod(destination, 0o600)
            record["backup"] = str(destination.relative_to(backup))
        files[path] = record

    manifest = {
        "tool": TOOL,
        "created_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "root": str(Path(args.root)),
        "old_runner": runner,
        "old_labels": old_labels,
        "new_label": NEW_LABEL,
        "power_label": POWER_LABEL,
        "labels": labels,
        "files": files,
        "print_disabled": run(args.launchctl, "print-disabled", "system").stdout,
    }
    (backup / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    print(json.dumps({"status": "backed-up", "backup": str(backup), "old_runner": runner,
                      "old_labels": old_labels,
                      "absent_labels": sorted(l for l, r in labels.items() if not r["present"])}))
    return 0


def verify_backup_intact(manifest):
    for label, record in manifest["labels"].items():
        if not record["present"]:
            continue
        if sha(manifest_dir(manifest) / record["backup"]) != record["sha256"]:
            raise CutoverError("backup copy of %s.plist is damaged" % label)
    for path, record in manifest["files"].items():
        if not record["present"]:
            continue
        if sha(manifest_dir(manifest) / record["backup"]) != record["sha256"]:
            raise CutoverError("backup copy of %s is damaged" % path)


def load_backup(path):
    backup = Path(path).resolve()
    manifest = load_manifest(backup)
    manifest["_backup_dir"] = backup
    return manifest


def manifest_dir(manifest):
    return Path(manifest["_backup_dir"])


def verify_live_unchanged(manifest, root):
    """Refuse to prepare over a live startup set that changed after the backup."""
    jobs = load_plists(root)
    runner, old_labels = old_startup_labels(jobs)
    if runner != manifest["old_runner"] or sorted(old_labels) != sorted(manifest["old_labels"]):
        raise CutoverError("the live startup labels changed since the backup; run backup again")
    for label, record in manifest["labels"].items():
        if not record["present"]:
            continue
        job = jobs.get(label)
        if job is None or sha(job["path"]) != record["sha256"]:
            raise CutoverError("%s.plist changed since the backup; run backup again" % label)
    for path, record in manifest["files"].items():
        source = under(root, path)
        if record["present"] and (not source.is_file() or sha(source) != record["sha256"]):
            raise CutoverError("%s changed since the backup; refusing to overwrite it" % path)


def stage_package(package, root):
    """Install the v2 plist and the power-tune kit without bootstrapping either job."""
    package = Path(package)
    mapping = json.loads((package / "install-map.json").read_text())
    template = package / V2_PLIST_TEMPLATE
    if not template.is_file():
        raise CutoverError("package lacks %s" % V2_PLIST_TEMPLATE)
    data = plistlib.loads(template.read_bytes())
    if data.get("Label") != NEW_LABEL:
        raise CutoverError("%s does not label %s" % (template, NEW_LABEL))
    v2_destination = under(root, LAUNCHD_DIR + "/" + NEW_LABEL + ".plist")
    install_file(template, v2_destination, 0o644)

    kept_config = []
    for entry in mapping["power_tune"]["files"]:
        source = package / entry["from"]
        destination = under(root, entry["to"])
        if destination.name == POWER_LABEL + ".conf" and destination.exists():
            kept_config.append(str(destination))
            continue
        if not source.is_file():
            raise CutoverError("package lacks %s" % entry["from"])
        install_file(source, destination, int(entry["mode"], 8))
    return kept_config


def runner_files_present(mapping, root):
    """The private-root runner and config must be installed before the cutover.

    The gate file is deliberately NOT required here: `backup` records any gate that already exists and
    `prepare` stages the package's gate afterwards, so rollback can put a replaced gate back.
    """
    tool = under(root, mapping["power_tune"]["gate_tool"])
    config = under(root, mapping["power_tune"]["gate_config"])
    missing = []
    if not (tool.is_file() and os.access(tool, os.X_OK)):
        missing.append(str(tool))
    if not config.is_file():
        missing.append(str(config))
    if missing:
        raise CutoverError("install the package files into the private root first; missing: %s"
                           % ", ".join(missing))


def cmd_prepare(args):
    require_root_scope(args.root)
    manifest = load_backup(args.backup)
    package = Path(args.package).resolve()
    mapping_path = package / "install-map.json"
    if not mapping_path.is_file():
        raise CutoverError("no install-map.json under %s" % package)
    mapping = json.loads(mapping_path.read_text())

    verify_backup_intact(manifest)
    verify_live_unchanged(manifest, args.root)
    # Refuse before changing anything if the package files were not installed into the private root.
    runner_files_present(mapping, args.root)
    if not (package / V2_PLIST_TEMPLATE).is_file():
        raise CutoverError("package lacks %s" % V2_PLIST_TEMPLATE)

    # 1. Persistently isolate every old startup label BEFORE anything else can be enabled.
    for label in manifest["old_labels"]:
        set_enabled(args.launchctl, label, False)
        if is_loaded(args.launchctl, label):
            bootout(args.launchctl, label)
        if is_loaded(args.launchctl, label):
            raise CutoverError("%s is still loaded" % label)

    # 2. Stage the new files without bootstrapping.
    kept_config = stage_package(package, args.root)

    # 3. Enable the new labels for the next boot only; they must not run in this domain now.
    for label in (NEW_LABEL, POWER_LABEL):
        if is_loaded(args.launchctl, label):
            bootout(args.launchctl, label)
        set_enabled(args.launchctl, label, True)
        if is_loaded(args.launchctl, label):
            raise CutoverError("%s was bootstrapped into the current domain" % label)

    receipt = {
        "status": "prepared",
        "root": str(Path(args.root)),
        "backup": str(manifest_dir(manifest)),
        "old_runner": manifest["old_runner"],
        "old_labels_disabled": manifest["old_labels"],
        "new_labels_enabled": [NEW_LABEL, POWER_LABEL],
        "kept_existing_config": kept_config,
        "staged_not_bootstrapped": True,
        "gpu_or_sysctl_action": False,
        "next_boot": "launchd starts %s and %s; the old startup labels stay disabled in the "
                     "persistent override store" % (NEW_LABEL, POWER_LABEL),
        "criteria": prepared_criteria(args, manifest),
    }
    (manifest_dir(manifest) / "prepare-receipt.json").write_text(
        json.dumps(receipt, indent=2, sort_keys=True) + "\n")
    print(json.dumps(receipt))
    return 0


def prepared_criteria(args, manifest):
    checks = []
    states = disabled_map(args.launchctl)
    for label in manifest["old_labels"]:
        checks.append({"name": "old-disabled:" + label, "ok": states.get(label, True) is False})
        checks.append({"name": "old-not-loaded:" + label, "ok": not is_loaded(args.launchctl, label)})
    for label in (NEW_LABEL, POWER_LABEL):
        checks.append({"name": "new-enabled:" + label, "ok": states.get(label, True) is True})
        checks.append({"name": "new-not-loaded:" + label, "ok": not is_loaded(args.launchctl, label)})
    for label in (NEW_LABEL, POWER_LABEL):
        checks.append({"name": "plist-present:" + label,
                       "ok": under(args.root, LAUNCHD_DIR + "/" + label + ".plist").is_file()})
    return checks


def cmd_rollback(args):
    require_root_scope(args.root)
    manifest = load_backup(args.backup)
    verify_backup_intact(manifest)

    # 1. Persistently isolate the new jobs BEFORE the reboot, so the next boot cannot start them.
    for label in (NEW_LABEL, POWER_LABEL):
        set_enabled(args.launchctl, label, False)
        if is_loaded(args.launchctl, label):
            bootout(args.launchctl, label)

    # 2. Restore the power-tune script and the owner's config byte-for-byte. Never run uninstall.sh,
    #    which deletes the live config: deletion is not restoration.
    restored_files = []
    for path, record in manifest["files"].items():
        destination = under(args.root, path)
        if record["present"]:
            install_file(manifest_dir(manifest) / record["backup"], destination, int(record["mode"], 8))
            if sha(destination) != record["sha256"]:
                raise CutoverError("restored %s does not match the backup" % path)
            restored_files.append(path)
        elif destination.exists():
            destination.unlink()
            restored_files.append(path + " (removed: absent at backup)")

    # 3. Restore every original plist and enable/disable state; remove a staged plist that is new.
    for label, record in manifest["labels"].items():
        destination = under(args.root, record["plist"] or (LAUNCHD_DIR + "/" + label + ".plist"))
        if record["present"]:
            install_file(manifest_dir(manifest) / record["backup"], destination, 0o644)
            if sha(destination) != record["sha256"]:
                raise CutoverError("restored %s.plist does not match the backup" % label)
        elif destination.exists():
            destination.unlink()
        if record["present"] and record["enabled"]:
            set_enabled(args.launchctl, label, True)
        else:
            set_enabled(args.launchctl, label, False)

    power_record = manifest["labels"][POWER_LABEL]
    receipt = {
        "status": "rolled-back",
        "root": str(Path(args.root)),
        "backup": str(manifest_dir(manifest)),
        "new_startup_disabled": [NEW_LABEL],
        "power_tune_state": "absent" if not power_record["present"]
                              else ("enabled" if power_record["enabled"] else "disabled"),
        "restored_files": restored_files,
        "restored_enable_states": {label: record["enabled"]
                                   for label, record in manifest["labels"].items()},
        "pm_config_deleted": False,
        "reboot_required_for_the_baseline_kernel": True,
        "owner_steps_after_this": [
            "restore OC/Kexts from the full EFI backup (the baseline kernel), then reboot",
            "after reboot verify kmutil showloaded/UUID and that only the original startup labels ran",
        ],
        "criteria": rolledback_criteria(args, manifest),
    }
    (manifest_dir(manifest) / "rollback-receipt.json").write_text(
        json.dumps(receipt, indent=2, sort_keys=True) + "\n")
    print(json.dumps(receipt))
    return 0


def rolledback_criteria(args, manifest):
    checks = []
    states = disabled_map(args.launchctl)
    # The new startup job stays persistently isolated; the power-tune daemon predates the trial and is
    # checked below against its backed-up state instead.
    checks.append({"name": "new-disabled:" + NEW_LABEL, "ok": states.get(NEW_LABEL, True) is False})
    for label in (NEW_LABEL, POWER_LABEL):
        checks.append({"name": "not-loaded:" + label, "ok": not is_loaded(args.launchctl, label)})
    for label, record in manifest["labels"].items():
        checks.append({"name": "enable-state:" + label,
                       "ok": states.get(label, True) == (record["enabled"] if record["present"]
                                                         else False)})
        if record["present"]:
            path = under(args.root, record["plist"])
            checks.append({"name": "plist-hash:" + label,
                           "ok": path.is_file() and sha(path) == record["sha256"]})
    for path, record in manifest["files"].items():
        destination = under(args.root, path)
        checks.append({"name": "file:" + path,
                       "ok": (destination.is_file() and sha(destination) == record["sha256"])
                       if record["present"] else not destination.exists()})
    return checks


def cmd_verify(args):
    manifest = load_backup(args.backup)
    checks = prepared_criteria(args, manifest) if args.phase == "prepared" \
        else rolledback_criteria(args, manifest)
    ok = all(check["ok"] for check in checks)
    print(json.dumps({"phase": args.phase, "ok": ok, "criteria": checks}, indent=2, sort_keys=True))
    return 0 if ok else 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", default="/", help="path prefix for every absolute path (tests)")
    parser.add_argument("--launchctl", default="/bin/launchctl")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("inspect", help="report the live startup labels and their launchd state")

    backup = sub.add_parser("backup", help="record labels, plists, power-tune script and owner config")
    backup.add_argument("--backup", required=True)

    prepare = sub.add_parser("prepare", help="isolate the old labels and stage the new ones to next boot")
    prepare.add_argument("--backup", required=True)
    prepare.add_argument("--package", required=True, help="the staged delivery package directory")

    rollback = sub.add_parser("rollback", help="isolate the new labels and restore the backup")
    rollback.add_argument("--backup", required=True)

    verify = sub.add_parser("verify", help="check the prepared or rolled-back state")
    verify.add_argument("--backup", required=True)
    verify.add_argument("--phase", choices=("prepared", "rolledback"), required=True)

    args = parser.parse_args(argv)
    try:
        return {"inspect": cmd_inspect, "backup": cmd_backup, "prepare": cmd_prepare,
                "rollback": cmd_rollback, "verify": cmd_verify}[args.command](args)
    except CutoverError as error:
        print(json.dumps({"status": "refused", "reason": str(error)}))
        return 2


if __name__ == "__main__":
    sys.exit(main())
