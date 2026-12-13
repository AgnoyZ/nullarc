# SPDX-License-Identifier: MIT
"""Install, upgrade, uninstall and one-click rollback.

The mutating paths are deliberately conservative:

* the Metal plugin is *signed in a private staging copy* and swapped into
  place with ``rename(2)`` so the live binary is never overwritten or signed
  in place;
* ``nvrm610.conf`` is written in place with ``truncate+write`` so its inode
  (and therefore every hardlink/alias to it) survives;
* the auxiliary kernel collection is rebuilt into a new file, inspected for
  every pre-existing third-party kext, and only then published;
* every path is snapshotted (bytes + inode + mode) before it is touched, and
  any failure runs the generated rollback in reverse order.
"""

from __future__ import annotations

import os
import plistlib
import shutil
import stat
from dataclasses import dataclass, field
from typing import Any, Iterable

from . import model
from .manifest import Entry, Manifest, RollbackError, Transaction, restore_manifest

# Execution order.  nvrm-conf and nvmtl are applied before the AuxKC rebuild
# so a kmutil failure exercises the automatic rollback of both.
INSTALL_ORDER = ("nvrm-conf", "nvmtl", "phxaccel", "daemons", "phxbringup-efi")
UNINSTALL_ORDER = ("daemons", "nvrm-conf", "nvmtl", "phxaccel", "phxbringup-efi")
COMPONENT_LABEL = {
    "nvrm-conf": "nvrm610.conf (in place, same inode)",
    "nvmtl": "NVMTLDriver.bundle + /Library/GPUBundles aliases",
    "phxaccel": "PhxAccel.kext + Auxiliary kernel collection",
    "daemons": "LaunchDaemons + NullArc support scripts",
    "phxbringup-efi": "EFI/OC/Kexts/PhxBringup.kext",
}


class InstallError(RuntimeError):
    pass


@dataclass
class Context:
    root: str = ""
    runner: model.Runner = field(default_factory=lambda: model.Runner(""))
    stage_dir: str = ""
    backup_root: str = ""
    dry_run: bool = False
    verbose: bool = False
    efi_device: str = "disk0s1"
    efi_mount: str | None = None
    require_ocvalidate: bool = True

    def r(self, live_path: str) -> str:
        return model.rooted(self.root, live_path)

    def say(self, message: str) -> None:
        print(message, flush=True)


# --------------------------------------------------------------------------- #
# Stage resolution
# --------------------------------------------------------------------------- #

def _first(ctx: Context, rels: Iterable[str]) -> str | None:
    for rel in rels:
        path = os.path.join(ctx.stage_dir, rel)
        if os.path.lexists(path):
            return path
    return None


def stage_nvrm(ctx: Context) -> str | None:
    return _first(ctx, ("nvmtl/nvrm610.conf", "PhxGPU/nvmtl/nvrm610.conf", "nvrm610.conf"))


def stage_plugin(ctx: Context) -> str | None:
    return _first(ctx, ("NVMTLDriver.bundle", "PhxGPU/NVMTLDriver.bundle"))


def stage_vcnvt(ctx: Context) -> str | None:
    return _first(ctx, ("nvmtl/libphxvcnvt.dylib", "PhxGPU/nvmtl/libphxvcnvt.dylib",
                        "libphxvcnvt.dylib"))


def stage_phxaccel(ctx: Context) -> str | None:
    return _first(ctx, ("PhxAccel.kext", "Library/Extensions/PhxAccel.kext"))


def stage_efi_kext(ctx: Context) -> str | None:
    return _first(ctx, ("EFI/OC/Kexts/PhxBringup.kext", "PhxBringup.kext"))


def stage_daemon(ctx: Context, name: str) -> str | None:
    return _first(ctx, ("LaunchDaemons/" + name, name, "gpu/" + name))


def stage_script(ctx: Context, name: str) -> str | None:
    return _first(ctx, ("NullArc/" + name, "scripts/" + name,
                        "Library/Application Support/NullArc/" + name, name))


# --------------------------------------------------------------------------- #
# Small filesystem helpers
# --------------------------------------------------------------------------- #

def _swap_dir(src: str, target: str) -> int:
    """Replace ``target`` with a fresh copy of ``src``; return the new inode."""
    parent = os.path.dirname(target)
    model.ensure_dir(parent)
    pid = os.getpid()
    tmp = "%s.nullarc-new.%d" % (target, pid)
    old = "%s.nullarc-old.%d" % (target, pid)
    model.remove_path(tmp)
    model.remove_path(old)
    model.copy_tree(src, tmp)
    if os.path.lexists(target):
        os.rename(target, old)
    try:
        os.rename(tmp, target)
    except OSError:
        if os.path.lexists(old) and not os.path.lexists(target):
            os.rename(old, target)
        model.remove_path(tmp)
        raise
    model.remove_path(old)
    return os.stat(target).st_ino


