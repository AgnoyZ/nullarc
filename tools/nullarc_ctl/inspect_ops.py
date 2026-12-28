# SPDX-License-Identifier: MIT
"""Read-only live stack diagnostics (`doctor`), OTA readiness (`ota-check`),
and privacy-scrubbed diagnostic bundle export (`diag`)."""

from __future__ import annotations

import getpass
import json
import os
import pathlib
import plistlib
import re
import socket
import stat
from typing import Any

from . import common


# --------------------------------------------------------------------------- #
# Low-level read-only system probes
# --------------------------------------------------------------------------- #

def read_sysctls(runner: common.CommandRunner, names: tuple[str, ...]) -> dict[str, int | str | None]:
    out: dict[str, int | str | None] = {}
    for name in names:
        res = runner.run([common.tool_bin("SYSCTL", "/usr/sbin/sysctl"), "-n", name], timeout=10)
        if res.rc != 0 or not res.stdout:
            out[name] = None
            continue
        val = res.stdout.splitlines()[0].strip()
        if re.fullmatch(r"-?\d+", val):
            out[name] = int(val)
        else:
            out[name] = val
    return out


def read_boot_args(runner: common.CommandRunner) -> tuple[str, str]:
    """Return ``(boot_args, source)`` from nvram or kern.bootargs."""
    res = runner.run([common.tool_bin("NVRAM", "/usr/sbin/nvram"), "boot-args"], timeout=10)
    if res.rc == 0 and res.stdout:
        return common.normalize_boot_args(res.stdout), "nvram"
    res2 = runner.run([common.tool_bin("SYSCTL", "/usr/sbin/sysctl"), "-n", "kern.bootargs"], timeout=10)
    if res2.rc == 0 and res2.stdout:
        return common.normalize_boot_args(res2.stdout), "sysctl:kern.bootargs"
    return "", "unavailable"


def read_windowserver_pid(runner: common.CommandRunner) -> int | None:
    res = runner.run([common.tool_bin("PGREP", "/usr/bin/pgrep"), "-x", "WindowServer"], timeout=10)
    if res.rc != 0 or not res.stdout:
        return None
    first = res.stdout.splitlines()[0].strip()
    return int(first) if first.isdigit() else None


def read_os_info(runner: common.CommandRunner) -> dict[str, str]:
    ver = runner.run([common.tool_bin("SW_VERS", "/usr/bin/sw_vers"), "-productVersion"], timeout=10).stdout
    bld = runner.run([common.tool_bin("SW_VERS", "/usr/bin/sw_vers"), "-buildVersion"], timeout=10).stdout
    rel = runner.run([common.tool_bin("UNAME", "/usr/bin/uname"), "-r"], timeout=10).stdout
    kern = runner.run([common.tool_bin("UNAME", "/usr/bin/uname"), "-v"], timeout=10).stdout
    arch = runner.run([common.tool_bin("UNAME", "/usr/bin/uname"), "-m"], timeout=10).stdout
    return {
        "product_version": ver,
        "build_version": bld,
        "kernel_release": rel,
        "kernel_version": kern,
        "arch": arch,
    }


def collect_live_trust_images(runner: common.CommandRunner) -> list[dict[str, Any]]:
    gpu_root = runner.path(common.PHXGPU_ROOT)
    rows: list[dict[str, Any]] = []
    for rel in common.CORE_TRUST_IMAGES:
        full = os.path.join(gpu_root, rel)
        info = common.parse_macho_info(full) if os.path.exists(full) else {"error": "missing"}
        rows.append({
            "relpath": rel,
            "path": full,
            "required": True,
            "exists": os.path.exists(full),
            "uuid": info.get("uuid"),
            "cdhash20": info.get("cdhash20"),
            "signed": bool(info.get("signed")),
            "error": info.get("error"),
        })
    for rel in common.OPTIONAL_TRUST_IMAGES:
        full = os.path.join(gpu_root, rel)
        if os.path.exists(full):
            info = common.parse_macho_info(full)
            rows.append({
                "relpath": rel,
                "path": full,
                "required": False,
                "exists": True,
                "uuid": info.get("uuid"),
                "cdhash20": info.get("cdhash20"),
                "signed": bool(info.get("signed")),
                "error": info.get("error"),
            })
    return rows


# --------------------------------------------------------------------------- #
# Individual doctor checks
# --------------------------------------------------------------------------- #

def check_phxbringup(runner: common.CommandRunner) -> tuple[common.CheckResult, dict[str, Any]]:
    res = runner.run([common.tool_bin("IOREG", "/usr/sbin/ioreg"), "-r", "-c", "PhxBringup", "-d", "1"], timeout=10)
    if res.rc != 0 or "PhxBringup" not in res.stdout:
        return (
            common.CheckResult(
                "phxbringup",
                "FAIL",
                "PhxBringup IORegistry service not found",
                {"rc": res.rc, "stderr": res.stderr},
            ),
            {},
        )
    props = common.parse_ioreg_properties(res.stdout)
    build = props.get("phx-build")
    boot_state = props.get("phx-boot-state")
    startup = props.get("phx-startup")
    vcn_fw = props.get("phx-vcn-fw-loaded")

    problems: list[str] = []
    if build != common.EXPECTED_KEXT_BUILD:
        problems.append(f"phx-build={build} (expected {common.EXPECTED_KEXT_BUILD})")
    if boot_state != common.EXPECTED_BOOT_STATE:
        problems.append(f"phx-boot-state={boot_state} (expected {common.EXPECTED_BOOT_STATE})")
    if startup != common.EXPECTED_STARTUP_FLAGS:
        problems.append(f"phx-startup={startup} (expected {common.EXPECTED_STARTUP_FLAGS})")

    details = {
        "phx-build": build,
        "phx-boot-state": boot_state,
        "phx-startup": startup,
        "phx-stage": props.get("phx-stage"),
        "phx-vcn-fw-loaded": vcn_fw,
        "phx-vcn-decodes": props.get("phx-vcn-decodes"),
        "phx-vcn-encodes": props.get("phx-vcn-encodes"),
        "phx-topology-cu": props.get("phx-topology-cu"),
        "phx-uma-rcc-memsize-mb": props.get("phx-uma-rcc-memsize-mb"),
    }
    if problems:
        return (
            common.CheckResult("phxbringup", "FAIL", "; ".join(problems), details),
            props,
        )
    return (
        common.CheckResult(
            "phxbringup",
            "PASS",
            f"build={build} boot-state={boot_state} startup={startup} vcn-fw={vcn_fw}",
            details,
        ),
        props,
    )


