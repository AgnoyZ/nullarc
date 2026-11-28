#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Install, roll back and check the build34 VCN power candidate on the EFI, one reviewed step at a time.

The kernel is OpenCore-injected from the EFI, so the candidate replaces one executable,
OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup, there. Every step checks the exact SHA-256 of what it is
about to touch and refuses on any surprise: the EFI must hold the accepted R1b image (0414c221...) to install,
and the candidate (a352ae4e...) to roll back. Nothing here restarts, mounts the EFI, opens PhxBringup, loads
a kext or sends an SMU message.

  check      read-only: which image is installed, and is the bundle otherwise whole
  install    copy the current bundle to EFI/OC/PhxBringup-R1b-backup-<date>, then replace the one executable
  rollback   put the executable back from that backup
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from build34_vcn_power_candidate import ACCEPTED_R1B_BINARY, EXE

KEXT = Path("EFI/OC/Kexts/PhxBringup.kext")
PLIST = "Contents/Info.plist"
SEAL = "Contents/_CodeSignature/CodeResources"
CONTROL_PLIST_SHA = "aaeef27a947e0a2a70b358628ff21216a5edaf0a5d65f32651f8654cef654af7"
CANDIDATE_BINARY = "a352ae4e2caf30cf4c118b4b0916cc527e3b459d6bedbbd47a729bb5626d88f8"
NAMES = {ACCEPTED_R1B_BINARY: "accepted R1b", CANDIDATE_BINARY: "VCN power candidate"}
BACKUP_PREFIX = "EFI/OC/PhxBringup-R1b-backup-"


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def find_efi():
    """The mount point of a mounted EFI system partition that carries this build's OpenCore tree, or None.
    The ESP is never mounted here: mounting it is a separate, explicit step."""
    found = []
    for v in sorted(Path("/Volumes").iterdir()):
        if (v / "EFI/OC/OpenCore.efi").is_file() and (v / KEXT / EXE).is_file():
            found.append(v)
    if len(found) > 1:
        raise SystemExit("more than one mounted volume carries an OpenCore EFI tree: %s" % ", ".join(map(str, found)))
    return found[0] if found else None


def bundle_state(efi):
    """Which image is installed and whether the bundle holds exactly the three reviewed files."""
    kext = efi / KEXT
    files = {str(p.relative_to(kext)): sha(p) for p in sorted(kext.rglob("*")) if p.is_file()}
    links = [str(p.relative_to(kext)) for p in kext.rglob("*") if p.is_symlink()]
    whole = (not links and sorted(files) == sorted([EXE, PLIST, SEAL]) and files.get(PLIST) == CONTROL_PLIST_SHA)
    digest = files.get(EXE)
    return {"efi": str(efi), "executable_sha256": digest, "image": NAMES.get(digest, "UNKNOWN") if whole else "UNKNOWN",
            "bundle_whole": whole, "files": sorted(files), "symlinks": links}


def backup_dir(efi):
    found = sorted(efi.glob(BACKUP_PREFIX + "*"))
    if len(found) > 1:
        raise SystemExit("more than one backup on the EFI: %s" % ", ".join(str(p.name) for p in found))
    return found[0] if found else None


def require_root():
    if os.geteuid() != 0:
        raise SystemExit("this tool must run as root: the EFI files are root-owned")


def replace_executable(target, source, expected_before, expected_after):
    """Replace one file atomically: write a sibling, fsync, then rename over the target."""
    if sha(target) != expected_before:
        raise SystemExit("%s is not the expected image (0x%s); nothing was written"
                         % (target, sha(target)[:16]))
    if sha(source) != expected_after:
        raise SystemExit("%s is not the expected image (0x%s); nothing was written" % (source, sha(source)[:16]))
    st = target.stat()
    fd, tmp = tempfile.mkstemp(dir=str(target.parent), prefix=".PhxBringup-")
    try:
        with os.fdopen(fd, "wb") as out, open(source, "rb") as inp:
            shutil.copyfileobj(inp, out)
            out.flush()
            os.fsync(out.fileno())
        os.chmod(tmp, stat.S_IMODE(st.st_mode))
        os.chown(tmp, st.st_uid, st.st_gid)
        if sha(tmp) != expected_after:
            raise SystemExit("the staged copy does not read back as the expected image; nothing was written")
        os.replace(tmp, target)
    except BaseException:
        if os.path.exists(tmp):
            os.unlink(tmp)
        raise
    dfd = os.open(str(target.parent), os.O_RDONLY)
    try:
        os.fsync(dfd)
    finally:
        os.close(dfd)