def _install_file(src: str, target: str, mode: int = 0o644) -> int:
    model.ensure_dir(os.path.dirname(target))
    tmp = "%s.nullarc-new.%d" % (target, os.getpid())
    model.remove_path(tmp)
    shutil.copy2(src, tmp)
    os.chmod(tmp, mode)
    os.replace(tmp, target)
    model.apply_owner(target, 0, 0)
    return os.stat(target).st_ino


def _remove_apple_double(root: str) -> None:
    for dirpath, _dirnames, filenames in os.walk(root):
        for name in filenames:
            if name.startswith("._"):
                try:
                    os.unlink(os.path.join(dirpath, name))
                except OSError:
                    pass


def _copy_bundle(ctx: Context, src: str, target: str) -> None:
    """Copy a bundle without creating AppleDouble ``._*`` files."""
    ditto = ctx.runner.resolve("DITTO_BIN")
    if ditto and not ctx.dry_run:
        res = ctx.runner.run("DITTO_BIN", ["--noextattr", src, target],
                             check=False, mutating=True)
        if res.ok:
            return
        model.remove_path(target)
    model.copy_tree(src, target)
    _remove_apple_double(target)


def _sha(path: str) -> str:
    return model.sha256_file(path)


def _binary_sha(bundle: str, name: str) -> str:
    return _sha(os.path.join(bundle, "Contents/MacOS", name))


# --------------------------------------------------------------------------- #
# Preflight
# --------------------------------------------------------------------------- #

def _stage_requirements(component: str) -> list[str]:
    return {
        "nvrm-conf": ["nvrm610.conf"],
        "nvmtl": ["NVMTLDriver.bundle"],
        "phxaccel": ["PhxAccel.kext"],
        "phxbringup-efi": ["PhxBringup.kext"],
        "daemons": [],
    }[component]


def preflight(ctx: Context, components: Iterable[str]) -> None:
    components = list(components)
    if not os.path.isdir(ctx.stage_dir):
        raise InstallError("stage directory not found: %s" % ctx.stage_dir)

    missing: list[str] = []
    for component in components:
        if component == "nvmtl":
            if stage_plugin(ctx) is None:
                missing.append("NVMTLDriver.bundle")
        elif component == "nvrm-conf":
            if stage_nvrm(ctx) is None:
                missing.append("nvrm610.conf")
        elif component == "phxaccel":
            if stage_phxaccel(ctx) is None:
                missing.append("PhxAccel.kext")
        elif component == "phxbringup-efi":
            if stage_efi_kext(ctx) is None:
                missing.append("PhxBringup.kext")
        elif component == "daemons":
            present = [n for n in model.NULLARC_DAEMONS if stage_daemon(ctx, n)]
            for name in model.NULLARC_DAEMON_SCRIPTS:
                if stage_script(ctx, name):
                    present.append(name)
            if not present:
                ctx.say("  [plan] daemons: no staged daemon files, component skipped")
    if missing:
        raise InstallError("stage directory is missing: %s" % ", ".join(sorted(set(missing))))

    if ctx.require_ocvalidate and "phxbringup-efi" in components and not ctx.dry_run:
        if ctx.runner.resolve("OCVALIDATE_BIN") is None:
            raise InstallError("ocvalidate is required to install the EFI kext "
                               "(set OCVALIDATE_BIN or pass --no-ocvalidate)")

    # Read-only stage validation.
    for name in model.NULLARC_DAEMONS:
        src = stage_daemon(ctx, name)
        if src:
            res = model.plutil_lint(ctx.runner, src)
            if not res.ok:
                raise InstallError("staged plist fails plutil -lint: %s (%s)" % (
                    src, (res.stderr or res.stdout).strip()))
    for component, path, label in (
            ("nvmtl", stage_plugin(ctx), "NVMTLDriver.bundle"),
            ("phxaccel", stage_phxaccel(ctx), "PhxAccel.kext"),
            ("phxbringup-efi", stage_efi_kext(ctx), "PhxBringup.kext")):
        if component in components and path:
            res = model.codesign_verify(ctx.runner, path, deep=True)
            if not res.ok:
                raise InstallError("staged %s does not pass codesign --verify --deep --strict: %s" % (
                    label, (res.stderr or res.stdout).strip()))

    # SIP is checked before the transaction creates a single file.  A dry run
    # never mutates, so it is allowed to report the plan regardless.
    if "phxaccel" in components:
        model.require_sip_relaxed(ctx.runner, "modify the Auxiliary kernel collection")


# --------------------------------------------------------------------------- #
# Component steps
# --------------------------------------------------------------------------- #