def check_vcn_fw(bringup_props: dict[str, Any]) -> common.CheckResult:
    loaded = bringup_props.get("phx-vcn-fw-loaded")
    if loaded is True:
        return common.CheckResult(
            "vcn_fw",
            "PASS",
            f"phx-vcn-fw-loaded=Yes (decodes={bringup_props.get('phx-vcn-decodes', '?')}, "
            f"encodes={bringup_props.get('phx-vcn-encodes', '?')})",
            {"phx-vcn-fw-loaded": True},
        )
    if loaded is False:
        return common.CheckResult(
            "vcn_fw",
            "WARN",
            "phx-vcn-fw-loaded=No (VCN firmware not staged)",
            {"phx-vcn-fw-loaded": False},
        )
    return common.CheckResult(
        "vcn_fw",
        "WARN",
        "phx-vcn-fw-loaded unavailable in IORegistry",
        {"phx-vcn-fw-loaded": None},
    )


def check_loaded_kexts(runner: common.CommandRunner) -> tuple[common.CheckResult, dict[str, dict[str, str]]]:
    res = runner.run([common.tool_bin("KEXTSTAT", "/usr/sbin/kextstat")], timeout=15)
    if res.rc != 0:
        return (
            common.CheckResult("kexts", "FAIL", f"kextstat failed (rc={res.rc})", {"stderr": res.stderr}),
            {},
        )
    loaded = common.parse_kextstat(res.stdout)
    missing = [bid for bid in common.REQUIRED_LOADED_KEXTS if bid not in loaded]
    summary_parts = [
        f"{bid.split('.')[-1]}={loaded[bid]['short_uuid']}"
        for bid in common.REQUIRED_LOADED_KEXTS
        if bid in loaded
    ]
    details = {
        "required": {bid: loaded.get(bid) for bid in common.REQUIRED_LOADED_KEXTS},
        "missing": missing,
    }
    if missing:
        return (
            common.CheckResult(
                "kexts",
                "FAIL",
                f"missing loaded kexts: {', '.join(missing)}",
                details,
            ),
            loaded,
        )
    return (
        common.CheckResult("kexts", "PASS", " ".join(summary_parts), details),
        loaded,
    )


def check_nmtrust_list(runner: common.CommandRunner) -> tuple[common.CheckResult, dict[str, Any]]:
    plist_path = runner.path(common.NMTRUST_LIST_KEXT + "/Contents/Info.plist")
    images = collect_live_trust_images(runner)
    if not os.path.isfile(plist_path):
        return (
            common.CheckResult(
                "nmtrust_list",
                "FAIL",
                f"NMTrustList.kext Info.plist missing at {plist_path}",
                {"plist_path": plist_path, "images": images},
            ),
            {"images": images, "trust_hashes": []},
        )
    try:
        trust_hashes = common.read_trust_list_cdhashes(plist_path)
    except (OSError, plistlib.InvalidFileException) as exc:
        return (
            common.CheckResult(
                "nmtrust_list",
                "FAIL",
                f"cannot parse NMTrustList Info.plist: {exc}",
                {"plist_path": plist_path},
            ),
            {"images": images, "trust_hashes": []},
        )

    trust_set = set(trust_hashes)
    dup_in_trust = len(trust_hashes) != len(trust_set)
    live_hashes = {img["cdhash20"] for img in images if img.get("cdhash20")}
    missing_images = [img["relpath"] for img in images if img["required"] and not img["exists"]]
    unsigned_images = [img["relpath"] for img in images if img["exists"] and not img["signed"]]
    missing_from_trust = sorted(live_hashes - trust_set)
    stale_in_trust = sorted(trust_set - live_hashes)

    details = {
        "trust_count": len(trust_hashes),
        "unique_trust_count": len(trust_set),
        "live_unique_count": len(live_hashes),
        "duplicate_entries": dup_in_trust,
        "missing_images": missing_images,
        "unsigned_images": unsigned_images,
        "missing_from_trust": missing_from_trust,
        "stale_in_trust": stale_in_trust,
        "images": [
            {
                "relpath": img["relpath"],
                "uuid": img["uuid"],
                "cdhash20": img["cdhash20"],
                "signed": img["signed"],
            }
            for img in images
        ],
    }

    if missing_images or unsigned_images or missing_from_trust:
        reasons = []
        if missing_images:
            reasons.append(f"{len(missing_images)} missing image(s)")
        if unsigned_images:
            reasons.append(f"{len(unsigned_images)} unsigned image(s)")
        if missing_from_trust:
            reasons.append(f"{len(missing_from_trust)} live CDHash(es) missing from NMTrustList")
        return common.CheckResult("nmtrust_list", "FAIL", "; ".join(reasons), details), details

    if stale_in_trust or dup_in_trust:
        reasons = []
        if stale_in_trust:
            reasons.append(f"{len(stale_in_trust)} stale CDHash(es) in NMTrustList")
        if dup_in_trust:
            reasons.append("duplicate CDHash entries in NMTrustList")
        return common.CheckResult("nmtrust_list", "WARN", "; ".join(reasons), details), details

    return (
        common.CheckResult(
            "nmtrust_list",
            "PASS",
            f"{len(trust_set)}/{len(live_hashes)} exact unique CDHashes match live PhxGPU binaries",
            details,
        ),
        details,
    )


