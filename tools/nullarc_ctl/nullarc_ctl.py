#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unified NullArc Operations CLI (`nullarc-ctl`).

Subcommands:
  Read-only:
    doctor              Full live stack health check (exit 0 healthy, 1 failure)
    ota-check           macOS OTA readiness & post-OTA drift diagnosis
    diag                Privacy-scrubbed diagnostic bundle (Markdown or JSON)

  Mutating (strictly --dry-run by default; require explicit --apply):
    reseal              Recompute & atomically seal boot_args_sha256 in startup configs
    trust-sync          Sync NMTrustList.kext CDHashes + AuxKC 5-kext guard
    swap                Atomic renamex_np(RENAME_SWAP) driver bundle / dylib swap
    rollback            Atomic renamex_np(RENAME_SWAP) rollback from swap backup
    unpatch             Pre-OTA snapshot & clean preparation (OCLP-style)
    repatch             Post-OTA one-shot restore, trust-sync, AuxKC & verify
    install             Verified release tarball installer (MANIFEST SHA-256 + codesign)
    daemon-consolidate  Consolidate 4 LaunchDaemons into local.nullarc.boot + local.nullarc.conf
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from typing import Sequence

if __package__ in (None, ""):
    _parent = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if _parent not in sys.path:
        sys.path.insert(0, _parent)

from nullarc_ctl import __version__
from nullarc_ctl import common
from nullarc_ctl import inspect_ops
from nullarc_ctl import lifecycle_ops
from nullarc_ctl import mutate_ops