def step_nvrm(ctx: Context, txn: Transaction) -> dict[str, Any]:
    src = stage_nvrm(ctx)
    assert src is not None
    canonical = ctx.r(model.NVRM_CONF)
    alias = ctx.r(model.NVRM_CONF_ALIAS)
    if ctx.dry_run:
        ctx.say("  [plan] nvrm610.conf: write %s in place (same inode) from %s" % (
            model.NVRM_CONF, src))
        return {"step": "nvrm-conf", "planned": True}
    existed = os.path.exists(canonical)
    before_inode = os.stat(canonical).st_ino if existed else 0
    before_sha = _sha(canonical) if existed else ""
    txn.snapshot_hardlink_pair("nvrm-conf", model.NVRM_CONF, model.NVRM_CONF_ALIAS)
    # snapshot_hardlink_pair already snapshots the canonical path.
    data = open(src, "rb").read()
    mode = stat.S_IMODE(os.stat(canonical).st_mode) if existed else 0o644
    after_inode = model.write_in_place(canonical, data, mode)
    if existed and after_inode != before_inode:
        raise InstallError("nvrm610.conf inode changed (%d -> %d)" % (before_inode, after_inode))
    new_sha = _sha(canonical)
    if new_sha != _sha(src):
        raise InstallError("nvrm610.conf content did not match the staged file")
    if os.path.exists(alias):
        if _sha(alias) != new_sha:
            raise InstallError("nvrm610.conf hardlink partner did not see the update")
        if existed and os.stat(alias).st_ino != after_inode:
            raise InstallError("nvrm610.conf hardlink partner lost its inode link")
    ctx.say("  [ok] nvrm610.conf written in place (inode %d preserved)" % after_inode)
    return {"step": "nvrm-conf", "inode": after_inode, "before_inode": before_inode,
            "before_sha256": before_sha, "sha256": new_sha}


def _sign_stage_plugin(ctx: Context, txn: Transaction, src: str) -> str:
    work = os.path.join(txn.backup_dir, "staged", "NVMTLDriver.bundle")
    model.remove_path(work)
    model.copy_tree(src, work)
    sign = ctx.runner.run("CODESIGN_BIN", ["--force", "--sign", "-", work],
                          check=False, mutating=True)
    if not sign.ok:
        raise InstallError("codesign --force --sign - failed in stage: %s" % (
            (sign.stderr or sign.stdout).strip()))
    verify = ctx.runner.run("CODESIGN_BIN", ["--verify", "--deep", "--strict", work], check=False)
    if not verify.ok:
        raise InstallError("staged NVMTLDriver.bundle failed codesign verification: %s" % (
            (verify.stderr or verify.stdout).strip()))
    return work


def step_nvmtl(ctx: Context, txn: Transaction) -> dict[str, Any]:
    src = stage_plugin(ctx)
    assert src is not None
    target = ctx.r(model.PLUGIN_BUNDLE)
    alias = ctx.r(model.PLUGIN_ALIAS)
    if ctx.dry_run:
        ctx.say("  [plan] nvmtl: sign a private copy, verify in stage, swap %s "
                "with rename(2) (new inode), ensure alias %s" % (model.PLUGIN_BUNDLE,
                                                                 model.PLUGIN_ALIAS))
        return {"step": "nvmtl", "planned": True}
    work = _sign_stage_plugin(ctx, txn, src)
    before_inode = os.stat(target).st_ino if os.path.exists(target) else 0
    txn.snapshot("nvmtl", model.PLUGIN_BUNDLE)
    txn.snapshot("nvmtl", model.PLUGIN_ALIAS)
    after_inode = _swap_dir(work, target)
    if before_inode and after_inode == before_inode:
        raise InstallError("NVMTLDriver.bundle was not replaced with a new inode")
    if _binary_sha(target, "NVMTLDriver") != _binary_sha(work, "NVMTLDriver"):
        raise InstallError("installed NVMTLDriver does not match the staged binary")

    # The /Library/GPUBundles alias must resolve to the PhxGPU bundle.
    desired = os.path.realpath(target)
    if model.kind_of(alias) == "symlink" and model.realpath_or_none(alias) == desired:
        pass
    else:
        txn.snapshot("nvmtl", model.PLUGIN_ALIAS)
        model.remove_path(alias)
        model.ensure_dir(os.path.dirname(alias))
        os.symlink(target, alias)
        if model.realpath_or_none(alias) != desired:
            raise InstallError("NVMTLDriver alias does not resolve to the installed bundle")

    vcnvt_report = None
    vcnvt = stage_vcnvt(ctx)
    if vcnvt:
        vtarget = ctx.r(model.PHXVCNVT)
        txn.snapshot("nvmtl", model.PHXVCNVT)
        _install_file(vcnvt, vtarget, 0o755)
        vcnvt_report = {"path": model.PHXVCNVT, "sha256": _sha(vtarget)}
        ctx.say("  [ok] libphxvcnvt.dylib installed")
    ctx.say("  [ok] NVMTLDriver.bundle swapped (inode %d -> %d)" % (before_inode, after_inode))
    return {"step": "nvmtl", "before_inode": before_inode, "inode": after_inode,
            "alias": model.PLUGIN_ALIAS, "vcnvt": vcnvt_report}