def check_auxkc(runner: common.CommandRunner) -> common.CheckResult:
    auxkc = runner.path(common.AUXKC_PATH)
    if not os.path.isfile(auxkc):
        return common.CheckResult(
            "auxkc",
            "FAIL",
            f"AuxiliaryKernelExtensions.kc missing at {auxkc}",
            {"path": auxkc},
        )
    res = runner.run(
        [common.tool_bin("KMUTIL", "/usr/bin/kmutil"), "inspect", "-a", "x86_64", "-A", auxkc],
        timeout=20,
    )
    if res.rc != 0:
        return common.CheckResult(
            "auxkc",
            "WARN",
            f"kmutil inspect exited {res.rc}: {res.stderr or res.stdout}",
            {"path": auxkc, "rc": res.rc},
        )
    kexts = common.parse_auxkc_inspect(res.stdout)
    present_ids = {k["bundle_id"] for k in kexts}
    missing = [bid for bid in common.REQUIRED_AUXKC_KEXTS if bid not in present_ids]
    details = {
        "path": auxkc,
        "count": len(kexts),
        "bundle_ids": sorted(present_ids),
        "missing_required": missing,
    }
    if missing:
        return common.CheckResult(
            "auxkc",
            "FAIL",
            f"AuxKC missing required kext(s): {', '.join(missing)}",
            details,
        )
    return common.CheckResult(
        "auxkc",
        "PASS",
        f"{len(kexts)} kexts present (all 5 required kexts verified)",
        details,
    )


def check_codesign(runner: common.CommandRunner) -> common.CheckResult:
    targets = [
        runner.path(common.LIVE_BUNDLE_REAL),
        runner.path(common.LIVE_NVMTL_REAL + "/libphxvcnvt.dylib"),
    ]
    air_nir = runner.path(common.LIVE_NVMTL_REAL + "/libnullarc_air_nir.dylib")
    if os.path.exists(air_nir):
        targets.append(air_nir)

    results: list[dict[str, Any]] = []
    failed: list[str] = []
    for target in targets:
        if not os.path.exists(target):
            failed.append(f"{os.path.basename(target)} (missing)")
            results.append({"target": os.path.basename(target), "ok": False, "error": "missing"})
            continue
        res = runner.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", target], timeout=20)
        ok = res.rc == 0
        if not ok:
            failed.append(os.path.basename(target))
        results.append({
            "target": os.path.basename(target),
            "ok": ok,
            "rc": res.rc,
            "error": (res.stderr or res.stdout) if not ok else "",
        })
    if failed:
        return common.CheckResult(
            "codesign",
            "FAIL",
            f"codesign --verify --deep --strict failed: {', '.join(failed)}",
            {"targets": results},
        )
    return common.CheckResult(
        "codesign",
        "PASS",
        f"{len(results)}/{len(results)} targets passed --verify --deep --strict",
        {"targets": results},
    )


def check_nvrm610_conf(runner: common.CommandRunner) -> common.CheckResult:
    link_path = runner.path(common.NVRM610_CONF_LINK)
    real_path = runner.path(common.NVRM610_CONF_REAL)
    nvmtl_link = runner.path(common.LIVE_NVMTL_SYMLINK)
    bundle_link = runner.path(common.LIVE_BUNDLE_SYMLINK)

    if not os.path.isfile(real_path):
        return common.CheckResult(
            "nvrm610_conf",
            "FAIL",
            f"nvrm610.conf missing at {real_path}",
            {"real_path": real_path},
        )

    st_real = os.stat(real_path)
    st_link = os.stat(link_path) if os.path.exists(link_path) else None
    same_inode = st_link is not None and (st_real.st_dev, st_real.st_ino) == (st_link.st_dev, st_link.st_ino)
    nvmtl_is_symlink = os.path.islink(nvmtl_link)
    bundle_is_symlink = os.path.islink(bundle_link)

    try:
        kv = common.parse_kv_config(pathlib.Path(real_path).read_text(encoding="utf-8"))
    except OSError as exc:
        return common.CheckResult(
            "nvrm610_conf",
            "FAIL",
            f"unreadable nvrm610.conf: {exc}",
            {"real_path": real_path},
        )

    interlock_issues: list[str] = []
    if kv.get("NVMTL_COMPUTE_WAVE_SIZE") != common.WAVE32_REQUIRED_SIZE:
        interlock_issues.append(
            f"NVMTL_COMPUTE_WAVE_SIZE={kv.get('NVMTL_COMPUTE_WAVE_SIZE')!r} (expected '32')"
        )
    allow_nn = kv.get("NVMTL_ALLOW_NN", "")
    if allow_nn.strip().lower() in common.ALLOW_NN_FORBIDDEN_VALUES:
        interlock_issues.append(f"NVMTL_ALLOW_NN={allow_nn!r} must be bounded process names, never wildcard")

    details = {
        "inode": st_real.st_ino,
        "nlink": st_real.st_nlink,
        "mode": common.file_mode_str(st_real),
        "same_inode_via_gpubundles": same_inode,
        "nvmtl_is_symlink": nvmtl_is_symlink,
        "bundle_is_symlink": bundle_is_symlink,
        "keys": sorted(kv.keys()),
        "wave_size": kv.get("NVMTL_COMPUTE_WAVE_SIZE"),
        "interlock_issues": interlock_issues,
    }

    if not same_inode:
        return common.CheckResult(
            "nvrm610_conf",
            "FAIL",
            "nvrm610.conf inode mismatch between /Library/GPUBundles/nvmtl and PhxGPU/nvmtl (broken hardlink/symlink)",
            details,
        )
    if interlock_issues:
        return common.CheckResult(
            "nvrm610_conf",
            "FAIL",
            "wave32/NN interlock violation: " + "; ".join(interlock_issues),
            details,
        )
    return common.CheckResult(
        "nvrm610_conf",
        "PASS",
        f"inode={st_real.st_ino} (shared across symlink/hardlink, {len(kv)} keys, wave32 interlock OK)",
        details,
    )


