#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline-safe reversible minimal-SIP trial editor for OpenCore config.plist.

Stage 1 defaults to ``--dry-run`` and performs zero live mutations.  An
explicit ``--apply`` edits only ``NVRAM.Add.<GUID>.csr-active-config`` and
ensures the key is listed in ``NVRAM.Delete.<GUID>``, validates the temporary
copy with ``plutil -lint`` (and ``ocvalidate`` when available), backs up the
original, and atomically replaces the config.  ``boot-args`` is verified to be
byte-identical before and after.

Target masks (4-byte little-endian OpenCore data):
  0x803 -> 03 08 00 00 -> base64 AwgAAA==
  0x843 -> 43 08 00 00 -> base64 QwgAAA==
  0x87f -> 7f 08 00 00 -> base64 fwgAAA==
"""

from __future__ import annotations

import argparse
import base64
import copy
import datetime
import hashlib
import json
import os
import plistlib
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

NVRAM_GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
CSR_KEY = "csr-active-config"
BOOT_ARGS_KEY = "boot-args"

TARGETS: dict[int, dict[str, Any]] = {
    0x803: {"name": "0x803", "bytes": b"\x03\x08\x00\x00", "base64": "AwgAAA=="},
    0x843: {"name": "0x843", "bytes": b"\x43\x08\x00\x00", "base64": "QwgAAA=="},
    0x87F: {"name": "0x87f", "bytes": b"\x7f\x08\x00\x00", "base64": "fwgAAA=="},
}


class TrialError(RuntimeError):
    pass


def normalize_mask(value: str) -> int:
    raw = value.strip().lower()
    if raw.startswith("0x"):
        raw = raw[2:]
    try:
        mask = int(raw, 16)
    except ValueError as exc:
        raise TrialError("invalid target mask %r (use 0x803, 0x843, or 0x87f)" % value) from exc
    if mask not in TARGETS:
        raise TrialError("unsupported target mask 0x%x (use 0x803, 0x843, or 0x87f)" % mask)
    return mask


def target_bytes(mask: int) -> bytes:
    raw = struct.pack("<I", mask)
    spec = TARGETS[mask]
    if raw != spec["bytes"] or base64.b64encode(raw).decode("ascii") != spec["base64"]:
        raise TrialError("internal encoding check failed for 0x%x" % mask)
    return raw


def boot_args_digest(value: Any) -> str | None:
    if value is None:
        return None
    if isinstance(value, bytes):
        data = value
    elif isinstance(value, str):
        data = value.encode("utf-8")
    else:
        data = plistlib.dumps(value, fmt=plistlib.FMT_BINARY)
    return hashlib.sha256(data).hexdigest()


def _guid_dict(cfg: dict[str, Any], section: str) -> dict[str, Any]:
    nvram = cfg.get("NVRAM")
    if not isinstance(nvram, dict):
        raise TrialError("config.plist has no NVRAM dictionary")
    block = nvram.get(section)
    if not isinstance(block, dict):
        raise TrialError("config.plist has no NVRAM.%s dictionary" % section)
    guid = block.get(NVRAM_GUID)
    if not isinstance(guid, dict):
        raise TrialError("config.plist has no NVRAM.%s.%s dictionary" % (section, NVRAM_GUID))
    return guid


def _load_and_update(config_path: Path, mask: int) -> tuple[dict[str, Any], dict[str, Any]]:
    try:
        with config_path.open("rb") as fh:
            original = plistlib.load(fh)
    except (OSError, plistlib.InvalidFileException) as exc:
        raise TrialError("cannot parse %s: %s" % (config_path, exc)) from exc
    if not isinstance(original, dict):
        raise TrialError("config.plist root is not a dictionary")
    add = _guid_dict(original, "Add")
    if CSR_KEY not in add:
        raise TrialError("NVRAM.Add.%s.%s is missing; refusing to create from scratch"
                         % (NVRAM_GUID, CSR_KEY))
    current = add[CSR_KEY]
    if not isinstance(current, bytes) or len(current) != 4:
        raise TrialError("NVRAM.Add.%s.%s must be 4-byte data (got %r)"
                         % (NVRAM_GUID, CSR_KEY, current))
    nvram_orig = original.get("NVRAM")
    delete_block = nvram_orig.get("Delete") if isinstance(nvram_orig, dict) else None
    if delete_block is None:
        delete_block = {}
    if not isinstance(delete_block, dict):
        raise TrialError("config.plist NVRAM.Delete is not a dictionary")
    delete_list = delete_block.get(NVRAM_GUID)
    if delete_list is None:
        delete_list = []
    if not isinstance(delete_list, list) or not all(isinstance(x, str) for x in delete_list):
        raise TrialError("NVRAM.Delete.%s must be an array of strings" % NVRAM_GUID)
    modified = copy.deepcopy(original)
    mod_add = _guid_dict(modified, "Add")
    mod_nvram = modified["NVRAM"]
    mod_delete_block = mod_nvram.get("Delete")
    if mod_delete_block is None:
        mod_delete_block = {}
        mod_nvram["Delete"] = mod_delete_block
    mod_delete_list = list(delete_block.get(NVRAM_GUID, []))
    new_bytes = target_bytes(mask)
    mod_add[CSR_KEY] = new_bytes
    delete_was_present = CSR_KEY in mod_delete_list
    if not delete_was_present:
        mod_delete_list.append(CSR_KEY)
    mod_delete_block[NVRAM_GUID] = mod_delete_list
    boot_before = add.get(BOOT_ARGS_KEY)
    boot_after = mod_add.get(BOOT_ARGS_KEY)
    if boot_before != boot_after or boot_args_digest(boot_before) != boot_args_digest(boot_after):
        raise TrialError("internal error: boot-args changed while editing")
    meta = {
        "target": TARGETS[mask]["name"],
        "target_mask": mask,
        "target_bytes": new_bytes.hex(),
        "target_base64": TARGETS[mask]["base64"],
        "current_mask": int.from_bytes(current, "little"),
        "current_bytes": current.hex(),
        "current_base64": base64.b64encode(current).decode("ascii"),
        "boot_args_before": boot_before,
        "boot_args_after": boot_after,
        "boot_args_unchanged": boot_before == boot_after,
        "boot_args_sha256": boot_args_digest(boot_before),
        "delete_entry_present_before": delete_was_present,
        "delete_entry_present_after": True,
        "changed": current != new_bytes,
    }
    return modified, meta


def _find_tool(env_name: str, name: str, fallback: str | None = None) -> str | None:
    override = os.environ.get(env_name)
    if override:
        return override if os.path.exists(override) else None
    found = shutil.which(name)
    if found:
        return found
    if fallback and os.path.exists(fallback):
        return fallback
    return None


def _validate(tmp_path: Path) -> dict[str, Any]:
    result: dict[str, Any] = {}
    plutil = _find_tool("PLUTIL_BIN", "plutil", "/usr/bin/plutil")
    if not plutil:
        raise TrialError("plutil not found; cannot validate staged plist")
    proc = subprocess.run([plutil, "-lint", str(tmp_path)], capture_output=True, text=True)
    result["plutil"] = {
        "argv": [plutil, "-lint", str(tmp_path)],
        "returncode": proc.returncode,
        "stdout": proc.stdout.strip(),
        "stderr": proc.stderr.strip(),
    }
    if proc.returncode != 0:
        raise TrialError("plutil -lint failed for staged config: %s"
                         % (proc.stderr or proc.stdout).strip())
    ocvalidate = _find_tool("OCVALIDATE_BIN", "ocvalidate", "/usr/local/bin/ocvalidate")
    if ocvalidate:
        proc = subprocess.run([ocvalidate, str(tmp_path)], capture_output=True, text=True)
        result["ocvalidate"] = {
            "argv": [ocvalidate, str(tmp_path)],
            "returncode": proc.returncode,
            "stdout": proc.stdout.strip(),
            "stderr": proc.stderr.strip(),
        }
        if proc.returncode != 0:
            raise TrialError("ocvalidate failed for staged config: %s"
                             % (proc.stderr or proc.stdout).strip())
    else:
        result["ocvalidate"] = {"present": False}
    return result


def _write_rollback_script(backup_dir: Path, config_path: Path, backup_path: Path,
                           mask: int) -> Path:
    script_path = backup_dir / "rollback-sip-087f.sh"
    content = """#!/bin/bash