def _repo_bundle_ids(ctx: Context) -> dict[str, dict[str, str]]:
    """Bundle ids of kexts currently in the AuxKC repositories (read-only)."""
    found: dict[str, dict[str, str]] = {}
    repos = (ctx.r("/Library/Extensions"),
             ctx.r("/Library/Apple/System/Library/Extensions"))
    for repo in repos:
        try:
            names = sorted(os.listdir(repo))
        except OSError:
            continue
        for name in names:
            if not name.endswith(".kext"):
                continue
            info_path = os.path.join(repo, name, "Contents/Info.plist")
            try:
                with open(info_path, "rb") as fh:
                    info = plistlib.load(fh)
            except (OSError, plistlib.InvalidFileException):
                continue
            bundle_id = info.get("CFBundleIdentifier")
            if bundle_id:
                found[bundle_id] = {"version": str(info.get("CFBundleVersion", "")),
                                    "path": os.path.join(repo, name)}
    return found


def _preserved_before_auxkc(ctx: Context) -> dict[str, dict[str, str]]:
    kc = ctx.r(model.AUXKC)
    if os.path.exists(kc):
        try:
            return model.preserved_kexts(model.kmutil_inspect(ctx.runner, kc))
        except model.ToolError as exc:
            raise InstallError("cannot inspect the existing Auxiliary kernel collection: %s" % exc)
    return model.preserved_kexts(_repo_bundle_ids(ctx))


def step_phxaccel(ctx: Context, txn: Transaction) -> dict[str, Any]:
    src = stage_phxaccel(ctx)
    assert src is not None
    if ctx.dry_run:
        ctx.say("  [plan] phxaccel: install PhxAccel.kext, rebuild AuxKC preserving all "
                "non-nullarc third-party kexts")
        return {"step": "phxaccel", "planned": True}
    preserved = _preserved_before_auxkc(ctx)
    preserved_ids = sorted(preserved)
    txn.snapshot("phxaccel", model.PHXACCEL_KEXT)
    txn.snapshot("phxaccel", model.AUXKC)

    # Stage the kext beside its destination, verify it, then rename it in.
    target = ctx.r(model.PHXACCEL_KEXT)
    staged = target + ".nullarc-new.%d" % os.getpid()
    model.remove_path(staged)
    model.copy_tree(src, staged)
    model.apply_owner(staged, 0, 0)
    for dirpath, dirnames, filenames in os.walk(staged):
        for name in dirnames + filenames:
            p = os.path.join(dirpath, name)
            try:
                os.chmod(p, stat.S_IMODE(os.lstat(p).st_mode) & ~0o022)
            except OSError:
                pass
    verify = model.codesign_verify(ctx.runner, staged, deep=True)
    if not verify.ok:
        model.remove_path(staged)
        raise InstallError("staged PhxAccel.kext failed codesign verification")
    model.remove_path(target)
    os.rename(staged, target)
    model.apply_owner(target, 0, 0)

    new_kc = ctx.r(model.AUXKC) + ".nullarc-new.%d" % os.getpid()
    model.remove_path(new_kc)
    try:
        result = model.kmutil_create_aux(ctx.runner, ctx.root, new_kc, include_phxaccel=True)
        if not result.ok:
            raise InstallError("kmutil create failed: %s" % (
                (result.stderr or result.stdout).strip()))
        if not os.path.exists(new_kc):
            raise InstallError("kmutil create reported success but produced no collection")
        entries = model.kmutil_inspect(ctx.runner, new_kc)
        missing = [bid for bid in preserved_ids if bid not in entries]
        if "com.luuumi.PhxAccel" not in entries:
            missing.append("com.luuumi.PhxAccel")
        if missing:
            raise InstallError("AuxKC rebuild dropped required kext(s): %s -- refusing to publish" %
                               ", ".join(missing))
        os.replace(new_kc, ctx.r(model.AUXKC))
    finally:
        model.remove_path(new_kc)
    ctx.say("  [ok] AuxKC rebuilt, preserved: %s" % (", ".join(preserved_ids) or "(none)"))
    return {"step": "phxaccel", "preserved": preserved_ids, "path": model.AUXKC}


