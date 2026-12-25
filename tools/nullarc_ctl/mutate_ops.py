# SPDX-License-Identifier: MIT
"""Mutating ops primitives with strict ``--dry-run`` default:
- ``reseal``: compute & atomically update ``boot_args_sha256`` in startup configs
- ``trust-sync``: regenerate NMTrustList.kext CDHashes + AuxKC 5-kext guard
- ``swap`` / ``rollback``: atomic ``renamex_np(RENAME_SWAP)`` bundle/dylib swaps
"""

from __future__ import annotations

import json
import os
import pathlib
import shutil
import stat
import tempfile
from typing import Any, Sequence

from . import common
from . import inspect_ops


# --------------------------------------------------------------------------- #
# reseal
# --------------------------------------------------------------------------- #

def run_reseal(
    runner: common.CommandRunner,
    *,
    boot_args: str | None = None,
    configs: Sequence[str] | None = None,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Compute SHA-256 of boot-args and update ``sealed_contract.boot_args_sha256``.

    Preserves ``expect_build=36`` invariant and ``0600`` (and root:wheel when root)
    permissions, writing via a temp file + ``os.replace`` after creating a `.bak`
    backup copy. Default ``dry_run=True`` makes zero mutations.
    """
    if boot_args is None:
        raw_args, source = inspect_ops.read_boot_args(runner)
        if not raw_args:
            raise common.OpsError("unable to read live boot-args; pass --boot-args explicitly")
    else:
        raw_args = common.normalize_boot_args(boot_args)
        source = "explicit"

    canonical = common.canonical_boot_args(raw_args)
    digest = common.sha256_text(canonical)

    target_paths = list(configs) if configs else [runner.path(p) for p in common.STARTUP_CONFIGS]
    results: list[dict[str, Any]] = []

    for cfg_path in target_paths:
        p = pathlib.Path(cfg_path)
        if not p.is_file():
            raise common.OpsError(f"startup config not found: {cfg_path}")
        st = p.stat()
        try:
            data = json.loads(p.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise common.OpsError(f"cannot read/parse {cfg_path}: {exc}") from exc

        expect_build = data.get("expect_build")
        if expect_build not in (None, common.EXPECTED_KEXT_BUILD):
            raise common.OpsError(
                f"{cfg_path}: refusing to reseal expect_build={expect_build} "
                f"(must be {common.EXPECTED_KEXT_BUILD} or null)"
            )

        sealed = data.get("sealed_contract")
        if not isinstance(sealed, dict):
            sealed = {}
            data["sealed_contract"] = sealed
        old_digest = sealed.get("boot_args_sha256")
        sealed["boot_args_sha256"] = digest
        if expect_build is None:
            data["expect_build"] = common.EXPECTED_KEXT_BUILD

        new_text = json.dumps(data, indent=2, sort_keys=True) + "\n"
        backup_path = str(p) + ".bak-reseal"
        entry: dict[str, Any] = {
            "config": str(p),
            "old_sha256": old_digest,
            "new_sha256": digest,
            "expect_build": data["expect_build"],
            "changed": old_digest != digest,
            "mode_before": common.file_mode_str(st),
            "backup_path": backup_path,
            "dry_run": dry_run,
        }

        if not dry_run:
            # Backup original preserving mode
            shutil.copy2(str(p), backup_path)
            os.chmod(backup_path, 0o600)

            # Atomic write into same directory with 0600 permissions
            fd, tmp_name = tempfile.mkstemp(prefix=".reseal.", dir=str(p.parent))
            try:
                os.fchmod(fd, 0o600)
                with os.fdopen(fd, "w", encoding="utf-8") as fh:
                    fh.write(new_text)
                    fh.flush()
                    os.fsync(fh.fileno())
                if os.geteuid() == 0:
                    os.chown(tmp_name, 0, 0)
                os.replace(tmp_name, str(p))
            except Exception:
                if os.path.exists(tmp_name):
                    os.unlink(tmp_name)
                raise

            # Round-trip verification
            verified = json.loads(p.read_text(encoding="utf-8"))
            got_digest = (verified.get("sealed_contract") or {}).get("boot_args_sha256")
            got_build = verified.get("expect_build")
            got_mode = common.file_mode_str(p.stat())
            if got_digest != digest or got_build != common.EXPECTED_KEXT_BUILD or got_mode != "0600":
                raise common.OpsError(
                    f"round-trip verification failed for {p}: digest={got_digest} build={got_build} mode={got_mode}"
                )
            entry["mode_after"] = got_mode
            entry["verified"] = True
        else:
            entry["verified"] = False

        results.append(entry)

    return {
        "command": "reseal",
        "dry_run": dry_run,
        "boot_args_source": source,
        "boot_args": canonical,
        "boot_args_sha256": digest,
        "configs": results,
    }


# --------------------------------------------------------------------------- #
# trust-sync (NMTrustList + AuxKC 5-kext guard)
# --------------------------------------------------------------------------- #

def _discover_auxkc_kext_bundle_paths(runner: common.CommandRunner) -> list[str]:
    """Collect existing AuxKC kext bundle paths + enforce all 5 required kexts."""
    auxkc = runner.path(common.AUXKC_PATH)
    discovered: dict[str, str] = {}
    if os.path.isfile(auxkc):
        res = runner.run([common.tool_bin("KMUTIL", "/usr/bin/kmutil"), "inspect", "--no-header", "-B", auxkc], timeout=20)
        if res.rc == 0:
            for row in common.parse_auxkc_inspect(res.stdout):
                if row["bundle_id"] and row["path"]:
                    discovered[row["bundle_id"]] = row["path"]

    # Ensure all 5 required kexts are represented
    for bid, default_path in common.AUXKC_KEXT_PATHS.items():
        if bid not in discovered:
            discovered[bid] = default_path

    # Validate every required kext bundle exists on disk under root
    missing_bundles = [
        bid for bid in common.REQUIRED_AUXKC_KEXTS
        if not os.path.isdir(runner.path(discovered[bid]))
    ]
    if missing_bundles:
        raise common.OpsError(
            f"AuxKC 5-kext guard refused: missing kext bundle(s) on disk: {', '.join(missing_bundles)}"
        )

    return [discovered[bid] for bid in sorted(discovered)]


def run_trust_sync(
    runner: common.CommandRunner,
    *,
    stage_dir: str | None = None,
    extra_binaries: Sequence[str] = (),
    rebuild_auxkc: bool = True,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Compute exact unique CDHashes, verify codesign --deep --strict, and
    optionally emit NMTrustList.kext + rebuild AuxKC with 5-kext guard."""
    gpu_root = os.path.abspath(stage_dir) if stage_dir else runner.path(common.PHXGPU_ROOT)
    if not os.path.isdir(gpu_root):
        raise common.OpsError(f"GPU tree not found: {gpu_root}")

    candidates: list[str] = []
    for rel in common.CORE_TRUST_IMAGES:
        p = os.path.join(gpu_root, rel)
        if not os.path.isfile(p):
            raise common.OpsError(f"required trust image missing: {p}")
        candidates.append(p)
    for rel in common.OPTIONAL_TRUST_IMAGES:
        p = os.path.join(gpu_root, rel)
        if os.path.isfile(p):
            candidates.append(p)
    for extra in extra_binaries:
        ep = os.path.abspath(extra)
        if not os.path.isfile(ep):
            raise common.OpsError(f"extra binary not found: {ep}")
        candidates.append(ep)

    unique_hashes: dict[str, list[str]] = {}
    verified_images: list[dict[str, Any]] = []

    for img_path in candidates:
        cs = runner.run([common.tool_bin("CODESIGN", "/usr/bin/codesign"), "--verify", "--deep", "--strict", img_path], timeout=20)
        if cs.rc != 0:
            raise common.OpsError(
                f"codesign --verify --deep --strict failed for {img_path}: {cs.stderr or cs.stdout}"
            )
        info = common.parse_macho_info(img_path)
        if not info.get("signed") or not info.get("cdhash20"):
            raise common.OpsError(f"image lacks valid CodeDirectory / CDHash: {img_path}")
        cd = info["cdhash20"]
        unique_hashes.setdefault(cd, []).append(img_path)
        verified_images.append({
            "path": img_path,
            "uuid": info.get("uuid"),
            "cdhash20": cd,
            "codesign_strict_ok": True,
        })

    sorted_hashes = sorted(unique_hashes.keys())
    plist_xml = common.render_trust_list_plist(sorted_hashes)

    # Compare against existing NMTrustList if present
    target_kext = runner.path(common.NMTRUST_LIST_KEXT)
    target_plist = os.path.join(target_kext, "Contents", "Info.plist")
    existing_hashes: list[str] = []
    if os.path.isfile(target_plist):
        try:
            existing_hashes = common.read_trust_list_cdhashes(target_plist)
        except Exception:
            existing_hashes = []

    stale_removed = sorted(set(existing_hashes) - set(sorted_hashes))
    newly_added = sorted(set(sorted_hashes) - set(existing_hashes))

    auxkc_cmd: list[str] = []
    if rebuild_auxkc:
        bundle_paths = _discover_auxkc_kext_bundle_paths(runner)
        # Ensure our 5 required kexts are all passed explicitly
        present_names = {os.path.basename(bp).replace(".kext", "") for bp in bundle_paths}
        missing_short = [n for n in common.REQUIRED_AUXKC_SHORT_NAMES if n not in present_names]
        if missing_short:
            raise common.OpsError(f"AuxKC 5-kext guard failed: missing {missing_short}")
        auxkc_cmd = [
            common.tool_bin("KMUTIL", "/usr/bin/kmutil"), "create", "--arch", "x86_64",
            "--new", "aux",
            "--boot-path", runner.path("/System/Library/KernelCollections/BootKernelExtensions.kc"),
            "--system-path", runner.path("/System/Library/KernelCollections/SystemKernelExtensions.kc"),
            "--aux-path", runner.path(common.AUXKC_PATH),
        ]
        for bp in bundle_paths:
            auxkc_cmd.extend(["--bundle-path", runner.path(bp)])

    applied = False
    if not dry_run:
        contents_dir = os.path.join(target_kext, "Contents")
        os.makedirs(contents_dir, exist_ok=True)
        fd, tmp_plist = tempfile.mkstemp(prefix=".Info.plist.", dir=contents_dir)
        try:
            os.fchmod(fd, 0o644)
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                fh.write(plist_xml)
                fh.flush()
                os.fsync(fh.fileno())
            lint = runner.run([common.tool_bin("PLUTIL", "/usr/bin/plutil"), "-lint", tmp_plist], timeout=10)
            if lint.rc != 0:
                raise common.OpsError(f"generated NMTrustList Info.plist failed plutil -lint: {lint.stderr or lint.stdout}")
            os.replace(tmp_plist, target_plist)
        except Exception:
            if os.path.exists(tmp_plist):
                os.unlink(tmp_plist)
            raise

        # Re-sign the generated NMTrustList.kext ad-hoc so kmutil accepts it
        sign_res = runner.run([common.tool_bin("CODESIGN", "/usr/bin/codesign"), "--force", "--sign", "-", target_kext], timeout=20)
        if sign_res.rc != 0:
            raise common.OpsError(f"codesign NMTrustList.kext failed: {sign_res.stderr or sign_res.stdout}")

        if rebuild_auxkc and auxkc_cmd:
            km_res = runner.run(auxkc_cmd, timeout=180)
            if km_res.rc != 0:
                raise common.OpsError(f"kmutil create aux failed: {km_res.stderr or km_res.stdout}")
        applied = True

    return {
        "command": "trust-sync",
        "dry_run": dry_run,
        "applied": applied,
        "gpu_root": gpu_root,
        "target_kext": target_kext,
        "unique_cdhash_count": len(sorted_hashes),
        "cdhashes": sorted_hashes,
        "added": newly_added,
        "stale_removed": stale_removed,
        "verified_images": verified_images,
        "auxkc_rebuild_planned": rebuild_auxkc,
        "auxkc_command": auxkc_cmd,
    }


# --------------------------------------------------------------------------- #
# Atomic swap & rollback using renamex_np(RENAME_SWAP)
# --------------------------------------------------------------------------- #

def _preflight_swap_state(runner: common.CommandRunner, *, skip_live_checks: bool = False) -> dict[str, Any]:
    if skip_live_checks:
        return {"skipped": True, "windowserver_pid": None, "faults": {}, "nvrm610_inode": None}

    ws_pid = inspect_ops.read_windowserver_pid(runner)
    if ws_pid is None:
        raise common.OpsError("pre-flight failed: WindowServer PID not found")

    fault_chk, faults = inspect_ops.check_fault_sysctls(runner)
    if fault_chk.status == "FAIL":
        raise common.OpsError(f"pre-flight failed: {fault_chk.summary}")

    nvrm_path = runner.path(common.NVRM610_CONF_REAL)
    nvrm_ino = os.stat(nvrm_path).st_ino if os.path.exists(nvrm_path) else None
    return {
        "skipped": False,
        "windowserver_pid": ws_pid,
        "faults": faults,
        "nvrm610_inode": nvrm_ino,
    }


def _postflight_swap_assert(
    runner: common.CommandRunner,
    pre: dict[str, Any],
    *,
    skip_live_checks: bool = False,
) -> dict[str, Any]:
    if skip_live_checks or pre.get("skipped"):
        return {"skipped": True, "ok": True}

    ws_after = inspect_ops.read_windowserver_pid(runner)
    if ws_after != pre["windowserver_pid"]:
        raise common.OpsError(
            f"post-flight failed: WindowServer PID changed ({pre['windowserver_pid']} -> {ws_after})"
        )

    fault_chk, faults_after = inspect_ops.check_fault_sysctls(runner)
    if fault_chk.status == "FAIL":
        raise common.OpsError(f"post-flight failed: {fault_chk.summary}")

    nvrm_path = runner.path(common.NVRM610_CONF_REAL)
    ino_after = os.stat(nvrm_path).st_ino if os.path.exists(nvrm_path) else None
    if pre["nvrm610_inode"] is not None and ino_after != pre["nvrm610_inode"]:
        raise common.OpsError(
            f"post-flight failed: nvrm610.conf inode changed ({pre['nvrm610_inode']} -> {ino_after})"
        )

    return {
        "skipped": False,
        "ok": True,
        "windowserver_pid": ws_after,
        "faults": faults_after,
        "nvrm610_inode": ino_after,
    }


def _atomic_swap_entry(
    staged_src: str,
    live_dst: str,
    backup_slot: str,
) -> dict[str, Any]:
    """Copy ``staged_src`` to a sibling staging path on ``live_dst``'s volume,
    atomically swap with ``renamex_np(RENAME_SWAP)``, and move the displaced old
    inode into ``backup_slot``.
    """
    live_parent = os.path.dirname(os.path.abspath(live_dst))
    if not os.path.exists(live_dst):
        raise common.OpsError(f"live target does not exist for atomic swap: {live_dst}")

    old_ino = os.lstat(live_dst).st_ino
    is_dir = os.path.isdir(staged_src)
    sibling_tmp = os.path.join(live_parent, f".nullarc-swap.{os.getpid()}.{os.path.basename(live_dst)}")
    if os.path.exists(sibling_tmp):
        shutil.rmtree(sibling_tmp) if os.path.isdir(sibling_tmp) else os.unlink(sibling_tmp)

    if is_dir:
        shutil.copytree(staged_src, sibling_tmp, symlinks=True)
    else:
        shutil.copy2(staged_src, sibling_tmp)

    new_ino = os.lstat(sibling_tmp).st_ino
    common.renamex_swap(sibling_tmp, live_dst)

    # After swap: live_dst now has new_ino; sibling_tmp holds the displaced old_ino
    live_ino_after = os.lstat(live_dst).st_ino
    displaced_ino = os.lstat(sibling_tmp).st_ino
    if live_ino_after != new_ino or displaced_ino != old_ino:
        raise common.OpsError(
            f"atomic swap inode assertion failed for {live_dst}: "
            f"expected live={new_ino}/old={old_ino}, got live={live_ino_after}/old={displaced_ino}"
        )

    os.makedirs(os.path.dirname(backup_slot), exist_ok=True)
    if os.path.exists(backup_slot):
        shutil.rmtree(backup_slot) if os.path.isdir(backup_slot) else os.unlink(backup_slot)
    shutil.move(sibling_tmp, backup_slot)

    return {
        "live_target": live_dst,
        "backup_path": backup_slot,
        "kind": "bundle" if is_dir else "dylib",
        "inode_before": old_ino,
        "inode_after": live_ino_after,
    }


def run_swap(
    runner: common.CommandRunner,
    *,
    bundle: str | None = None,
    dylibs: Sequence[str] = (),
    backup_dir: str,
    dry_run: bool = True,
    skip_live_checks: bool = False,
    allow_unlisted_cdhash: bool = False,
) -> dict[str, Any]:
    """Atomically swap staged NVMTLDriver.bundle and/or dylibs using ``renamex_np(RENAME_SWAP)``."""
    if not bundle and not dylibs:
        raise common.OpsError("swap requires at least --bundle or --dylib")

    backup_abs = os.path.abspath(backup_dir)
    if not dry_run and os.path.exists(backup_abs) and os.listdir(backup_abs):
        raise common.OpsError(f"backup-dir already exists and is non-empty: {backup_abs}")

    # 1. Pre-flight live safety gate
    pre = _preflight_swap_state(runner, skip_live_checks=skip_live_checks)

    # 2. Load NMTrustList CDHashes (unless explicitly waived for staged-before-trust-sync dry runs)
    trust_plist = runner.path(common.NMTRUST_LIST_KEXT + "/Contents/Info.plist")
    trust_hashes: set[str] = set()
    if os.path.isfile(trust_plist):
        try:
            trust_hashes = set(common.read_trust_list_cdhashes(trust_plist))
        except Exception:
            trust_hashes = set()

    plan: list[dict[str, Any]] = []

    if bundle:
        b_abs = os.path.abspath(bundle)
        if not os.path.isdir(b_abs):
            raise common.OpsError(f"staged bundle directory not found: {b_abs}")
        live_bundle = runner.path(common.LIVE_BUNDLE_REAL)
        if os.path.realpath(b_abs) == os.path.realpath(live_bundle):
            raise common.OpsError("refusing in-place swap: staged bundle resolves to live bundle")
        cs = runner.run([common.tool_bin("CODESIGN", "/usr/bin/codesign"), "--verify", "--deep", "--strict", b_abs], timeout=20)
        if cs.rc != 0:
            raise common.OpsError(f"staged bundle failed codesign --verify --deep --strict: {cs.stderr or cs.stdout}")
        exe_path = os.path.join(b_abs, "Contents", "MacOS", "NVMTLDriver")
        macho = common.parse_macho_info(exe_path) if os.path.isfile(exe_path) else {}
        cd = macho.get("cdhash20")
        in_trust = (cd in trust_hashes) if (cd and trust_hashes) else None
        if trust_hashes and cd and not in_trust and not allow_unlisted_cdhash:
            raise common.OpsError(
                f"staged bundle CDHash {cd} is not present in NMTrustList.kext "
                "(run trust-sync first or pass --allow-unlisted-cdhash for staged workflows)"
            )
        plan.append({
            "kind": "bundle",
            "staged": b_abs,
            "live_target": live_bundle,
            "backup_slot": os.path.join(backup_abs, "NVMTLDriver.bundle"),
            "cdhash20": cd,
            "in_nmtrust_list": in_trust,
        })

    for dylib in dylibs:
        d_abs = os.path.abspath(dylib)
        if not os.path.isfile(d_abs):
            raise common.OpsError(f"staged dylib not found: {d_abs}")
        base = os.path.basename(d_abs)
        live_dylib = runner.path(common.LIVE_NVMTL_REAL + "/" + base)
        if os.path.realpath(d_abs) == os.path.realpath(live_dylib):
            raise common.OpsError(f"refusing in-place swap for {base}")
        cs = runner.run([common.tool_bin("CODESIGN", "/usr/bin/codesign"), "--verify", "--deep", "--strict", d_abs], timeout=20)
        if cs.rc != 0:
            raise common.OpsError(f"staged dylib {base} failed codesign --verify --deep --strict: {cs.stderr or cs.stdout}")
        macho = common.parse_macho_info(d_abs)
        cd = macho.get("cdhash20")
        in_trust = (cd in trust_hashes) if (cd and trust_hashes) else None
        if trust_hashes and cd and not in_trust and not allow_unlisted_cdhash:
            raise common.OpsError(
                f"staged dylib {base} CDHash {cd} is not present in NMTrustList.kext"
            )
        plan.append({
            "kind": "dylib",
            "staged": d_abs,
            "live_target": live_dylib,
            "backup_slot": os.path.join(backup_abs, "nvmtl", base),
            "cdhash20": cd,
            "in_nmtrust_list": in_trust,
        })

    swapped: list[dict[str, Any]] = []
    manifest_path = os.path.join(backup_abs, "swap-manifest.json")
    post: dict[str, Any] = {"skipped": True, "ok": True}

    if not dry_run:
        os.makedirs(backup_abs, exist_ok=True)
        for item in plan:
            rec = _atomic_swap_entry(item["staged"], item["live_target"], item["backup_slot"])
            rec["cdhash20"] = item["cdhash20"]
            swapped.append(rec)

        manifest = {
            "schema": "nullarc-ctl-swap/1",
            "created_utc": common.utc_now_iso(),
            "root": runner.root or "/",
            "backup_dir": backup_abs,
            "preflight": pre,
            "items": swapped,
        }
        pathlib.Path(manifest_path).write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        post = _postflight_swap_assert(runner, pre, skip_live_checks=skip_live_checks)

    return {
        "command": "swap",
        "dry_run": dry_run,
        "backup_dir": backup_abs,
        "manifest_path": manifest_path,
        "preflight": pre,
        "postflight": post,
        "plan": plan,
        "swapped": swapped,
    }


def run_rollback(
    runner: common.CommandRunner,
    *,
    backup_dir: str,
    dry_run: bool = True,
    skip_live_checks: bool = False,
) -> dict[str, Any]:
    """Atomically restore every bundle/dylib from a swap backup directory via ``renamex_np(RENAME_SWAP)``."""
    backup_abs = os.path.abspath(backup_dir)
    manifest_path = os.path.join(backup_abs, "swap-manifest.json")
    if not os.path.isfile(manifest_path):
        raise common.OpsError(f"swap-manifest.json not found in {backup_abs}")

    manifest = json.loads(pathlib.Path(manifest_path).read_text(encoding="utf-8"))
    if manifest.get("schema") != "nullarc-ctl-swap/1":
        raise common.OpsError(f"unsupported swap manifest schema: {manifest.get('schema')!r}")

    pre = _preflight_swap_state(runner, skip_live_checks=skip_live_checks)
    items = manifest.get("items") or []
    restored: list[dict[str, Any]] = []

    for item in items:
        b_path = item["backup_path"]
        live_target = item["live_target"]
        if not os.path.exists(b_path):
            raise common.OpsError(f"backup artifact missing: {b_path}")
        if not os.path.exists(live_target):
            raise common.OpsError(f"live target missing for atomic rollback: {live_target}")

        rec = {
            "live_target": live_target,
            "backup_path": b_path,
            "kind": item.get("kind"),
            "dry_run": dry_run,
        }
        if not dry_run:
            displaced_slot = os.path.join(backup_abs, "rolled-back", os.path.basename(live_target))
            swap_res = _atomic_swap_entry(b_path, live_target, displaced_slot)
            rec.update(swap_res)
        restored.append(rec)

    post = _postflight_swap_assert(runner, pre, skip_live_checks=skip_live_checks) if not dry_run else {"skipped": True, "ok": True}
    return {
        "command": "rollback",
        "dry_run": dry_run,
        "backup_dir": backup_abs,
        "manifest_path": manifest_path,
        "preflight": pre,
        "postflight": post,
        "restored": restored,
    }