def cmd_check(efi):
    state = bundle_state(efi)
    state["backup"] = str(backup_dir(efi).relative_to(efi)) if backup_dir(efi) else None
    print(json.dumps(state, indent=1))
    return 0 if state["bundle_whole"] and state["image"] != "UNKNOWN" else 3


def cmd_install(efi, candidate):
    state = bundle_state(efi)
    if not state["bundle_whole"] or state["image"] != "accepted R1b":
        raise SystemExit("the EFI does not hold the whole accepted R1b bundle (%s); nothing was written" % state["image"])
    if backup_dir(efi):
        raise SystemExit("a backup already exists on the EFI (%s); roll back or remove it first" % backup_dir(efi))
    if sha(candidate) != CANDIDATE_BINARY:
        raise SystemExit("%s is not the VCN power candidate" % candidate)
    backup = efi / (BACKUP_PREFIX + time.strftime("%Y%m%d-%H%M%S"))
    shutil.copytree(efi / KEXT, backup)
    if sha(backup / EXE) != ACCEPTED_R1B_BINARY or not os.access(backup, os.R_OK):
        raise SystemExit("the backup does not read back as the accepted image; nothing was installed")
    replace_executable(efi / KEXT / EXE, candidate, ACCEPTED_R1B_BINARY, CANDIDATE_BINARY)
    after = bundle_state(efi)
    print(json.dumps({"installed": after, "backup": str(backup.relative_to(efi)),
                      "loaded": False, "restart_requested_by_this_tool": False}, indent=1))
    return 0 if after["image"] == "VCN power candidate" and after["bundle_whole"] else 3


def cmd_rollback(efi):
    backup = backup_dir(efi)
    if not backup:
        raise SystemExit("no backup on the EFI; nothing to roll back to")
    state = bundle_state(efi)
    if not state["bundle_whole"] or state["image"] != "VCN power candidate":
        raise SystemExit("the installed image is not the candidate (%s); nothing was written" % state["image"])
    if sha(backup / EXE) != ACCEPTED_R1B_BINARY:
        raise SystemExit("the backup is not the accepted R1b image; nothing was written")
    replace_executable(efi / KEXT / EXE, backup / EXE, CANDIDATE_BINARY, ACCEPTED_R1B_BINARY)
    after = bundle_state(efi)
    print(json.dumps({"rolled_back": after, "restart_requested_by_this_tool": False}, indent=1))
    return 0 if after["image"] == "accepted R1b" and after["bundle_whole"] else 3




def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("check", "install", "rollback"))
    parser.add_argument("--efi", type=Path, help="the mounted ESP (default: the one volume carrying an OpenCore tree)")
    parser.add_argument("--candidate", type=Path, help="the candidate bundle's executable, for install")
    args = parser.parse_args()
    if args.command == "install" and not args.candidate:
        parser.error("install needs --candidate <PhxBringup.kext/Contents/MacOS/PhxBringup>")
    efi = args.efi.resolve() if args.efi else find_efi()
    if efi is None or not (efi / KEXT / EXE).is_file():
        raise SystemExit("no mounted EFI with OC/Kexts/PhxBringup.kext found; mount the ESP first (not done here)")
    if args.command != "check":
        require_root()
    return {"check": lambda: cmd_check(efi), "install": lambda: cmd_install(efi, args.candidate),
            "rollback": lambda: cmd_rollback(efi)}[args.command]()


if __name__ == "__main__":
    sys.exit(main())