def check_app_profiles(runner: common.CommandRunner) -> common.CheckResult:
    path = runner.path(common.APP_PROFILES_CONF)
    if not os.path.isfile(path):
        return common.CheckResult(
            "app_profiles",
            "WARN",
            "app-profiles.conf not installed (using global nvrm610.conf defaults)",
            {"present": False},
        )
    st = os.stat(path)
    world_or_group_writable = bool(st.st_mode & (stat.S_IWGRP | stat.S_IWOTH))
    try:
        text = pathlib.Path(path).read_text(encoding="utf-8")
    except OSError as exc:
        return common.CheckResult("app_profiles", "FAIL", f"cannot read app-profiles.conf: {exc}", {})

    lint = common.lint_app_profiles_text(text)
    lint["mode"] = common.file_mode_str(st)
    lint["writable_by_non_owner"] = world_or_group_writable

    if world_or_group_writable or not lint["syntax_ok"]:
        issues = list(lint["errors"])
        if world_or_group_writable:
            issues.append(f"unsafe mode {lint['mode']} (group/world writable)")
        return common.CheckResult("app_profiles", "FAIL", "; ".join(issues), lint)

    if lint["long_comments"]:
        lines = ", ".join(str(c["line"]) for c in lint["long_comments"])
        return common.CheckResult(
            "app_profiles",
            "FAIL",
            f"comment(s) exceed 7-word limit on line(s) {lines}",
            lint,
        )

    return common.CheckResult(
        "app_profiles",
        "PASS",
        f"{len(lint['profiles'])} profiles, {lint['rule_count']} rules, all comments <=7 words",
        lint,
    )


def check_launchdaemons(runner: common.CommandRunner) -> common.CheckResult:
    unified_plist = runner.path(common.UNIFIED_DAEMON_PLIST)
    unified_present = os.path.isfile(unified_plist)

    daemons_info: list[dict[str, Any]] = []
    missing_legacy: list[str] = []
    invalid_plists: list[str] = []

    if unified_present:
        try:
            with open(unified_plist, "rb") as fh:
                plistlib.load(fh)
            daemons_info.append({
                "label": common.UNIFIED_DAEMON_LABEL,
                "plist_present": True,
                "mode": "unified",
            })
        except (OSError, plistlib.InvalidFileException):
            invalid_plists.append(common.UNIFIED_DAEMON_LABEL)

    for d in common.LEGACY_DAEMONS:
        plist_p = runner.path(d["plist"])
        script_p = runner.path(d["script"])
        present = os.path.isfile(plist_p)
        plist_ok = False
        if present:
            try:
                with open(plist_p, "rb") as fh:
                    plistlib.load(fh)
                plist_ok = True
            except (OSError, plistlib.InvalidFileException):
                invalid_plists.append(d["label"])
        elif not unified_present:
            missing_legacy.append(d["label"])
        daemons_info.append({
            "label": d["label"],
            "plist_present": present,
            "plist_valid": plist_ok,
            "script_accessible": os.path.exists(script_p),
        })

    # Inspect kill-switches safely (handles non-root unreadable /Users/Shared/gpu)
    kill_dir = runner.path(common.GPU_KILL_SWITCH_DIR)
    active_switches: list[str] = []
    kill_dir_unreadable = False
    if os.path.isdir(kill_dir):
        try:
            entries = set(os.listdir(kill_dir))
            for sw in common.ALL_KILL_SWITCHES:
                if os.path.basename(sw) in entries:
                    active_switches.append(os.path.basename(sw))
        except PermissionError:
            kill_dir_unreadable = True

    details = {
        "unified_daemon_installed": unified_present,
        "daemons": daemons_info,
        "missing_legacy": missing_legacy,
        "invalid_plists": invalid_plists,
        "active_kill_switches": active_switches,
        "kill_switch_dir_unreadable": kill_dir_unreadable,
    }

    if invalid_plists or missing_legacy:
        msgs = []
        if invalid_plists:
            msgs.append(f"invalid plist(s): {', '.join(invalid_plists)}")
        if missing_legacy:
            msgs.append(f"missing daemon(s): {', '.join(missing_legacy)}")
        return common.CheckResult("launchdaemons", "FAIL", "; ".join(msgs), details)

    if active_switches:
        return common.CheckResult(
            "launchdaemons",
            "WARN",
            f"active kill-switch(es): {', '.join(active_switches)}",
            details,
        )

    mode_desc = (
        "unified local.nullarc.boot active"
        if unified_present
        else f"{len(common.LEGACY_DAEMONS)}/{len(common.LEGACY_DAEMONS)} LaunchDaemons valid"
    )
    if kill_dir_unreadable:
        mode_desc += " (kill-switch dir root-only)"
    return common.CheckResult("launchdaemons", "PASS", mode_desc, details)