def _add_common_flags(p: argparse.ArgumentParser, *, mutating: bool = False) -> None:
    p.add_argument("--root", default="", metavar="DIR",
                   help="remap system paths under DIR (offline / fake-root testing)")
    p.add_argument("--json", action="store_true", help="emit machine-readable JSON output")
    if mutating:
        grp = p.add_mutually_exclusive_group()
        grp.add_argument("--dry-run", dest="apply", action="store_false", default=False,
                         help="validate and show plan without mutating disk (default)")
        grp.add_argument("--apply", dest="apply", action="store_true", default=False,
                         help="explicitly apply changes on disk")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="nullarc-ctl",
        description="Unified NullArc operations, diagnostics, OTA lifecycle, and atomic swap CLI.",
    )
    parser.add_argument("--version", action="version", version=f"nullarc-ctl {__version__}")
    sub = parser.add_subparsers(dest="command", required=True)

    # Read-only commands
    p_doc = sub.add_parser("doctor", help="100%% read-only live stack health check")
    _add_common_flags(p_doc)

    p_ota = sub.add_parser("ota-check", help="100%% read-only macOS OTA readiness & drift check")
    _add_common_flags(p_ota)

    p_diag = sub.add_parser("diag", help="100%% read-only privacy-scrubbed diagnostic bundle")
    _add_common_flags(p_diag)
    p_diag.add_argument("--out", metavar="PATH", help="write diagnostic bundle to PATH")
    p_diag.add_argument("--format", choices=("markdown", "json"), default="markdown",
                        help="bundle format (default: markdown; auto-json if --out ends in .json)")

    # Mutating commands (strict --dry-run default)
    p_reseal = sub.add_parser("reseal", help="recompute & seal boot_args_sha256 in startup configs")
    _add_common_flags(p_reseal, mutating=True)
    p_reseal.add_argument("--boot-args", metavar="STR",
                          help="boot-args string to seal (default: read live nvram/sysctl)")
    p_reseal.add_argument("--config", action="append", metavar="PATH",
                          help="startup-config JSON path (repeatable; defaults to m2 + trial)")

    p_trust = sub.add_parser("trust-sync", help="sync NMTrustList.kext CDHashes + AuxKC 5-kext guard")
    _add_common_flags(p_trust, mutating=True)
    p_trust.add_argument("--stage-dir", metavar="DIR",
                         help="staged PhxGPU tree (default: live CoreTypes/PhxGPU)")
    p_trust.add_argument("--extra-binary", action="append", default=[], metavar="PATH",
                         help="additional signed Mach-O binary to allow-list (repeatable)")
    p_trust.add_argument("--no-auxkc", action="store_true",
                         help="skip AuxKC rebuild step (only compute/emit NMTrustList.kext)")

    p_swap = sub.add_parser("swap", help="atomic renamex_np(RENAME_SWAP) bundle/dylib replacement")
    _add_common_flags(p_swap, mutating=True)
    p_swap.add_argument("--bundle", metavar="DIR", help="staged signed NVMTLDriver.bundle")
    p_swap.add_argument("--dylib", action="append", default=[], metavar="PATH",
                        help="staged signed dylib for nvmtl/ (repeatable)")
    p_swap.add_argument("--backup-dir", required=True, metavar="DIR",
                        help="directory to store displaced backup + swap-manifest.json")
    p_swap.add_argument("--skip-live-checks", action="store_true",
                        help="skip live WindowServer/fault pre/post-flight (offline fake-root testing)")
    p_swap.add_argument("--allow-unlisted-cdhash", action="store_true",
                        help="allow swapping a binary before trust-sync updates NMTrustList.kext")

    p_rb = sub.add_parser("rollback", help="atomic renamex_np(RENAME_SWAP) rollback from backup-dir")
    _add_common_flags(p_rb, mutating=True)
    p_rb.add_argument("--backup-dir", required=True, metavar="DIR",
                      help="backup directory created by `nullarc-ctl swap`")
    p_rb.add_argument("--skip-live-checks", action="store_true",
                      help="skip live WindowServer/fault pre/post-flight (offline fake-root testing)")

    p_unpatch = sub.add_parser("unpatch", help="OCLP-style pre-OTA snapshot & clean preparation")
    _add_common_flags(p_unpatch, mutating=True)
    p_unpatch.add_argument("--backup-dir", required=True, metavar="DIR",
                           help="destination directory for pre-OTA snapshot + manifest")
    p_unpatch.add_argument("--park", action="store_true",
                           help="write pre-OTA kill switches (/Users/Shared/gpu/phx-off, phxboot-off)")
    p_unpatch.add_argument("--reseal-boot-args", metavar="STR",
                           help="optional new boot-args string to reseal into startup configs")

    p_repatch = sub.add_parser("repatch", help="OCLP-style post-OTA restore, trust-sync, AuxKC & verify")
    _add_common_flags(p_repatch, mutating=True)
    p_repatch.add_argument("--release-dir", required=True, metavar="DIR",
                           help="release directory containing PhxGPU/NVMTLDriver.bundle & nvmtl/")
    p_repatch.add_argument("--boot-args", metavar="STR",
                           help="optional boot-args string to reseal into startup configs")
    p_repatch.add_argument("--no-auxkc", action="store_true",
                           help="skip AuxKC rebuild step")

    p_inst = sub.add_parser("install", help="verified release tarball installer (MANIFEST SHA-256 + codesign)")
    _add_common_flags(p_inst, mutating=True)
    p_inst.add_argument("--release-tarball", required=True, metavar="PATH",
                        help="path to NullArc release tarball containing MANIFEST + PhxGPU tree")
    p_inst.add_argument("--boot-args", metavar="STR",
                        help="optional boot-args string to reseal into startup configs")
    p_inst.add_argument("--no-auxkc", action="store_true",
                        help="skip AuxKC rebuild step")

    p_dc = sub.add_parser("daemon-consolidate",
                          help="consolidate 4 LaunchDaemons into local.nullarc.boot + local.nullarc.conf")
    _add_common_flags(p_dc, mutating=True)
    p_dc.add_argument("--backup-dir", metavar="DIR",
                      help="directory to back up legacy LaunchDaemon plists for rollback")

    return parser


def _print_result(data: dict, as_json: bool, text_renderer=None) -> None:
    if as_json:
        print(json.dumps(data, indent=2, sort_keys=True))
    elif text_renderer is not None:
        print(text_renderer(data))
    else:
        print(json.dumps(data, indent=2, sort_keys=True))


