#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Command line entry point for the nullarc unified installer toolkit.

Examples::

    sudo tools/nullarc-ctl.sh audit
    sudo tools/nullarc-ctl.sh audit --json
    sudo tools/nullarc-ctl.sh install --dry-run --stage-dir /path/to/release
    sudo tools/nullarc-ctl.sh install --stage-dir /path/to/release --component nvmtl,nvrm-conf
    sudo tools/nullarc-ctl.sh rollback --backup /private/var/db/nullarc-installer/<stamp>
    sudo tools/nullarc-ctl.sh uninstall

Every mutating system command can be replaced through ``KMUTIL_BIN``,
``CODESIGN_BIN``, ``CSRUTIL_BIN``, ``DISKUTIL_BIN``, ``OCVALIDATE_BIN``,
``LAUNCHCTL_BIN`` and ``PLUTIL_BIN``; every live path can be remapped with
``--root`` so the whole tool runs against a temporary fake root offline.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys

from nullarc_lib import __version__
from nullarc_lib import audit as audit_mod
from nullarc_lib import install as install_mod
from nullarc_lib import model
from nullarc_lib import ota as ota_mod
from nullarc_lib.manifest import RollbackError, load_manifest, validate_shell_script


def _root(value: str) -> str:
    if value in ("", "/"):
        return ""
    return os.path.abspath(value)


def _backup_root(args, root: str) -> str:
    if getattr(args, "backup_root", None):
        return os.path.abspath(args.backup_root)
    return model.rooted(root, model.PKG_ROOT)


def _components(args, *, for_uninstall: bool) -> list[str]:
    try:
        return model.parse_components(getattr(args, "component", None), for_uninstall=for_uninstall)
    except ValueError as exc:
        raise SystemExit("ERROR: %s" % exc)


def _common(parser: argparse.ArgumentParser, *, json_flag: bool = False) -> None:
    parser.add_argument("--root", default="", metavar="DIR",
                        help="map every live path under DIR (offline/fake-root testing)")
    parser.add_argument("--dry-run", action="store_true",
                        help="validate and print the plan; never change anything")
    parser.add_argument("--verbose", "-v", action="store_true")
    parser.add_argument("--backup-root", metavar="DIR",
                        help="where timestamped backup/rollback directories are created")
    if json_flag:
        parser.add_argument("--json", action="store_true", help="machine-readable output")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="nullarc-ctl",
        description="Unified nullarc install, audit, upgrade, uninstall and rollback toolkit.")
    parser.add_argument("--version", action="version", version="nullarc-ctl " + __version__)
    sub = parser.add_subparsers(dest="command", required=True)

    ap = sub.add_parser("audit", help="100%% read-only system inventory")
    _common(ap, json_flag=True)

    for name in ("install", "upgrade"):
        ip = sub.add_parser(name, help="install or upgrade components")
        _common(ip)
        ip.add_argument("--component", action="append", metavar="LIST",
                        help="all|nvmtl|nvrm-conf|phxaccel|phxbringup-efi|daemons "
                             "(comma separated; repeatable)")
        ip.add_argument("--stage-dir", default=".", metavar="DIR",
                        help="release/staging directory (default: current directory)")
        ip.add_argument("--efi-device", default="disk0s1", metavar="DEV",
                        help="EFI partition device for the OpenCore kext (default: disk0s1)")
        ip.add_argument("--efi-mount", metavar="DIR", help="use an already-mounted EFI at DIR")
        ip.add_argument("--no-ocvalidate", action="store_true",
                        help="do not require/run ocvalidate for the EFI kext")

    rp = sub.add_parser("rollback", help="restore every component from a backup manifest")
    _common(rp)
    rp.add_argument("--backup", required=True, metavar="DIR",
                    help="backup directory containing manifest.json and rollback.sh")

    up = sub.add_parser("uninstall", help="remove only nullarc components")
    _common(up)
    up.add_argument("--component", action="append", metavar="LIST",
                    help="all|nvmtl|nvrm-conf|nmtrust-list|phxaccel|daemons "
                         "(EFI kexts are opt-in)")
    up.add_argument("--stage-dir", default=".", metavar="DIR")
    up.add_argument("--efi-device", default="disk0s1", metavar="DEV")
    up.add_argument("--efi-mount", metavar="DIR")

    rp = sub.add_parser("restore-phxgpu",
                        help="restore PhxGPU from the verified OTA snapshot after a macOS update")
    _common(rp, json_flag=True)
    rp.add_argument("--check-only", action="store_true",
                    help="report whether PhxGPU is missing/incomplete; never change anything")

    return parser


def _runner(args, root: str) -> model.Runner:
    return model.Runner(root, dry_run=getattr(args, "dry_run", False),
                        verbose=getattr(args, "verbose", False))


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    root = _root(args.root)

    try:
        if args.command == "audit":
            data = audit_mod.collect_audit(root, _runner(args, root))
            if args.json:
                print(audit_mod.audit_json(data))
            else:
                print(audit_mod.render_text(data))
            return 0

        if args.command in ("install", "upgrade"):
            ctx = install_mod.Context(
                root=root, runner=_runner(args, root),
                stage_dir=os.path.abspath(args.stage_dir),
                backup_root=_backup_root(args, root),
                dry_run=args.dry_run, verbose=args.verbose,
                efi_device=args.efi_device, efi_mount=args.efi_mount,
                require_ocvalidate=not args.no_ocvalidate)
            install_mod.install(ctx, _components(args, for_uninstall=False))
            return 0

        if args.command == "uninstall":
            for_uninstall = True
            ctx = install_mod.Context(
                root=root, runner=_runner(args, root),
                stage_dir=os.path.abspath(args.stage_dir),
                backup_root=_backup_root(args, root),
                dry_run=args.dry_run, verbose=args.verbose,
                efi_device=args.efi_device, efi_mount=args.efi_mount)
            install_mod.uninstall(ctx, _components(args, for_uninstall=for_uninstall))
            return 0

        if args.command == "rollback":
            backup_dir = os.path.abspath(args.backup)
            manifest = load_manifest(backup_dir)
            recorded = _root(manifest.root)
            if root and root != recorded:
                print("ERROR: --root %s does not match the manifest root %s" % (root, recorded),
                      file=sys.stderr)
                return 1
            script = os.path.join(backup_dir, "rollback.sh")
            if not os.path.isfile(script):
                print("ERROR: %s has no rollback.sh" % backup_dir, file=sys.stderr)
                return 1
            try:
                validate_shell_script(script)
            except RollbackError as exc:
                print("ERROR: %s" % exc, file=sys.stderr)
                return 1
            ctx = install_mod.Context(
                root=recorded, runner=_runner(args, recorded), backup_root=backup_dir,
                dry_run=args.dry_run, verbose=args.verbose)
            install_mod.rollback(ctx, backup_dir)
            return 0

        if args.command == "restore-phxgpu":
            ctx = install_mod.Context(
                root=root, runner=_runner(args, root),
                backup_root=_backup_root(args, root),
                dry_run=args.dry_run, verbose=args.verbose)
            report = ota_mod.restore(ctx, check_only=args.check_only, dry_run=args.dry_run)
            if args.json:
                print(ota_mod.report_json(report))
            else:
                print(ota_mod.format_text(report))
            return 0 if report.get("status") in ("healthy", "restored",
                                                 "would-restore", "needs-restore") else 1
    except (install_mod.InstallError, model.ToolError, RollbackError, ota_mod.OtaError,
            OSError) as exc:
        print("ERROR: %s" % exc, file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    sys.exit(main())
