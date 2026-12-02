#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Stage the reviewable PhxBringup v2 startup package; never install, load or run GPU work.

The package is the same-source bring-up the live build-36 acceptance proved (pinned upstream 34 tools with
the two-build layout admission patch), the explicit startup runner with its pseudo-environment tests, the
v2 startup documentation, the rollback dry run and either an ad-hoc signed kext candidate built by the
repository's own reproducible recipe or that recipe verbatim when no reviewed MacKernelSDK is supplied.

Every file is hashed into manifest.json. The tool refuses to overwrite a previous package, records whether
the worktree was clean, and states explicitly that it performed no hardware, EFI, NVRAM or launchd action.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
TOOL = "phx-v2-startup-stage/1"
UPSTREAM_COMMIT = "9dd76b604fca5e0125bd3caa5723df0f611ff27f"
TOOLS_BUILD = ROOT / "tools/upstream34_layout/build.py"
STARTUP = ROOT / "tools/phx_v2_startup.py"
STARTUP_TEST = ROOT / "tests/test_phx_v2_startup.py"
DOC = ROOT / "docs/V2-STARTUP.md"

STARTUP_CONFIG = {
    "version": 1,
    "expect_build": None,          # explicitly admits the stable build 34 and the v2 build 36
    "hidpi": "explicit",           # the phxfbhires boot-arg, or a resealed contract (see the docs)
    "sealed_contract": None,
    "claim": True,
    "journal": "/var/db/phx-v2-startup",
    "mesboot": "/Users/Shared/gpu/phxctl/mesboot",
    "phxctl": "/Users/Shared/gpu/phxctl/phxctl",
    "full_sh": "/Users/Shared/gpu/full.sh",
    "home": "/Users/Shared",
    "poll_s": 0.25,
    "timeouts": {"service_s": 60, "bringup_s": 300, "pm_s": 90, "claim_s": 20},
}

LAUNCHD_TEMPLATE = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<!-- Owner-supervised template. Installing it is an owner action, outside this package's staging. -->
<plist version="1.0">
<dict>
    <key>Label</key><string>local.phxv2startup</string>
    <key>ProgramArguments</key>
    <array>
        <string>/usr/bin/python3</string>
        <string>/Users/Shared/gpu/phx-v2-startup/phx_v2_startup.py</string>
        <string>--config</string>
        <string>/Users/Shared/gpu/phx-v2-startup/startup-config.json</string>
    </array>
    <key>RunAtLoad</key><true/>
    <key>LaunchOnlyOnce</key><true/>
    <key>StandardOutPath</key><string>/var/log/phxv2startup.log</string>
    <key>StandardErrorPath</key><string>/var/log/phxv2startup.log</string>
