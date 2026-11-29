#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Install, roll back and check the build34 UMA+Telemetry+VCN-Power candidate on the EFI.

The live Mac currently boots the build34 UMA 4 GiB + Telemetry PhxBringup image
(UUID EB0D3DEE-DFF8-3262-8A13-E96EC0A59370, sha256 46c64e82...). This tool swaps only
OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup to the matching UMA+Telemetry+VCN-Power
candidate (UUID 9A5954A6-46FA-34E3-A2EC-4A6A51C8CC44, sha256 eab439dd...) whose sole machine-code
delta is two allow-list bits (PowerDownVcn 0x06, PowerUpVcn 0x07) inside doDbgSmu, keeping full
4 GiB UMA and GPU telemetry intact.

Subprocess-free: never mounts the EFI, restarts, opens PhxBringup, loads a kext, or sends SMU
messages. Every step verifies exact SHA-256 digests before writing and refuses on any surprise.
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

KEXT = Path("EFI/OC/Kexts/PhxBringup.kext")
EXE = "Contents/MacOS/PhxBringup"
PLIST = "Contents/Info.plist"
SEAL = "Contents/_CodeSignature/CodeResources"

UMA_CONTROL_BINARY = "46c64e822ed536af58c37028c251dfda82eab86519de9cc2fc51606d946e9e97"
UMA_VCN_CANDIDATE_BINARY = "eab439dd6fa0ff9d021354ab3bcbbef6853dfd58f895d6157f687c474dd17bb4"
ALLOWED_PLISTS = {
    "05d17cf6d755730497021298d4f57153066d4d64228fdcf28e358b61a82375a5",  # multi-PCI build34 Info.plist
    "aaeef27a947e0a2a70b358628ff21216a5edaf0a5d65f32651f8654cef654af7",  # 0x19001002-restricted Info.plist
}
NAMES = {
    UMA_CONTROL_BINARY: "UMA+Telemetry control",
    UMA_VCN_CANDIDATE_BINARY: "UMA+Telemetry+VCN-Power candidate",
}
BACKUP_PREFIX = "EFI/OC/PhxBringup-UMA-backup-"


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def find_efi():
    found = []
    for vol in sorted(Path("/Volumes").iterdir()):
        if (vol / "EFI/OC/OpenCore.efi").is_file() and (vol / KEXT / EXE).is_file():
            found.append(vol)
    if len(found) > 1:
        raise SystemExit("more than one mounted volume carries an OpenCore EFI tree: %s" % ", ".join(map(str, found)))
    return found[0] if found else None


def bundle_state(efi):
    kext = efi / KEXT
    files = {str(p.relative_to(kext)): sha(p) for p in sorted(kext.rglob("*")) if p.is_file()}
    links = [str(p.relative_to(kext)) for p in kext.rglob("*") if p.is_symlink()]
    whole = (not links and sorted(files) == sorted([EXE, PLIST, SEAL]) and files.get(PLIST) in ALLOWED_PLISTS)
    digest = files.get(EXE)
    return {
        "efi": str(efi),
        "executable_sha256": digest,
        "plist_sha256": files.get(PLIST),
        "image": NAMES.get(digest, "UNKNOWN") if whole else "UNKNOWN",
        "bundle_whole": whole,
        "files": sorted(files),
        "symlinks": links,
    }


def backup_dir(efi):
    found = sorted(efi.glob(BACKUP_PREFIX + "*"))
    if len(found) > 1:
        raise SystemExit("more than one UMA backup on the EFI: %s" % ", ".join(str(p.name) for p in found))
    return found[0] if found else None


def require_root():
    if os.geteuid() != 0:
        raise SystemExit("this tool must run as root: the EFI files are root-owned")


def replace_executable(target, source, expected_before, expected_after):
    if sha(target) != expected_before:
        raise SystemExit("%s is not the expected image (0x%s); nothing was written" % (target, sha(target)[:16]))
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
    bdir = backup_dir(efi)
    state["backup"] = str(bdir.relative_to(efi)) if bdir else None
    print(json.dumps(state, indent=1))
    return 0 if state["bundle_whole"] and state["image"] != "UNKNOWN" else 3


def cmd_install(efi, candidate):
    state = bundle_state(efi)
    if not state["bundle_whole"] or state["image"] != "UMA+Telemetry control":
        raise SystemExit("the EFI does not hold the whole UMA+Telemetry control bundle (%s); nothing was written"
                         % state["image"])
    if backup_dir(efi):
        raise SystemExit("a UMA backup already exists on the EFI (%s); roll back or remove it first" % backup_dir(efi))
    if sha(candidate) != UMA_VCN_CANDIDATE_BINARY:
        raise SystemExit("%s is not the UMA+Telemetry+VCN-Power candidate" % candidate)
    backup = efi / (BACKUP_PREFIX + time.strftime("%Y%m%d-%H%M%S"))
    shutil.copytree(efi / KEXT, backup)
    if sha(backup / EXE) != UMA_CONTROL_BINARY or not os.access(backup, os.R_OK):
        raise SystemExit("the backup does not read back as the UMA+Telemetry control; nothing was installed")
    replace_executable(efi / KEXT / EXE, candidate, UMA_CONTROL_BINARY, UMA_VCN_CANDIDATE_BINARY)
    after = bundle_state(efi)
    print(json.dumps({
        "installed": after,
        "backup": str(backup.relative_to(efi)),
        "loaded": False,
        "restart_requested_by_this_tool": False,
    }, indent=1))
    return 0 if after["image"] == "UMA+Telemetry+VCN-Power candidate" and after["bundle_whole"] else 3


def cmd_rollback(efi):
    backup = backup_dir(efi)
    if not backup:
        raise SystemExit("no UMA backup on the EFI; nothing to roll back to")
    state = bundle_state(efi)
    if not state["bundle_whole"] or state["image"] != "UMA+Telemetry+VCN-Power candidate":
        raise SystemExit("the installed image is not the UMA+Telemetry+VCN-Power candidate (%s); nothing was written"
                         % state["image"])
    if sha(backup / EXE) != UMA_CONTROL_BINARY:
        raise SystemExit("the backup is not the UMA+Telemetry control image; nothing was written")
    replace_executable(efi / KEXT / EXE, backup / EXE, UMA_VCN_CANDIDATE_BINARY, UMA_CONTROL_BINARY)
    after = bundle_state(efi)
    print(json.dumps({"rolled_back": after, "restart_requested_by_this_tool": False}, indent=1))
    return 0 if after["image"] == "UMA+Telemetry control" and after["bundle_whole"] else 3


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("check", "install", "rollback"))
    parser.add_argument("--efi", type=Path, help="mounted ESP path (default: auto-detect single OpenCore volume)")
    parser.add_argument("--candidate", type=Path, help="candidate PhxBringup executable path (for install)")
    args = parser.parse_args()
    if args.command == "install" and not args.candidate:
        parser.error("install needs --candidate <PhxBringup.kext/Contents/MacOS/PhxBringup>")
    efi = args.efi.resolve() if args.efi else find_efi()
    if efi is None or not (efi / KEXT / EXE).is_file():
        raise SystemExit("no mounted EFI with OC/Kexts/PhxBringup.kext found; mount the ESP first")
    if args.command != "check":
        require_root()
    return {
        "check": lambda: cmd_check(efi),
        "install": lambda: cmd_install(efi, args.candidate),
        "rollback": lambda: cmd_rollback(efi),
    }[args.command]()


if __name__ == "__main__":
    sys.exit(main())