def main(argv: Sequence[str] | None = None, *, runner: common.CommandRunner | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    cmd_runner = runner if runner is not None else common.CommandRunner(root=args.root)
    color = common.use_color()

    try:
        if args.command == "doctor":
            rep = inspect_ops.run_doctor(cmd_runner)
            _print_result(rep, args.json, lambda d: inspect_ops.format_doctor_text(d, color=color))
            return 0 if rep["healthy"] else 1

        if args.command == "ota-check":
            rep = inspect_ops.run_ota_check(cmd_runner)
            _print_result(rep, args.json, lambda d: inspect_ops.format_ota_check_text(d, color=color))
            return 0 if rep["ota_ready"] else 1

        if args.command == "diag":
            rep = inspect_ops.run_diag(cmd_runner, out_path=args.out, fmt=args.format)
            if args.json:
                out_meta = {k: v for k, v in rep.items() if k not in ("content", "bundle")}
                if not args.out:
                    out_meta["bundle"] = rep["bundle"]
                print(json.dumps(out_meta, indent=2, sort_keys=True))
            elif args.out:
                print(f"wrote sanitized {rep['format']} diagnostic bundle to {args.out} ({rep['bytes']} bytes)")
            else:
                print(rep["content"], end="")
            return 0

        dry_run = not getattr(args, "apply", False)

        if args.command == "reseal":
            rep = mutate_ops.run_reseal(
                cmd_runner,
                boot_args=args.boot_args,
                configs=args.config,
                dry_run=dry_run,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

        if args.command == "trust-sync":
            rep = mutate_ops.run_trust_sync(
                cmd_runner,
                stage_dir=args.stage_dir,
                extra_binaries=args.extra_binary,
                rebuild_auxkc=not args.no_auxkc,
                dry_run=dry_run,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

        if args.command == "swap":
            rep = mutate_ops.run_swap(
                cmd_runner,
                bundle=args.bundle,
                dylibs=args.dylib,
                backup_dir=args.backup_dir,
                dry_run=dry_run,
                skip_live_checks=args.skip_live_checks,
                allow_unlisted_cdhash=args.allow_unlisted_cdhash,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

        if args.command == "rollback":
            rep = mutate_ops.run_rollback(
                cmd_runner,
                backup_dir=args.backup_dir,
                dry_run=dry_run,
                skip_live_checks=args.skip_live_checks,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

        if args.command == "unpatch":
            rep = lifecycle_ops.run_unpatch(
                cmd_runner,
                backup_dir=args.backup_dir,
                park_kill_switches=args.park,
                reseal_boot_args=args.reseal_boot_args,
                dry_run=dry_run,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

        if args.command == "repatch":
            rep = lifecycle_ops.run_repatch(
                cmd_runner,
                release_dir=args.release_dir,
                reseal_boot_args=args.boot_args,
                rebuild_auxkc=not args.no_auxkc,
                dry_run=dry_run,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

        if args.command == "install":
            rep = lifecycle_ops.run_install(
                cmd_runner,
                release_tarball=args.release_tarball,
                reseal_boot_args=args.boot_args,
                rebuild_auxkc=not args.no_auxkc,
                dry_run=dry_run,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

        if args.command == "daemon-consolidate":
            rep = lifecycle_ops.run_daemon_consolidate(
                cmd_runner,
                backup_dir=args.backup_dir,
                dry_run=dry_run,
            )
            _print_result(rep, args.json, _format_generic_plan)
            return 0

    except (common.OpsError, OSError, ValueError) as exc:
        if args.json:
            print(json.dumps({"error": str(exc), "command": args.command}, indent=2), file=sys.stderr)
        else:
            print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    return 2


def _format_generic_plan(rep: dict) -> str:
    mode = "DRY-RUN (no mutations)" if rep.get("dry_run") else "APPLIED"
    header = f"nullarc-ctl {rep.get('command')} [{mode}]"
    body = {k: v for k, v in rep.items() if k not in ("conf_preview", "plist_preview")}
    return header + "\n" + json.dumps(body, indent=2, sort_keys=True)


if __name__ == "__main__":
    sys.exit(main())