def step_daemons(ctx: Context, txn: Transaction) -> dict[str, Any]:
    installed_plists: list[str] = []
    skipped: list[str] = []
    for name in model.NULLARC_DAEMONS:
        src = stage_daemon(ctx, name)
        if not src:
            skipped.append(name)
            continue
        if ctx.dry_run:
            ctx.say("  [plan] daemon %s -> /Library/LaunchDaemons/%s" % (src, name))
            continue
        dest = ctx.r(model.LAUNCHDAEMONS + "/" + name)
        txn.snapshot("daemons", model.LAUNCHDAEMONS + "/" + name)
        _install_file(src, dest, 0o644)
        installed_plists.append(name)

    scripts: list[str] = []
    for name in model.NULLARC_DAEMON_SCRIPTS:
        src = stage_script(ctx, name)
        if not src:
            continue
        if ctx.dry_run:
            ctx.say("  [plan] support script %s -> %s/%s" % (src, model.NULLARC_SUPPORT, name))
            continue
        txn.snapshot("daemons", model.NULLARC_SUPPORT)
        dest = ctx.r(model.NULLARC_SUPPORT + "/" + name)
        _install_file(src, dest, 0o755)
        scripts.append(name)

    if not ctx.dry_run and not ctx.root:
        # Only on a real root; offline roots have no launchd.
        for name in installed_plists:
            label = name[:-len(".plist")] if name.endswith(".plist") else name
            ctx.runner.run("LAUNCHCTL_BIN", ["bootout", "system/" + label],
                           check=False, mutating=True)
            ctx.runner.run("LAUNCHCTL_BIN", ["bootstrap", "system",
                                            ctx.r(model.LAUNCHDAEMONS + "/" + name)],
                           check=False, mutating=True)
    if not ctx.dry_run:
        ctx.say("  [ok] daemons installed: %s; scripts: %s; skipped: %s" % (
            ", ".join(installed_plists) or "(none)", ", ".join(scripts) or "(none)",
            ", ".join(skipped) or "(none)"))
    return {"step": "daemons", "plists": installed_plists, "scripts": scripts, "skipped": skipped}


class _EfiMount:
    def __init__(self, ctx: Context):
        self.ctx = ctx
        self.path = ""
        self.mounted_by_us = False

    def __enter__(self) -> "_EfiMount":
        explicit = bool(self.ctx.efi_mount)
        if explicit:
            self.path = self.ctx.efi_mount
        else:
            self.path = self.ctx.r("/Volumes/EFI")
        if explicit:
            if not os.path.isdir(os.path.join(self.path, "EFI/OC")):
                raise InstallError("--efi-mount %s has no EFI/OC" % self.path)
            return self
        if self.ctx.root:
            # Offline fake root: there is no mount table, a directory is enough.
            if os.path.isdir(os.path.join(self.path, "EFI/OC")):
                return self
            raise InstallError("EFI is not present at %s (fake root); pass --efi-mount" % self.path)
        # Live root: a stale /Volumes/EFI directory is not a mounted volume.
        if os.path.ismount(self.path) and os.path.isdir(os.path.join(self.path, "EFI/OC")):
            return self
        result = self.ctx.runner.run("DISKUTIL_BIN", ["mount", self.ctx.efi_device],
                                     check=False, mutating=True)
        if not result.ok:
            raise InstallError("diskutil mount %s failed: %s" % (
                self.ctx.efi_device, (result.stderr or result.stdout).strip()))
        self.mounted_by_us = True
        # diskutil prints the mount point on its last line.
        for line in reversed(result.stdout.splitlines()):
            if line.strip().startswith("/Volumes/"):
                self.path = line.strip()
                break
        if not os.path.isdir(os.path.join(self.path, "EFI/OC")):
            raise InstallError("mounted %s but found no EFI/OC on it" % self.ctx.efi_device)
        return self

    def remount(self) -> None:
        if not self.mounted_by_us:
            return
        self.ctx.runner.run("DISKUTIL_BIN", ["unmount", self.path], check=False, mutating=True)
        self.ctx.runner.run("DISKUTIL_BIN", ["mount", self.ctx.efi_device], check=False,
                            mutating=True)

    def __exit__(self, exc_type, exc, tb) -> None:
        if self.mounted_by_us:
            self.ctx.runner.run("DISKUTIL_BIN", ["unmount", self.path], check=False, mutating=True)
        return None