def check_boot_args_seal(runner: common.CommandRunner) -> common.CheckResult:
    boot_args, source = read_boot_args(runner)
    if not boot_args:
        return common.CheckResult(
            "boot_args_seal",
            "WARN",
            "unable to read live boot-args",
            {"source": source},
        )
    digest = common.sha256_text(boot_args)
    canon_digest = common.sha256_text(common.canonical_boot_args(boot_args))
    config_results: list[dict[str, Any]] = []
    mismatches: list[str] = []
    unreadable: list[str] = []
    missing: list[str] = []

    for cfg_sys in common.STARTUP_CONFIGS:
        cfg_path = runner.path(cfg_sys)
        name = os.path.basename(cfg_sys)
        try:
            text = pathlib.Path(cfg_path).read_text(encoding="utf-8")
        except PermissionError:
            unreadable.append(name)
            config_results.append({"config": name, "status": "permission_denied"})
            continue
        except FileNotFoundError:
            missing.append(name)
            config_results.append({"config": name, "status": "missing"})
            continue
        except OSError as exc:
            unreadable.append(name)
            config_results.append({"config": name, "status": f"error: {exc}"})
            continue

        try:
            data = json.loads(text)
        except ValueError as exc:
            mismatches.append(f"{name} (invalid JSON: {exc})")
            config_results.append({"config": name, "status": "invalid_json"})
            continue

        sealed = (data.get("sealed_contract") or {}).get("boot_args_sha256")
        expect_build = data.get("expect_build")
        matched = sealed in (digest, canon_digest)
        entry = {
            "config": name,
            "expect_build": expect_build,
            "sealed_sha256": sealed,
            "matches_live": matched,
        }
        config_results.append(entry)
        if expect_build not in (None, common.EXPECTED_KEXT_BUILD):
            mismatches.append(f"{name}: expect_build={expect_build} != {common.EXPECTED_KEXT_BUILD}")
        elif not sealed:
            mismatches.append(f"{name}: missing sealed_contract.boot_args_sha256")
        elif not matched:
            mismatches.append(f"{name}: boot_args_sha256 drift")

    details = {
        "source": source,
        "live_boot_args_sha256": digest,
        "has_btleadv": "-btleadv" in boot_args.split(),
        "has_phxdebug": "phxdebug=1" in boot_args.split(),
        "configs": config_results,
    }

    if mismatches:
        return common.CheckResult("boot_args_seal", "FAIL", "; ".join(mismatches), details)
    if unreadable and len(unreadable) == len(common.STARTUP_CONFIGS):
        return common.CheckResult(
            "boot_args_seal",
            "WARN",
            f"startup configs root-only (0600); run with sudo to verify boot_args_sha256 ({digest[:12]}...)",
            details,
        )
    if missing:
        return common.CheckResult(
            "boot_args_seal",
            "WARN",
            f"missing startup config(s): {', '.join(missing)}",
            details,
        )
    return common.CheckResult(
        "boot_args_seal",
        "PASS",
        f"boot_args_sha256={digest[:12]}... sealed across {len(config_results)} config(s)",
        details,
    )


def check_fault_sysctls(runner: common.CommandRunner) -> tuple[common.CheckResult, dict[str, int | str | None]]:
    vals = read_sysctls(runner, common.FAULT_SYSCTLS)
    nonzero: list[str] = []
    missing: list[str] = []
    for key, val in vals.items():
        if val is None:
            missing.append(key)
        elif isinstance(val, int) and val != 0:
            nonzero.append(f"{key}={val}")
        elif isinstance(val, str) and val != "0":
            nonzero.append(f"{key}={val}")

    details = {"counters": vals, "nonzero": nonzero, "missing": missing}
    if nonzero:
        # VCN decode errors during media probe can be transient vs fatal kernel faults;
        # distinguish hard GPU/PM/ZC faults (FAIL) vs VCN-only non-zero errors (WARN unless vcn_resets>0).
        hard_faults = [item for item in nonzero if not item.startswith("debug.phx_vcn_errors=")]
        if hard_faults:
            return common.CheckResult(
                "fault_sysctls",
                "FAIL",
                f"non-zero fault counter(s): {', '.join(nonzero)}",
                details,
            ), vals
        return common.CheckResult(
            "fault_sysctls",
            "WARN",
            f"6/7 core fault counters == 0; transient {', '.join(nonzero)}",
            details,
        ), vals

    if len(missing) == len(common.FAULT_SYSCTLS):
        return common.CheckResult(
            "fault_sysctls",
            "FAIL",
            "no debug.phx* fault sysctls readable",
            details,
        ), vals

    if missing:
        return common.CheckResult(
            "fault_sysctls",
            "WARN",
            f"0 faults on readable counters; unavailable: {', '.join(missing)}",
            details,
        ), vals

    return common.CheckResult(
        "fault_sysctls",
        "PASS",
        "all 7 fault sysctls == 0",
        details,
    ), vals


def check_windowserver(runner: common.CommandRunner) -> tuple[common.CheckResult, int | None]:
    pid = read_windowserver_pid(runner)
    if pid is None:
        return common.CheckResult("windowserver", "FAIL", "WindowServer process not found", {"pid": None}), None
    return common.CheckResult("windowserver", "PASS", f"WindowServer running (PID {pid})", {"pid": pid}), pid


# --------------------------------------------------------------------------- #
# doctor command
# --------------------------------------------------------------------------- #

def run_doctor(runner: common.CommandRunner) -> dict[str, Any]:
    checks: list[common.CheckResult] = []

    c_bringup, bringup_props = check_phxbringup(runner)
    checks.append(c_bringup)

    c_kexts, loaded_kexts = check_loaded_kexts(runner)
    checks.append(c_kexts)

    c_trust, trust_details = check_nmtrust_list(runner)
    checks.append(c_trust)

    checks.append(check_auxkc(runner))
    checks.append(check_codesign(runner))
    checks.append(check_nvrm610_conf(runner))
    checks.append(check_app_profiles(runner))
    checks.append(check_launchdaemons(runner))
    checks.append(check_boot_args_seal(runner))

    c_faults, fault_vals = check_fault_sysctls(runner)
    checks.append(c_faults)

    c_ws, ws_pid = check_windowserver(runner)
    checks.append(c_ws)

    checks.append(check_vcn_fw(bringup_props))

    counts = {
        "PASS": sum(1 for c in checks if c.status == "PASS"),
        "WARN": sum(1 for c in checks if c.status == "WARN"),
        "FAIL": sum(1 for c in checks if c.status == "FAIL"),
    }
    healthy = counts["FAIL"] == 0

    return {
        "command": "doctor",
        "timestamp_utc": common.utc_now_iso(),
        "os": read_os_info(runner),
        "windowserver_pid": ws_pid,
        "healthy": healthy,
        "counts": counts,
        "checks": [c.to_dict() for c in checks],
        "telemetry": read_sysctls(runner, common.TELEMETRY_SYSCTLS),
        "identities": {
            "PhxBringup": (loaded_kexts.get("org.drip.PhxBringup") or {}).get("uuid"),
            "PhxAccel": (loaded_kexts.get("com.luuumi.PhxAccel") or {}).get("uuid"),
            "SMCPhxSensor": (loaded_kexts.get("com.nullarc.SMCPhxSensor") or {}).get("uuid"),
            "NMTrust": (loaded_kexts.get("com.nullarc.NMTrust") or {}).get("uuid"),
            "images": trust_details.get("images", []),
        },
        "faults": fault_vals,
    }