# Generated by tools/security/sip_trial_tool.py
# Restore the pre-trial OpenCore config.plist (target 0x%03x -> pre-trial backup).
set -u
CONFIG=%s
BACKUP=%s
if [ ! -f "$BACKUP" ]; then
    echo "ERROR: backup missing: $BACKUP" >&2
    exit 1
fi
TMP="${CONFIG}.rollback.$$"
cleanup() { rm -f "$TMP"; }
trap cleanup EXIT
cp -p "$BACKUP" "$TMP" || exit 1
if command -v plutil >/dev/null 2>&1; then
    if ! plutil -lint "$TMP" >/dev/null 2>&1; then
        echo "ERROR: backup failed plutil -lint: $BACKUP" >&2
        exit 1
    fi
fi
mv -f "$TMP" "$CONFIG" || exit 1
trap - EXIT
echo "RESTORED: $CONFIG <- $BACKUP"
""" % (mask, shlex.quote(str(config_path)), shlex.quote(str(backup_path)))
    check = subprocess.run(["bash", "-n"], input=content, capture_output=True, text=True)
    if check.returncode != 0:
        raise TrialError("generated rollback script failed bash -n: %s" % check.stderr.strip())
    script_path.write_text(content, encoding="utf-8")
    script_path.chmod(0o755)
    return script_path


def _unique_backup_path(backup_dir: Path, config_path: Path) -> Path:
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    base = "%s.%s.bak" % (config_path.name, stamp)
    candidate = backup_dir / base
    index = 1
    while candidate.exists():
        candidate = backup_dir / ("%s.%d" % (base, index))
        index += 1
    return candidate


def run_trial(config_path: Path, mask: int, *, apply: bool, backup_dir: Path | None,
              config_out: Path | None = None) -> dict[str, Any]:
    if not config_path.is_file():
        raise TrialError("config file not found: %s" % config_path)
    modified, meta = _load_and_update(config_path, mask)
    spec = TARGETS[mask]
    staged_dir = Path(tempfile.mkdtemp(prefix="sip-trial-"))
    tmp_path = staged_dir / config_path.name
    try:
        with tmp_path.open("wb") as fh:
            plistlib.dump(modified, fh, fmt=plistlib.FMT_XML, sort_keys=False)
        # Re-load the serialized copy to prove the exact desired bytes/base64
        # survive the plist writer, and boot-args is unchanged.
        with tmp_path.open("rb") as fh:
            roundtrip = plistlib.load(fh)
        rt_add = _guid_dict(roundtrip, "Add")
        rt_bytes = rt_add.get(CSR_KEY)
        if rt_bytes != spec["bytes"]:
            raise TrialError("staged csr-active-config bytes mismatch: %r" % (rt_bytes,))
        if base64.b64encode(rt_bytes).decode("ascii") != spec["base64"]:
            raise TrialError("staged csr-active-config base64 mismatch")
        rt_nvram = roundtrip.get("NVRAM") or {}
        rt_delete = (rt_nvram.get("Delete") or {}).get(NVRAM_GUID)
        if not isinstance(rt_delete, list) or CSR_KEY not in rt_delete:
            raise TrialError("staged NVRAM.Delete.%s is missing %s" % (NVRAM_GUID, CSR_KEY))
        if rt_add.get(BOOT_ARGS_KEY) != meta["boot_args_before"]:
            raise TrialError("staged boot-args changed")
        validation = _validate(tmp_path)
        report: dict[str, Any] = {
            "mode": "apply" if apply else "dry-run",
            "applied": False,
            "config": str(config_path),
            "target": spec["name"],
            "target_mask": "0x%03x" % mask,
            "expected_bytes": spec["bytes"].hex(),
            "expected_base64": spec["base64"],
            "boot_args_unchanged": meta["boot_args_unchanged"],
            "boot_args_sha256": meta["boot_args_sha256"],
            "nvram_delete_entry": CSR_KEY,
            "validation": validation,
            "current_mask": "0x%03x" % meta["current_mask"],
            "current_bytes": meta["current_bytes"],
            "current_base64": meta["current_base64"],
            "would_change": meta["changed"],
            "backup": None,
            "rollback_script": None,
        }
        if not apply:
            return report
        target_path = config_out if config_out is not None else config_path
        if target_path != config_path:
            if not backup_dir:
                raise TrialError("--config-out requires --backup-dir for --apply")
        bdir = backup_dir if backup_dir is not None else config_path.parent
        bdir.mkdir(parents=True, exist_ok=True)
        # Stage next to the destination for an atomic same-filesystem rename.
        dest_dir = target_path.parent
        fd, dest_tmp_name = tempfile.mkstemp(prefix=target_path.name + ".sip-trial-",
                                             dir=str(dest_dir))
        os.close(fd)
        dest_tmp = Path(dest_tmp_name)
        try:
            with dest_tmp.open("wb") as fh:
                plistlib.dump(modified, fh, fmt=plistlib.FMT_XML, sort_keys=False)
                fh.flush()
                os.fsync(fh.fileno())
            dest_validation = _validate(dest_tmp)
            report["validation"] = dest_validation
            backup_path = _unique_backup_path(bdir, config_path)
            shutil.copy2(config_path, backup_path)
            rollback_path = _write_rollback_script(bdir, target_path, backup_path, mask)
            src_stat = config_path.stat()
            os.chmod(dest_tmp, stat.S_IMODE(src_stat.st_mode))
            if os.geteuid() == 0:
                try:
                    os.chown(dest_tmp, src_stat.st_uid, src_stat.st_gid)
                except OSError:
                    pass
            os.replace(dest_tmp, target_path)
            report["applied"] = True
            report["backup"] = str(backup_path)
            report["rollback_script"] = str(rollback_path)
            report["backup_sha256"] = hashlib.sha256(backup_path.read_bytes()).hexdigest()
        finally:
            if dest_tmp.exists():
                try:
                    dest_tmp.unlink()
                except OSError:
                    pass
        return report
    finally:
        shutil.rmtree(staged_dir, ignore_errors=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Reversible minimal-SIP (0x803/0x843) OpenCore config trial tool "
                    "(dry-run by default; zero live mutations without --apply).")
    parser.add_argument("--target", required=True, help="0x803, 0x843, or 0x87f")
    parser.add_argument("--config", required=True, help="path to OpenCore config.plist")
    parser.add_argument("--backup-dir", default=None, help="directory for timestamped backup "
                        "and generated rollback-sip-087f.sh (default: config's directory)")
    parser.add_argument("--config-out", default=None,
                        help="optional destination config path for --apply (default: --config)")
    parser.add_argument("--apply", dest="apply", action="store_true",
                        help="actually edit the config file (default: dry-run)")
    parser.add_argument("--dry-run", dest="apply", action="store_false",
                        help="validate and report only (default)")
    parser.add_argument("--json", action="store_true", help="emit machine-readable JSON")
    parser.set_defaults(apply=False)
    args = parser.parse_args(argv)
    try:
        mask = normalize_mask(args.target)
        report = run_trial(Path(args.config), mask, apply=bool(args.apply),
                           backup_dir=Path(args.backup_dir) if args.backup_dir else None,
                           config_out=Path(args.config_out) if args.config_out else None)
    except TrialError as exc:
        if args.json:
            print(json.dumps({"ok": False, "error": str(exc)}, sort_keys=True))
        else:
            print("ERROR: %s" % exc, file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(report, sort_keys=True, indent=2))
    else:
        print("%s: config=%s target=%s (%s) bytes=%s base64=%s" % (
            "APPLIED" if report["applied"] else "DRY-RUN",
            report["config"], report["target_mask"], report["target"],
            report["expected_bytes"], report["expected_base64"]))
        print("  current: %s bytes=%s base64=%s" % (
            report["current_mask"], report["current_bytes"], report["current_base64"]))
        print("  boot-args unchanged: %s sha256=%s" % (
            report["boot_args_unchanged"], report["boot_args_sha256"]))
        print("  NVRAM.Delete entry: %s" % report["nvram_delete_entry"])
        val = report["validation"]
        print("  plutil -lint: rc=%d" % val["plutil"]["returncode"])
        if val.get("ocvalidate", {}).get("present") is False:
            print("  ocvalidate: not present (skipped)")
        elif val.get("ocvalidate"):
            print("  ocvalidate: rc=%d" % val["ocvalidate"]["returncode"])
        if report["applied"]:
            print("  backup: %s" % report["backup"])
            print("  rollback: %s" % report["rollback_script"])
        else:
            print("  dry-run only; pass --apply to modify %s" % report["config"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