def step_efi(ctx: Context, txn: Transaction) -> dict[str, Any]:
    src = stage_efi_kext(ctx)
    assert src is not None
    if ctx.dry_run:
        ctx.say("  [plan] phxbringup-efi: mount %s (cold), ditto --noextattr, plutil -lint, "
                "ocvalidate, read back SHA/UUID/codesign, unmount" % ctx.efi_device)
        return {"step": "phxbringup-efi", "planned": True}

    with _EfiMount(ctx) as efi:
        config = os.path.join(efi.path, "EFI/OC/config.plist")
        if os.path.exists(config):
            lint = model.plutil_lint(ctx.runner, config)
            if not lint.ok:
                raise InstallError("EFI config.plist fails plutil -lint")
            if ctx.require_ocvalidate:
                ocv = ctx.runner.run("OCVALIDATE_BIN", [config], check=False)
                if not ocv.ok:
                    raise InstallError("ocvalidate rejected the EFI config.plist: %s" % (
                        (ocv.stderr or ocv.stdout).strip()))
        info_plist = os.path.join(src, "Contents/Info.plist")
        lint = model.plutil_lint(ctx.runner, info_plist)
        if not lint.ok:
            raise InstallError("staged PhxBringup Info.plist fails plutil -lint")

        target = os.path.join(efi.path, "EFI/OC/Kexts/PhxBringup.kext")
        rel = "/" + os.path.relpath(target, ctx.root) if ctx.root else target
        txn.snapshot("phxbringup-efi", rel)
        temp = target + ".nullarc-new.%d" % os.getpid()
        model.remove_path(temp)
        _copy_bundle(ctx, src, temp)
        if model.kind_of(target) == "dir":
            old = target + ".nullarc-old.%d" % os.getpid()
            model.remove_path(old)
            os.rename(target, old)
            os.rename(temp, target)
            model.remove_path(old)
        else:
            model.remove_path(target)
            os.rename(temp, target)

        staged_sha = _binary_sha(src, "PhxBringup")
        installed_sha = _binary_sha(target, "PhxBringup")
        if installed_sha != staged_sha:
            raise InstallError("EFI PhxBringup readback SHA differs from the staged kext")
        verify = model.codesign_verify(ctx.runner, target, deep=True)
        if not verify.ok:
            raise InstallError("installed EFI PhxBringup fails codesign verification")
        ident = model.codesign_identify(ctx.runner, target)

        if efi.mounted_by_us:
            efi.remount()
            if _binary_sha(target, "PhxBringup") != staged_sha:
                raise InstallError("cold-remount readback SHA differs")
            verify = model.codesign_verify(ctx.runner, target, deep=True)
            if not verify.ok:
                raise InstallError("cold-remount codesign verification failed")
        ctx.say("  [ok] PhxBringup.kext installed in EFI (sha256 %s, cdhash %s)" % (
            installed_sha[:16], (ident.get("CDHash") or "-")[:16]))
        return {"step": "phxbringup-efi", "sha256": installed_sha,
                "cdhash": ident.get("CDHash", ""), "mounted_by_us": efi.mounted_by_us}


STEPS = {
    "nvrm-conf": step_nvrm,
    "nvmtl": step_nvmtl,
    "phxaccel": step_phxaccel,
    "daemons": step_daemons,
    "phxbringup-efi": step_efi,
}


def _ordered(components: Iterable[str], order: tuple[str, ...]) -> list[str]:
    selected = set(components)
    return [c for c in order if c in selected]


# --------------------------------------------------------------------------- #
# install / upgrade
# --------------------------------------------------------------------------- #

def install(ctx: Context, components: Iterable[str]) -> dict[str, Any]:
    selected = _ordered(components, INSTALL_ORDER)
    preflight(ctx, selected)
    report: dict[str, Any] = {"tool": "nullarc-installer", "command": "install",
                              "root": ctx.root or "/", "dry_run": ctx.dry_run,
                              "components": selected, "steps": []}
    if ctx.dry_run:
        ctx.say("== install --dry-run (no filesystem changes)")
        for component in selected:
            ctx.say("-- %s: %s" % (component, COMPONENT_LABEL[component]))
            STEPS[component](ctx, Transaction(ctx.backup_root, ctx.root, dry_run=True))
        ctx.say("== dry-run complete: 0 filesystem mutations")
        return report

    txn = Transaction(ctx.backup_root, ctx.root, dry_run=False, verbose=ctx.verbose)
    ctx.say("== transaction: %s" % txn.backup_dir)
    applied: list[str] = []
    try:
        for component in selected:
            ctx.say("-- %s: %s" % (component, COMPONENT_LABEL[component]))
            step = STEPS[component](ctx, txn)
            report["steps"].append(step)
            applied.append(component)
            # Refresh the manifest and the generated rollback.sh after every
            # applied step: even a failure later in the transaction leaves a
            # complete, bash -n-verified manual recovery record.
            txn.mark(applied, report_preserved(report))
            txn.write_metadata()
        txn.write_metadata()
    except (Exception, RollbackError) as exc:
        ctx.say("ERROR: %s" % exc)
        if txn.entries:
            ctx.say("== automatic rollback of %s" % ", ".join(applied))
            try:
                txn.rollback("install failed: %s" % exc)
            except RollbackError as rollback_exc:
                raise InstallError("%s; automatic rollback also failed: %s" % (exc, rollback_exc))
        txn.cleanup()
        raise InstallError(str(exc)) from exc
    report["backup_dir"] = txn.backup_dir
    report["manifest"] = os.path.join(txn.backup_dir, "manifest.json")
    report["rollback_script"] = os.path.join(txn.backup_dir, "rollback.sh")
    ctx.say("== installed. backup: %s" % txn.backup_dir)
    return report


def report_preserved(report: dict[str, Any]) -> list[str]:
    for step in report.get("steps", []):
        if step.get("step") == "phxaccel":
            return list(step.get("preserved", []))
    return []


# --------------------------------------------------------------------------- #
# uninstall
# --------------------------------------------------------------------------- #