def format_doctor_text(report: dict[str, Any], *, color: bool = False) -> str:
    os_info = report.get("os") or {}
    lines = [
        f"nullarc-ctl doctor  (macOS {os_info.get('product_version', '?')} "
        f"{os_info.get('build_version', '?')} / Darwin {os_info.get('kernel_release', '?')})",
        "-" * 78,
    ]
    for chk in report["checks"]:
        badge = common.format_status_badge(chk["status"], color=color)
        lines.append(f"{badge}  {chk['name']:18s}  {chk['summary']}")
    c = report["counts"]
    lines.append("-" * 78)
    verdict = "HEALTHY" if report["healthy"] else "UNHEALTHY"
    lines.append(
        f"Summary: {verdict}  (PASS={c['PASS']} WARN={c['WARN']} FAIL={c['FAIL']}, "
        f"WindowServer PID={report.get('windowserver_pid')})"
    )
    return "\n".join(lines)


# --------------------------------------------------------------------------- #
# ota-check command
# --------------------------------------------------------------------------- #

def run_ota_check(runner: common.CommandRunner) -> dict[str, Any]:
    os_info = read_os_info(runner)
    checks: list[common.CheckResult] = []
    recovery_steps: list[str] = []

    # 1. CoreTypes/PhxGPU directory + symlinks
    phxgpu = runner.path(common.PHXGPU_ROOT)
    bundle_link = runner.path(common.LIVE_BUNDLE_SYMLINK)
    nvmtl_link = runner.path(common.LIVE_NVMTL_SYMLINK)
    phxgpu_ok = os.path.isdir(phxgpu) and os.path.isdir(os.path.join(phxgpu, "NVMTLDriver.bundle"))
    bundle_link_ok = os.path.islink(bundle_link) and os.path.exists(bundle_link)
    nvmtl_link_ok = os.path.islink(nvmtl_link) and os.path.exists(nvmtl_link)

    if phxgpu_ok and bundle_link_ok and nvmtl_link_ok:
        checks.append(common.CheckResult(
            "phxgpu_symlinks",
            "PASS",
            "CoreTypes/PhxGPU tree and /Library/GPUBundles symlinks intact",
            {"phxgpu": True, "bundle_symlink": True, "nvmtl_symlink": True},
        ))
    else:
        checks.append(common.CheckResult(
            "phxgpu_symlinks",
            "FAIL",
            f"PhxGPU/symlink drift (phxgpu={phxgpu_ok}, bundle_link={bundle_link_ok}, nvmtl_link={nvmtl_link_ok})",
            {"phxgpu": phxgpu_ok, "bundle_symlink": bundle_link_ok, "nvmtl_symlink": nvmtl_link_ok},
        ))
        recovery_steps.append(
            "Restore PhxGPU bundle and symlinks via `sudo nullarc-ctl repatch --release-dir <dir> --apply`."
        )

    # 2. nvrm610.conf hardlink/inode integrity
    c_nvrm = check_nvrm610_conf(runner)
    checks.append(c_nvrm)
    if c_nvrm.status == "FAIL":
        recovery_steps.append(
            "Repair /Library/GPUBundles/nvmtl symlink or rewrite nvrm610.conf strictly in-place (preserve inode)."
        )

    # 3. AuxKC presence & 5-kext guard
    c_auxkc = check_auxkc(runner)
    checks.append(c_auxkc)
    if c_auxkc.status != "PASS":
        recovery_steps.append(
            "Rebuild AuxKC preserving all 5 required kexts (AppleMobileDevice, HighPointIOP, HighPointRR, "
            "PhxAccel, NMTrustList) via `sudo nullarc-ctl trust-sync --apply`."
        )

    # 4. NMTrustList drift
    c_trust, _ = check_nmtrust_list(runner)
    checks.append(c_trust)
    if c_trust.status != "PASS":
        recovery_steps.append(
            "Regenerate NMTrustList.kext CDHashes via `sudo nullarc-ctl trust-sync --apply`."
        )

    # 5. boot-args seal drift
    c_seal = check_boot_args_seal(runner)
    checks.append(c_seal)
    if c_seal.status == "FAIL":
        recovery_steps.append(
            "Reseal startup-config.{m2,trial}.json via `sudo nullarc-ctl reseal --apply`."
        )

    # 6. Pre-OTA readiness reminder (`-btleadv` & backup)
    boot_args, _ = read_boot_args(runner)
    if "-btleadv" in boot_args.split():
        checks.append(common.CheckResult(
            "ota_btleadv_note",
            "PASS",
            "-btleadv present in live boot-args (keep synchronized with boot_args_sha256 if changed for OTA)",
            {"has_btleadv": True},
        ))
    else:
        checks.append(common.CheckResult(
            "ota_btleadv_note",
            "WARN",
            "-btleadv not found in live boot-args",
            {"has_btleadv": False},
        ))

    if not recovery_steps:
        recovery_steps.append(
            "Stack is OTA-ready. Before running Software Update, stage a backup with "
            "`sudo nullarc-ctl unpatch --backup-dir <dir> --dry-run` (then `--apply`)."
        )

    counts = {
        "PASS": sum(1 for c in checks if c.status == "PASS"),
        "WARN": sum(1 for c in checks if c.status == "WARN"),
        "FAIL": sum(1 for c in checks if c.status == "FAIL"),
    }
    return {
        "command": "ota-check",
        "timestamp_utc": common.utc_now_iso(),
        "os": os_info,
        "ota_ready": counts["FAIL"] == 0,
        "counts": counts,
        "checks": [c.to_dict() for c in checks],
        "recovery_steps": recovery_steps,
    }