</dict>
</plist>
"""


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(argv, *, cwd=ROOT, env=None, timeout=900):
    result = subprocess.run(argv, cwd=str(cwd), stdin=subprocess.DEVNULL, capture_output=True,
                            timeout=timeout, env=env)
    if result.returncode:
        raise RuntimeError("%s failed (%d): %s" % (argv[0], result.returncode,
                                                  result.stderr.decode(errors="replace")[-500:]))
    return result


def git(*args):
    return run(["git"] + list(args)).stdout.decode().strip()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--kernel-sdk", type=Path,
                        help="reviewed MacKernelSDK checkout; builds the signed kext candidate")
    parser.add_argument("--allow-dirty", action="store_true",
                        help="record an unclean worktree instead of refusing it")
    args = parser.parse_args(argv)

    destination = args.destination.resolve()
    if destination.exists():
        print(json.dumps({"status": "refused", "reason": "destination-exists"}))
        return 2
    status = git("status", "--porcelain")
    if status and not args.allow_dirty:
        print(json.dumps({"status": "refused", "reason": "worktree-dirty", "detail": status[:400]}))
        return 2
    for required in (STARTUP, STARTUP_TEST, DOC):
        if not required.exists():
            print(json.dumps({"status": "refused", "reason": "missing-input", "detail": str(required)}))
            return 2

    destination.mkdir(parents=True, mode=0o700)

    # 1. The pinned same-source tools. build.py applies layout-fix.patch, proves the checked-in helpers are
    #    byte-identical to pinned+patch, and compiles/signs mesboot and phxctl.
    tools_dir = destination / "tools"
    run([sys.executable, "-B", str(TOOLS_BUILD), "--compile", str(tools_dir)])
    tools_record = json.loads((tools_dir / "source-manifest.json").read_text())
    if tools_record["upstream_commit"] != UPSTREAM_COMMIT:
        raise RuntimeError("unexpected upstream pin")

    # 2. The startup runner, its tests, the explicit configuration and the supervised job template.
    startup_dir = destination / "startup"
    startup_dir.mkdir(mode=0o700)
    shutil.copy2(STARTUP, startup_dir / "phx_v2_startup.py")
    os.chmod(startup_dir / "phx_v2_startup.py", 0o755)
    shutil.copy2(STARTUP_TEST, startup_dir / "test_phx_v2_startup.py")
    (startup_dir / "startup-config.example.json").write_text(
        json.dumps(STARTUP_CONFIG, indent=2, sort_keys=True) + "\n")
    (startup_dir / "local.phxv2startup.plist.example").write_text(LAUNCHD_TEMPLATE)
    docs_dir = destination / "docs"
    docs_dir.mkdir(mode=0o700)
    shutil.copy2(DOC, docs_dir / "V2-STARTUP.md")

    # 3. The rollback dry run, produced by the staged runner itself (no device read).
    rollback = json.loads(run([sys.executable, "-B", str(startup_dir / "phx_v2_startup.py"),
                               "--rollback-dry-run"]).stdout)
    if rollback["rollback"]["changes_by_tool"] or rollback["rollback"]["reboots"]:
        raise RuntimeError("rollback plan claims an action")
    (destination / "rollback-dry-run.json").write_text(
        json.dumps(rollback, indent=2, sort_keys=True) + "\n")

    # 4. Kernel candidate: the repository's signed build, or its exact recipe.
    if args.kernel_sdk is not None:
        sdk = args.kernel_sdk.resolve()
        if not (sdk / "Headers").is_dir():
            print(json.dumps({"status": "refused", "reason": "kernel-sdk-not-found"}))
            return 2
        env = dict(os.environ, KERNEL_SDK=str(sdk))
        build_log = run(["make", "kext-v2-bundle"], env=env)
        kext = ROOT / "src/phxbringup/build/v2-private/PhxBringup.kext"
        verify = run(["codesign", "--verify", "--deep", "--strict", str(kext)])
        shutil.copytree(kext, destination / "kernel/PhxBringup.kext", symlinks=True)
        kernel = {
            "built": True,
            "candidate": "kernel/PhxBringup.kext",
            "binary_sha256": sha(kext / "Contents/MacOS/PhxBringup"),
            "info_sha256": sha(kext / "Contents/Info.plist"),
            "codesign_verify": verify.returncode == 0,
            "build_command": "make kext-v2-bundle KERNEL_SDK=<reviewed MacKernelSDK>",
            "build_log_tail": build_log.stdout.decode(errors="replace")[-2000:],
            "signed_identity": "org.drip.PhxBringup (ad-hoc)",
        }
    else:
        kernel = {
            "built": False,
            "recipe": [
                "make kext-v2-compile KERNEL_SDK=<reviewed MacKernelSDK>",
                "make kext-v2-bundle KERNEL_SDK=<reviewed MacKernelSDK>",
                "codesign --verify --deep --strict src/phxbringup/build/v2-private/PhxBringup.kext",
            ],
            "sdk_required": True,
        }

    # 5. Manifest: every packaged file, both provenance pins and the no-action statement.
    manifest = {
        "tool": TOOL,
        "created_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "repo_head": git("rev-parse", "HEAD"),
        "worktree_dirty": bool(status),
        "upstream_commit": UPSTREAM_COMMIT,
        "upstream_build": 34,
        "upstream_inputs_sha256": tools_record["upstream_inputs_sha256"],
        "modified_source_sha256": tools_record["modified_source_sha256"],
        "kernel": kernel,
        "rollback_dry_run_sha256": sha(destination / "rollback-dry-run.json"),
        "hardware_actions": False,
        "installed": False,
        "efi_or_nvram_written": False,
        "launchd_installed": False,
        "license": "package code MIT OR GPL-2.0-only; upstream notices included under tools/source/",
    }
    files = sorted(p for p in destination.rglob("*") if p.is_file() and p.name != "manifest.json")
    manifest["files"] = {str(p.relative_to(destination)): {"sha256": sha(p), "bytes": p.stat().st_size}
                         for p in files}
    (destination / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    print(json.dumps({"status": "staged", "destination": str(destination),
                      "repo_head": manifest["repo_head"], "kernel_built": kernel["built"],
                      "files": len(files), "installed": False, "hardware_actions": False}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