def _uninstall_daemons(ctx: Context, txn: Transaction) -> dict[str, Any]:
    removed: list[str] = []
    for name in model.NULLARC_DAEMONS:
        rel = model.LAUNCHDAEMONS + "/" + name
        path = ctx.r(rel)
        if not os.path.lexists(path):
            continue
        if ctx.dry_run:
            ctx.say("  [plan] remove %s" % rel)
            continue
        label = name[:-len(".plist")]
        if not ctx.root:
            ctx.runner.run("LAUNCHCTL_BIN", ["bootout", "system/" + label],
                           check=False, mutating=True)
        txn.snapshot("daemons", rel)
        model.remove_path(path)
        removed.append(rel)
    support = ctx.r(model.NULLARC_SUPPORT)
    if os.path.isdir(support):
        if ctx.dry_run:
            ctx.say("  [plan] remove %s" % model.NULLARC_SUPPORT)
        else:
            txn.snapshot("daemons", model.NULLARC_SUPPORT)
            model.remove_path(support)
            removed.append(model.NULLARC_SUPPORT)
    gpu = ctx.r(model.GPU_SHARED)
    if os.path.isdir(gpu):
        if ctx.dry_run:
            ctx.say("  [plan] remove runtime state %s" % model.GPU_SHARED)
        else:
            txn.snapshot("daemons", model.GPU_SHARED)
            model.remove_path(gpu)
            removed.append(model.GPU_SHARED)
    allow = ctx.r(model.GPUBUNDLES + "/nvmtl-allow.txt")
    if os.path.lexists(allow):
        if not ctx.dry_run:
            txn.snapshot("daemons", model.GPUBUNDLES + "/nvmtl-allow.txt")
            model.remove_path(allow)
        removed.append(model.GPUBUNDLES + "/nvmtl-allow.txt")
    if not ctx.dry_run:
        ctx.say("  [ok] removed %d daemon/runtime paths" % len(removed))
    return {"step": "daemons", "removed": removed}


def _uninstall_nvmtl(ctx: Context, txn: Transaction) -> dict[str, Any]:
    removed: list[str] = []
    for rel in (model.PLUGIN_ALIAS, model.PLUGIN_BUNDLE, model.NVMTL_ALIAS,
                model.NVMTL_DIR):
        path = ctx.r(rel)
        if not os.path.lexists(path):
            continue
        if ctx.dry_run:
            ctx.say("  [plan] remove %s" % rel)
            continue
        txn.snapshot("nvmtl", rel)
        model.remove_path(path)
        removed.append(rel)
    if not ctx.dry_run:
        ctx.say("  [ok] removed %d Metal plugin paths" % len(removed))
    return {"step": "nvmtl", "removed": removed}


def _uninstall_nvrm(ctx: Context, txn: Transaction) -> dict[str, Any]:
    removed: list[str] = []
    pairs = [(model.NVRM_CONF, model.NVRM_CONF_ALIAS)]
    for canonical_rel, partner_rel in pairs:
        path = ctx.r(canonical_rel)
        if not os.path.lexists(path):
            continue
        if ctx.dry_run:
            ctx.say("  [plan] remove %s (and partner %s)" % (canonical_rel, partner_rel))
            continue
        txn.snapshot_hardlink_pair("nvrm-conf", canonical_rel, partner_rel)
        model.remove_path(path)
        removed.append(canonical_rel)
    if not ctx.dry_run:
        ctx.say("  [ok] removed %d config file(s)" % len(removed))
    return {"step": "nvrm-conf", "removed": removed}


def _rebuild_auxkc_without_phxaccel(ctx: Context, txn: Transaction) -> dict[str, Any]:
    kc = ctx.r(model.AUXKC)
    preserved = _preserved_before_auxkc(ctx)
    preserved_ids = sorted(preserved)
    if ctx.dry_run:
        ctx.say("  [plan] remove PhxAccel.kext, rebuild AuxKC preserving: %s" %
                (", ".join(preserved_ids) or "(none)"))
        return {"step": "phxaccel", "planned": True, "preserved": preserved_ids}
    txn.snapshot("phxaccel", model.PHXACCEL_KEXT)
    txn.snapshot("phxaccel", model.AUXKC)
    model.remove_path(ctx.r(model.PHXACCEL_KEXT))

    new_kc = kc + ".nullarc-new.%d" % os.getpid()
    model.remove_path(new_kc)
    try:
        result = model.kmutil_create_aux(ctx.runner, ctx.root, new_kc, include_phxaccel=False)
        if not result.ok or not os.path.exists(new_kc):
            if preserved_ids:
                raise InstallError("AuxKC rebuild failed while kexts must be preserved: %s" % (
                    (result.stderr or result.stdout).strip()))
            model.remove_path(kc)
            ctx.say("  [ok] no AuxKC remains after removing PhxAccel")
            return {"step": "phxaccel", "preserved": [], "removed_auxkc": True}
        entries = model.kmutil_inspect(ctx.runner, new_kc)
        missing = [bid for bid in preserved_ids if bid not in entries]
        if missing:
            raise InstallError("AuxKC rebuild dropped preserved kext(s): %s -- refusing to publish" %
                               ", ".join(missing))
        if "com.luuumi.PhxAccel" in entries:
            raise InstallError("rebuilt AuxKC still lists com.luuumi.PhxAccel")
        os.replace(new_kc, kc)
    finally:
        model.remove_path(new_kc)
    ctx.say("  [ok] AuxKC rebuilt without PhxAccel; preserved: %s" %
            (", ".join(preserved_ids) or "(none)"))
    return {"step": "phxaccel", "preserved": preserved_ids}