def format_ota_check_text(report: dict[str, Any], *, color: bool = False) -> str:
    os_info = report.get("os") or {}
    lines = [
        f"nullarc-ctl ota-check  (macOS {os_info.get('product_version', '?')} "
        f"{os_info.get('build_version', '?')} / XNU {os_info.get('kernel_release', '?')})",
        "-" * 78,
    ]
    for chk in report["checks"]:
        badge = common.format_status_badge(chk["status"], color=color)
        lines.append(f"{badge}  {chk['name']:18s}  {chk['summary']}")
    lines.append("-" * 78)
    lines.append("Recommended actions:")
    for idx, step in enumerate(report["recovery_steps"], start=1):
        lines.append(f"  {idx}. {step}")
    return "\n".join(lines)


# --------------------------------------------------------------------------- #
# PII scrubber & diag bundle export
# --------------------------------------------------------------------------- #

_MAC_ADDR_RE = re.compile(r"\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b")
_USER_HOME_RE = re.compile(r"/Users/(?!Shared(?:/|$))([A-Za-z0-9._-]+)")
_SERIAL_KV_RE = re.compile(
    r"(?i)(\b(?:serial(?:\s*number)?|IOPlatformSerialNumber|MLB|ROM|SystemSerialNumber)\s*[:=]\s*['\"]?)"
    r"([A-Za-z0-9-]{6,32})"
)
_EMAIL_RE = re.compile(r"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b")
_IPV4_PRIVATE_RE = re.compile(r"\b(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}|192\.168\.\d{1,3}\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b")


def scrub_pii_text(
    text: str,
    *,
    usernames: tuple[str, ...] = (),
    hostnames: tuple[str, ...] = (),
    serials: tuple[str, ...] = (),
) -> str:
    """Scrub usernames, hostnames, serials, MAC addresses, private IPs, and emails."""
    out = text
    out = _USER_HOME_RE.sub("/Users/<REDACTED_USER>", out)
    out = _MAC_ADDR_RE.sub("<REDACTED_MAC>", out)
    out = _EMAIL_RE.sub("<REDACTED_EMAIL>", out)
    out = _SERIAL_KV_RE.sub(r"\1<REDACTED_SERIAL>", out)
    out = _IPV4_PRIVATE_RE.sub("<REDACTED_IP>", out)

    for serial in sorted({s for s in serials if s and len(s) >= 6}, key=len, reverse=True):
        out = out.replace(serial, "<REDACTED_SERIAL>")
    for host in sorted({h for h in hostnames if h and len(h) >= 3}, key=len, reverse=True):
        out = re.sub(re.escape(host), "<REDACTED_HOST>", out, flags=re.IGNORECASE)
    for user in sorted({u for u in usernames if u and len(u) >= 2 and u not in ("root", "Shared", "wheel")}, key=len, reverse=True):
        out = re.sub(rf"(?<![A-Za-z0-9_]){re.escape(user)}(?![A-Za-z0-9_])", "<REDACTED_USER>", out)
    return out


def scrub_pii_obj(
    obj: Any,
    *,
    usernames: tuple[str, ...] = (),
    hostnames: tuple[str, ...] = (),
    serials: tuple[str, ...] = (),
) -> Any:
    if isinstance(obj, str):
        return scrub_pii_text(obj, usernames=usernames, hostnames=hostnames, serials=serials)
    if isinstance(obj, list):
        return [scrub_pii_obj(v, usernames=usernames, hostnames=hostnames, serials=serials) for v in obj]
    if isinstance(obj, dict):
        return {
            scrub_pii_text(str(k), usernames=usernames, hostnames=hostnames, serials=serials): scrub_pii_obj(
                v, usernames=usernames, hostnames=hostnames, serials=serials
            )
            for k, v in obj.items()
        }
    return obj


def _detect_local_pii_tokens(runner: common.CommandRunner) -> tuple[tuple[str, ...], tuple[str, ...], tuple[str, ...]]:
    users: set[str] = set()
    for candidate in (os.environ.get("USER"), os.environ.get("SUDO_USER"), os.environ.get("LOGNAME")):
        if candidate:
            users.add(candidate)
    try:
        users.add(getpass.getuser())
    except Exception:
        pass

    hosts: set[str] = set()
    for h in (socket.gethostname(), socket.getfqdn()):
        if h:
            hosts.add(h)
            if "." in h:
                hosts.add(h.split(".", 1)[0])

    serials: set[str] = set()
    res = runner.run([common.tool_bin("IOREG", "/usr/sbin/ioreg"), "-rd1", "-c", "IOPlatformExpertDevice"], timeout=10)
    if res.rc == 0 and res.stdout:
        props = common.parse_ioreg_properties(res.stdout)
        for key in ("IOPlatformSerialNumber", "IOPlatformUUID"):
            val = props.get(key)
            if isinstance(val, str) and len(val) >= 6:
                serials.add(val)

    return tuple(sorted(users)), tuple(sorted(hosts)), tuple(sorted(serials))


def _collect_log_counts(runner: common.CommandRunner) -> dict[str, Any]:
    counts: dict[str, Any] = {}
    log_files = (
        ("phxv2startup", "/var/log/phxv2startup.log"),
        ("phx-zerocopy", "/var/log/phx-zerocopy.log"),
        ("phx-power-tune", "/var/log/phx-power-tune.log"),
        ("phx-vcn", "/var/log/phx-vcn.log"),
    )
    for label, sys_path in log_files:
        p = runner.path(sys_path)
        if not os.path.isfile(p):
            counts[label] = {"present": False}
            continue
        try:
            text = pathlib.Path(p).read_text(encoding="utf-8", errors="replace")
            lines = text.splitlines()
            counts[label] = {
                "present": True,
                "lines": len(lines),
                "error_lines": sum(1 for ln in lines if "ERROR" in ln or "FAIL" in ln),
                "warn_lines": sum(1 for ln in lines if "WARN" in ln),
            }
        except OSError as exc:
            counts[label] = {"present": True, "error": str(exc)}
    return counts


def run_diag(
    runner: common.CommandRunner,
    *,
    out_path: str | None = None,
    fmt: str = "markdown",
    extra_usernames: tuple[str, ...] = (),
    extra_hostnames: tuple[str, ...] = (),
    extra_serials: tuple[str, ...] = (),
) -> dict[str, Any]:
    doctor_report = run_doctor(runner)
    ota_report = run_ota_check(runner)

    # Collect PhxAccel / NMXAccel safe subset from ioreg
    accel_res = runner.run([common.tool_bin("IOREG", "/usr/sbin/ioreg"), "-r", "-c", "NMXAccel", "-d", "1"], timeout=10)
    accel_props = common.parse_ioreg_properties(accel_res.stdout) if accel_res.rc == 0 else {}
    accel_summary = {
        k: accel_props.get(k)
        for k in (
            "CFBundleIdentifier",
            "IOClass",
            "MetalPluginName",
            "MetalPluginClassName",
            "NVAccelEnableCount",
            "NVAccelEnabledFrom",
            "AccelCaps",
        )
        if k in accel_props
    }

    # Add SHA-256 of live key binaries
    binaries: list[dict[str, Any]] = []
    for img in collect_live_trust_images(runner):
        entry = {
            "relpath": img["relpath"],
            "exists": img["exists"],
            "uuid": img["uuid"],
            "cdhash20": img["cdhash20"],
            "signed": img["signed"],
            "sha256": common.sha256_file(img["path"]) if img["exists"] else None,
        }
        binaries.append(entry)

    raw_bundle = {
        "schema": "nullarc-ctl-diag/1",
        "timestamp_utc": common.utc_now_iso(),
        "os": doctor_report["os"],
        "doctor": doctor_report,
        "ota_check": ota_report,
        "nmxaccel": accel_summary,
        "binaries": binaries,
        "log_counts": _collect_log_counts(runner),
    }

    det_users, det_hosts, det_serials = _detect_local_pii_tokens(runner)
    usernames = tuple(sorted(set(det_users) | set(extra_usernames)))
    hostnames = tuple(sorted(set(det_hosts) | set(extra_hostnames)))
    serials = tuple(sorted(set(det_serials) | set(extra_serials)))

    sanitized = scrub_pii_obj(raw_bundle, usernames=usernames, hostnames=hostnames, serials=serials)

    if fmt == "json" or (out_path and out_path.lower().endswith(".json")):
        rendered = json.dumps(sanitized, indent=2, sort_keys=True) + "\n"
        actual_fmt = "json"
    else:
        rendered = _render_diag_markdown(sanitized)
        actual_fmt = "markdown"

    # Second-pass text scrub as defense in depth
    rendered = scrub_pii_text(rendered, usernames=usernames, hostnames=hostnames, serials=serials)

    if out_path:
        out_p = pathlib.Path(out_path)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(rendered, encoding="utf-8")

    return {
        "command": "diag",
        "format": actual_fmt,
        "out_path": out_path,
        "bytes": len(rendered.encode("utf-8")),
        "healthy": sanitized["doctor"]["healthy"],
        "content": rendered,
        "bundle": sanitized,
    }


def _render_diag_markdown(bundle: dict[str, Any]) -> str:
    os_info = bundle.get("os") or {}
    doc = bundle.get("doctor") or {}
    lines = [
        "# NullArc Sanitized Diagnostic Bundle",
        "",
        f"- **Generated (UTC):** `{bundle.get('timestamp_utc')}`",
        f"- **macOS:** `{os_info.get('product_version', '?')} ({os_info.get('build_version', '?')})`",
        f"- **Kernel:** `{os_info.get('kernel_release', '?')} ({os_info.get('arch', '?')})`",
        f"- **WindowServer PID:** `{doc.get('windowserver_pid')}`",
        f"- **Overall Health:** `{'HEALTHY' if doc.get('healthy') else 'UNHEALTHY'}`",
        "",
        "## Doctor Checks",
        "",
        "| Check | Status | Summary |",
        "|---|---|---|",
    ]
    for chk in doc.get("checks", []):
        lines.append(f"| `{chk['name']}` | **{chk['status']}** | {chk['summary']} |")

    lines.extend(["", "## Live Binaries (UUID / CDHash / SHA-256)", "", "| Image | UUID | CDHash (20B) | SHA-256 |", "|---|---|---|---|"])
    for b in bundle.get("binaries", []):
        sha_short = (b.get("sha256") or "-")[:16]
        lines.append(
            f"| `{b['relpath']}` | `{b.get('uuid') or '-'}` | `{b.get('cdhash20') or '-'}` | `{sha_short}` |"
        )

    lines.extend(["", "## Fault & Telemetry Sysctls", "", "```json"])
    lines.append(json.dumps({
        "faults": doc.get("faults", {}),
        "telemetry": doc.get("telemetry", {}),
    }, indent=2, sort_keys=True))
    lines.append("```")

    lines.extend(["", "## LaunchDaemon Log Counts", "", "```json"])
    lines.append(json.dumps(bundle.get("log_counts", {}), indent=2, sort_keys=True))
    lines.append("```")
    lines.append("")
    return "\n".join(lines)