def _uninstall_efi(ctx: Context, txn: Transaction) -> dict[str, Any]:
    with _EfiMount(ctx) as efi:
        target = os.path.join(efi.path, "EFI/OC/Kexts/PhxBringup.kext")
        if not os.path.lexists(target):
            ctx.say("  [--] EFI PhxBringup.kext not present")
            return {"step": "phxbringup-efi", "removed": []}
        if ctx.dry_run:
            ctx.say("  [plan] remove %s" % target)
            return {"step": "phxbringup-efi", "planned": True}
        rel = "/" + os.path.relpath(target, ctx.root) if ctx.root else target
        txn.snapshot("phxbringup-efi", rel)
        model.remove_path(target)
    ctx.say("  [ok] EFI PhxBringup.kext removed")
    return {"step": "phxbringup-efi", "removed": [target]}


UNINSTALL_STEPS = {
    "daemons": _uninstall_daemons,
    "nvmtl": _uninstall_nvmtl,
    "nvrm-conf": _uninstall_nvrm,
    "phxaccel": _rebuild_auxkc_without_phxaccel,
    "phxbringup-efi": _uninstall_efi,
}


def uninstall(ctx: Context, components: Iterable[str]) -> dict[str, Any]:
    selected = _ordered(components, UNINSTALL_ORDER)
    report: dict[str, Any] = {"tool": "nullarc-installer", "command": "uninstall",
                              "root": ctx.root or "/", "dry_run": ctx.dry_run,
                              "components": selected, "steps": []}
    if "phxaccel" in selected and not ctx.dry_run:
        model.require_sip_relaxed(ctx.runner, "rebuild the Auxiliary kernel collection")
    if ctx.dry_run:
        ctx.say("== uninstall --dry-run (no filesystem changes)")
        for component in selected:
            ctx.say("-- %s" % component)
            UNINSTALL_STEPS[component](ctx, Transaction(ctx.backup_root, ctx.root, dry_run=True))
        ctx.say("== dry-run complete: 0 filesystem mutations")
        return report

    txn = Transaction(ctx.backup_root, ctx.root, dry_run=False, verbose=ctx.verbose)
    ctx.say("== transaction: %s" % txn.backup_dir)
    applied: list[str] = []
    try:
        for component in selected:
            ctx.say("-- %s" % component)
            report["steps"].append(UNINSTALL_STEPS[component](ctx, txn))
            applied.append(component)
            txn.mark(applied, report_preserved(report))
            txn.write_metadata()
        txn.write_metadata()
    except (Exception, RollbackError) as exc:
        ctx.say("ERROR: %s" % exc)
        if txn.entries:
            ctx.say("== automatic rollback of %s" % ", ".join(applied))
            try:
                txn.rollback("uninstall failed: %s" % exc)
            except RollbackError as rollback_exc:
                raise InstallError("%s; automatic rollback also failed: %s" % (exc, rollback_exc))
        txn.cleanup()
        raise InstallError(str(exc)) from exc
    report["backup_dir"] = txn.backup_dir
    report["manifest"] = os.path.join(txn.backup_dir, "manifest.json")
    report["rollback_script"] = os.path.join(txn.backup_dir, "rollback.sh")
    ctx.say("== uninstalled. backup: %s" % txn.backup_dir)
    return report


# --------------------------------------------------------------------------- #
# explicit rollback
# --------------------------------------------------------------------------- #

def rollback(ctx: Context, backup_dir: str) -> dict[str, Any]:
    manifest = load_manifest_compat(backup_dir)
    if ctx.dry_run:
        restore_manifest(manifest, backup_dir, manifest.root, dry_run=True)
        return {"tool": "nullarc-installer", "command": "rollback", "dry_run": True,
                "backup_dir": backup_dir, "entries": len(manifest.entries)}
    restore_manifest(manifest, backup_dir, manifest.root, verbose=ctx.verbose)
    return {"tool": "nullarc-installer", "command": "rollback", "dry_run": False,
            "backup_dir": backup_dir, "entries": len(manifest.entries)}


def load_manifest_compat(backup_dir: str) -> Manifest:
    from .manifest import load_manifest
    return load_manifest(backup_dir)
