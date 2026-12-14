#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Stage, verify and recover the frozen selector-23 NVMTL/Mesa userspace pair.

This is the tool the generated ``build/surface-pair/trial-stage.sh`` runs.  It
never edits a live file in place by copying over it (the previous script did
that, which can SIGBUS a process that has the old inode mapped) and it never
tears a bundle down before installing a replacement.  The rules:

* preflight everything before the first live write: resolve the real target
  behind every alias, dedupe aliases by real path and inode, prove each target
  is the expected live artifact (bundle identifier/executable, Mach-O type,
  install name, live code signature), prove the target directory is writable,
  and refuse when any of that cannot be shown;
* lock every target directory (advisory ``flock``, sorted order) for the whole
  run, so a concurrent stage/recover against another backup refuses
  ``target-busy`` instead of interleaving writes with this trial;
* create the private backup directory exclusively with ``os.mkdir`` and an
  ownership token, and take an exclusive lock inside it.  A caller-supplied
  path, a concurrent start or any error before creation is refused without
  reading, writing or removing it; a directory this invocation created is
  cleaned up only before any live mutation, and never once the durable state
  records that mutation began;
* freeze every target's bytes, mode/owner/flags/times/xattrs and both
  ``nvrm610.conf`` links under that owned backup, and verify the backup reads
  back before writing;
* isolate bundles by index: two distinct ``NVMTLDriver.bundle`` targets get
  separate staged directories, backup names and target ids, while aliases of
  one real bundle stay a single target;
* sign each candidate bundle and dylib in its isolated directory, verify
  ``codesign --verify --deep --strict`` there, and re-hash before and after;
* install only by creating a new file in the target's own directory, applying
  the original metadata, fsyncing, checking the hash, and ``os.replace``-ing it
  over the target (the same atomic-new-inode flow as
  ``tools/vcn_uma_power_trial.py``).  The bundle keeps its directory, Info.plist
  and nested libraries; only the executable and its CodeResources are replaced.
  A grouped hard-linked dylib is installed once and the remaining names are
  linked to that one new inode, so the group stays one file instead of splitting
  into equal copies;
* the configuration file is the one in-place write: it keeps its inode so the
  two ``nvrm610.conf`` hard links stay one file, and the inode is written
  exactly once per operation.  A durable per-target progress record is written
  and fsynced before the write begins;
* any failure after the first write rolls every already-written target back
  from the frozen backups and verifies the original hashes;
* ``recover`` proves the backup marker/token and state belong to this
  directory, takes the backup and target locks, verifies every backup and every
  current hash before writing anything, and refuses an unrelated third hash in
  a conf.  A third hash is accepted only for the exact target whose in-place
  write the durable progress record names as begun and not finished.

Nothing here writes EFI/AuxKC/NVRAM/sysctl, loads a kext, restarts WindowServer
or reboots.  The kernel gates (``debug.phx_surfshare``, ``debug.phxfb_zerocopy``)
are documented trial steps, not actions of this tool.

Test mode (``PHX_TRIAL_ROOT`` + ``PHX_TRIAL_TEST=1`` + a
``.phx-trial-sandbox`` marker) lets the offline drills exercise this exact
program against a temporary tree.  It is refused for ``/`` and every resolved
path is confined to that root.
"""
import argparse
import errno
import fcntl
import hashlib
import json
import os
import plistlib
import re
import secrets
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TOOL = "phx-surface-trial/2"
OWNER = ".phx-trial-owner"
LOCK = "lock"
PACKAGE = Path(__file__).resolve().parent
if not (PACKAGE / "manifest.json").is_file():
    PACKAGE = PACKAGE.parent / "build" / "surface-pair"
SIGN = "/usr/bin/codesign"
VERIFY = "/usr/bin/codesign"
FILE = "/usr/bin/file"
OTOOL = "/usr/bin/otool"
XATTR = "/usr/bin/xattr"

GB_BUNDLE = "Library/GPUBundles/NVMTLDriver.bundle"
GB_DYLIB = "Library/GPUBundles/nvmtl/libvulkan_radeon.dylib"
GB_CONF = "Library/GPUBundles/nvmtl/nvrm610.conf"
PG_BUNDLE = ("System/Library/CoreServices/CoreTypes.bundle/Contents/Library/"
             "PhxGPU/NVMTLDriver.bundle")
PG_DYLIB = ("System/Library/CoreServices/CoreTypes.bundle/Contents/Library/"
            "PhxGPU/nvmtl/libvulkan_radeon.dylib")
PG_CONF = ("System/Library/CoreServices/CoreTypes.bundle/Contents/Library/"
           "PhxGPU/nvmtl/nvrm610.conf")

BUNDLE_ID = "com.nullmoth.NVMTLDriver"
BUNDLE_EXE = "NVMTLDriver"
CODESIGN_DIR = "Contents/_CodeSignature/CodeResources"
KNOB = "NVMTL_PHX_SURFSHARE"


class Refused(RuntimeError):
    """A preflight/refusal with a stable reason."""

    def __init__(self, reason, detail=None):
        super().__init__(reason if detail is None else "%s: %s" % (reason, detail))
        self.reason = reason
        self.detail = detail


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def read_bytes(path):
    return Path(path).read_bytes()


def run(argv, check=False, capture=True):
    return subprocess.run(argv, check=check, text=True,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.PIPE if capture else None)


def one_line(argv):
    result = run(argv)
    if result.returncode:
        raise Refused("command-failed", "%s exited %d" % (argv[0], result.returncode))
    text = result.stdout.strip()
    return text.splitlines()[0] if text else ""


# ---- root and path confinement ------------------------------------------------------------------------------------
def resolve_root(value, need_root):
    root = Path(value or os.environ.get("PHX_TRIAL_ROOT") or "/").resolve()
    test = os.environ.get("PHX_TRIAL_TEST") == "1"
    if test:
        if root == Path("/") or not (root / ".phx-trial-sandbox").is_file():
            raise Refused("test-root-unsafe", "test mode needs a non-/ root carrying .phx-trial-sandbox")
        return root, True
    if root != Path("/"):
        raise Refused("root-prefix-without-test-mode", "PHX_TRIAL_ROOT is only for the offline drills")
    if need_root and os.geteuid() != 0:
        raise Refused("root-required", "stage/recover must run as root")
    return root, False


def inside(root, path):
    try:
        Path(path).resolve().relative_to(root)
        return True
    except ValueError:
        return False


def live_path(root, rel, test):
    path = root / rel
    if test and not inside(root, path):
        raise Refused("path-escapes-test-root", str(path))
    return path


# ---- metadata ------------------------------------------------------------------------------------------------------
def xattrs(path):
    result = run([XATTR, str(path)])
    if result.returncode:
        return {}
    values = {}
    for name in result.stdout.splitlines():
        name = name.strip()
        if not name:
            continue
        got = run([XATTR, "-px", name, str(path)])
        if got.returncode == 0:
            values[name] = got.stdout.strip()
    return values


def apply_xattrs(path, values, required):
    for name, value in sorted(values.items()):
        got = run([XATTR, "-wx", name, value, str(path)])
        if got.returncode and required:
            raise Refused("xattr-restore-failed", name)


def meta_of(path, with_xattrs=True):
    st = os.lstat(path)
    info = {
        "dev": st.st_dev,
        "ino": st.st_ino,
        "mode": stat.S_IMODE(st.st_mode),
        "uid": st.st_uid,
        "gid": st.st_gid,
        "flags": getattr(st, "st_flags", 0),
        "size": st.st_size,
        "mtime_ns": st.st_mtime_ns,
        "atime_ns": st.st_atime_ns,
        "sha256": sha(path),
    }
    if with_xattrs:
        info["xattrs"] = xattrs(path)
    return info


def apply_meta(path, meta, test):
    os.chmod(path, meta["mode"])
    if (meta["uid"], meta["gid"]) != (os.geteuid(), os.getegid()):
        os.chown(path, meta["uid"], meta["gid"])
    if meta.get("flags"):
        if not hasattr(os, "chflags"):
            raise Refused("chflags-unavailable")
        os.chflags(path, meta["flags"])
    apply_xattrs(path, meta.get("xattrs", {}), required=not test)
    os.utime(path, ns=(meta["atime_ns"], meta["mtime_ns"]))


def fsync_dir(path):
    fd = os.open(str(path), os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


# ---- identity ------------------------------------------------------------------------------------------------------
def check_macho(path, what):
    result = run([FILE, "-b", str(path)])
    if result.returncode or "Mach-O 64-bit" not in result.stdout:
        raise Refused("not-a-macho", "%s: %s" % (what, result.stdout.strip() or result.stderr.strip()))


def verify_signature(path, deep, what):
    argv = [VERIFY, "--verify", "--strict"]
    if deep:
        argv.insert(2, "--deep")
    result = run(argv + [str(path)])
    if result.returncode:
        raise Refused("signature-invalid", "%s: %s" % (what, result.stderr.strip()[-300:]))


def check_bundle(real, test):
    info_path = real / "Contents/Info.plist"
    exe = real / "Contents/MacOS" / BUNDLE_EXE
    if not info_path.is_file() or not exe.is_file() or exe.is_symlink():
        raise Refused("bundle-incomplete", str(real))
    with open(info_path, "rb") as handle:
        info = plistlib.load(handle)
    if info.get("CFBundleIdentifier") != BUNDLE_ID or info.get("CFBundleExecutable") != BUNDLE_EXE:
        raise Refused("bundle-identity-mismatch",
                      "%s/%s" % (info.get("CFBundleIdentifier"), info.get("CFBundleExecutable")))
    check_macho(exe, "bundle executable")
    verify_signature(real, True, "live bundle")
    if not (real / CODESIGN_DIR).is_file():
        raise Refused("bundle-codesign-missing", str(real / CODESIGN_DIR))
    return exe


def check_dylib(path):
    check_macho(path, "live dylib")
    result = run([OTOOL, "-D", str(path)])
    if result.returncode:
        raise Refused("dylib-id-unreadable", str(path))
    names = [line.strip() for line in result.stdout.splitlines() if line.strip()]
    name = names[-1] if names else ""
    if Path(name).name != "libvulkan_radeon.dylib":
        raise Refused("dylib-install-name-mismatch", name)
    verify_signature(path, False, "live dylib")


def probe_writable(directory):
    try:
        fd, tmp = tempfile.mkstemp(dir=str(directory), prefix=".phx-trial-probe-")
        os.close(fd)
        os.unlink(tmp)
    except OSError as exc:
        raise Refused("directory-not-writable", "%s: %s" % (directory, exc))


# ---- backup ownership, locking -------------------------------------------------------------------------------------
def rmdir_if_empty(path):
    try:
        os.rmdir(str(path))
    except OSError:
        pass


def create_backup_dir(backup_dir):
    """Create the backup directory exclusively and prove this invocation owns it.

    ``os.mkdir`` on the leaf is the ownership test: it either creates a new
    directory or raises ``FileExistsError`` before anything was read, written
    or removed.  Missing ancestors are created one level at a time and
    remembered, so a failure can remove only the empty directories this call
    created; a pre-existing path and everything under it is never touched.
    """
    backup_dir = Path(backup_dir)
    if os.path.lexists(str(backup_dir)):
        raise Refused("backup-exists", str(backup_dir))
    missing = []
    parent = backup_dir.parent
    while not os.path.lexists(str(parent)):
        missing.append(parent)
        if parent.parent == parent:
            break
        parent = parent.parent
    created_parents = []
    for path in reversed(missing):
        try:
            os.mkdir(str(path), 0o700)
            created_parents.append(path)
        except FileExistsError:
            continue
        except OSError as exc:
            for made in reversed(created_parents):
                rmdir_if_empty(made)
            raise Refused("backup-parent-create-failed", "%s: %s" % (path, exc))
    try:
        os.mkdir(str(backup_dir), 0o700)
    except FileExistsError:
        for made in reversed(created_parents):
            rmdir_if_empty(made)
        raise Refused("backup-exists", str(backup_dir))
    except OSError as exc:
        for made in reversed(created_parents):
            rmdir_if_empty(made)
        raise Refused("backup-create-failed", "%s: %s" % (backup_dir, exc))
    try:
        st = os.lstat(backup_dir)
    except OSError:
        shutil.rmtree(str(backup_dir), ignore_errors=True)
        for made in reversed(created_parents):
            rmdir_if_empty(made)
        raise
    owner = {"created": True, "path": str(backup_dir), "token": secrets.token_hex(16),
             "dev": st.st_dev, "ino": st.st_ino,
             "parents": [str(path) for path in created_parents]}
    marker = backup_dir / OWNER
    try:
        fd = os.open(str(marker), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try:
            payload = json.dumps({"tool": TOOL, "token": owner["token"], "pid": os.getpid(),
                                  "created": int(time.time())}, sort_keys=True) + "\n"
            os.write(fd, payload.encode())
            os.fsync(fd)
        finally:
            os.close(fd)
        fsync_dir(backup_dir)
        fsync_dir(backup_dir.parent)
    except BaseException:
        # The leaf itself was created exclusively by this call, so it is still
        # ours; nothing under it predates this invocation.
        shutil.rmtree(str(backup_dir), ignore_errors=True)
        for made in reversed(created_parents):
            rmdir_if_empty(made)
        raise
    return owner


def prove_backup_owner(backup_dir, owner, token_expected=None, require_dev=True):
    """True only when the directory is the one this invocation created (inode,
    token marker) or the one a frozen state names (token marker).

    ``recover`` compares the inode but not ``st_dev``: the token and inode
    survive a reboot (so phase 3 can recover after the phase-2 reboot while
    ``st_dev`` may have changed), while a copied tree has a different inode.
    """
    if not owner or not owner.get("created"):
        return False
    try:
        st = os.lstat(backup_dir)
    except OSError:
        return False
    if st.st_ino != owner.get("ino"):
        return False
    if require_dev and st.st_dev != owner.get("dev"):
        return False
    marker = Path(backup_dir) / OWNER
    try:
        if marker.is_symlink() or not marker.is_file():
            return False
        data = json.loads(marker.read_text())
    except (OSError, ValueError):
        return False
    if data.get("tool") != TOOL:
        return False
    return data.get("token") == (token_expected or owner.get("token"))


def remove_owned_backup(backup_dir, owner):
    """Remove only a directory this invocation created, and only before any
    live mutation.  The frozen originals are kept once mutation may have
    started; a caller-supplied path is never a candidate."""
    if not prove_backup_owner(backup_dir, owner):
        return False
    state_path = Path(backup_dir) / "state.json"
    if state_path.is_file():
        try:
            state = json.loads(state_path.read_text())
        except (OSError, ValueError):
            return False
        if state.get("mutation_started") or state.get("written"):
            return False
        if state.get("status") not in (None, "frozen"):
            return False
    shutil.rmtree(str(backup_dir), ignore_errors=True)
    for parent in reversed(owner.get("parents", [])):
        rmdir_if_empty(parent)
    return True


def open_backup_lock(backup_dir, create):
    path = Path(backup_dir) / LOCK
    if create:
        try:
            fd = os.open(str(path), os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o600)
        except FileExistsError:
            raise Refused("backup-create-collision", str(path))
        except OSError as exc:
            raise Refused("backup-lock-failed", "%s: %s" % (path, exc))
        os.write(fd, ("%d\n" % os.getpid()).encode())
        os.fsync(fd)
        fsync_dir(backup_dir)
    else:
        if path.is_symlink() or not path.is_file():
            raise Refused("backup-lock-missing", str(path))
        try:
            fd = os.open(str(path), os.O_RDWR)
        except OSError as exc:
            raise Refused("backup-lock-failed", "%s: %s" % (path, exc))
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as exc:
        os.close(fd)
        if exc.errno in (errno.EAGAIN, errno.EACCES, errno.EWOULDBLOCK):
            raise Refused("backup-busy", str(backup_dir))
        raise Refused("backup-lock-failed", "%s: %s" % (path, exc))
    return fd


def release_lock(fd):
    if fd is None:
        return
    try:
        fcntl.flock(fd, fcntl.LOCK_UN)
    except OSError:
        pass
    os.close(fd)


class DirLocks:
    """Advisory locks on the directories whose entries this run may replace.

    A concurrent stage/recover against another backup cannot interleave its
    writes with this run: the first process to lock a target directory wins and
    the other refuses ``target-busy`` before writing anything.  Directories are
    locked in sorted order, so two runs cannot deadlock.
    """

    def __init__(self):
        self.fds = []

    def acquire(self, directories):
        self.release()
        for name in sorted({str(path) for path in directories}):
            try:
                fd = os.open(name, os.O_RDONLY)
            except OSError as exc:
                raise Refused("target-lock-failed", "%s: %s" % (name, exc))
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError as exc:
                os.close(fd)
                self.release()
                if exc.errno in (errno.EAGAIN, errno.EACCES, errno.EWOULDBLOCK):
                    raise Refused("target-busy", name)
                raise Refused("target-lock-failed", "%s: %s" % (name, exc))
            self.fds.append(fd)

    def release(self):
        for fd in reversed(self.fds):
            release_lock(fd)
        self.fds = []


def lock_directories(bundles, dylibs, confs):
    dirs = set()
    for entry in bundles:
        dirs.add(entry["real"] / "Contents/MacOS")
        dirs.add(entry["real"] / "Contents/_CodeSignature")
    for group in dylibs:
        for path in group["paths"]:
            dirs.add(Path(path).parent)
    for group in confs:
        for path in group["paths"]:
            dirs.add(Path(path).parent)
    return dirs


def same_target_set(bundles, dylibs, confs, again):
    def bundle_keys(entries):
        return sorted(str(entry["real"]) for entry in entries)

    def file_keys(groups):
        return sorted(tuple(sorted(str(p) for p in group["paths"])) for group in groups)

    ab, ad, ac = again
    return (bundle_keys(bundles) == bundle_keys(ab) and
            file_keys(dylibs) == file_keys(ad) and
            file_keys(confs) == file_keys(ac))


# ---- target model --------------------------------------------------------------------------------------------------
def select_roots(selection):
    names = []
    if selection in ("gpubundles", "both"):
        names += [(GB_BUNDLE, GB_DYLIB, GB_CONF, "gpubundles")]
    if selection in ("phxgpu", "both"):
        names += [(PG_BUNDLE, PG_DYLIB, PG_CONF, "phxgpu")]
    return names


def resolve_bundles(root, test, selection):
    groups = {}
    for brel, drel, crel, tag in select_roots(selection):
        entered = live_path(root, brel, test)
        st = os.lstat(entered)
        if stat.S_ISLNK(st.st_mode):
            real = Path(os.path.realpath(entered))
            alias = entered
        elif stat.S_ISDIR(st.st_mode):
            real = entered
            alias = None
        else:
            raise Refused("bundle-not-a-directory", str(entered))
        if test and not inside(root, real):
            raise Refused("bundle-escapes-test-root", str(real))
        entry = groups.setdefault(str(real), {"real": real, "aliases": [], "tags": []})
        if alias is not None:
            entry["aliases"].append(alias)
        entry["tags"].append(tag)
    return list(groups.values())


def resolve_files(root, test, selection):
    """Group dylib and conf paths by inode (hard links are one content target)."""
    dylibs, confs = {}, {}
    for brel, drel, crel, tag in select_roots(selection):
        for rel, into, kind in ((drel, dylibs, "dylib"), (crel, confs, "conf")):
            entered = live_path(root, rel, test)
            st = os.lstat(entered)
            if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
                raise Refused("%s-not-a-regular-file" % kind, str(entered))
            real = Path(os.path.realpath(entered))
            if test and not inside(root, real):
                raise Refused("%s-escapes-test-root" % kind, str(real))
            key = (st.st_dev, st.st_ino)
            into.setdefault(key, {"paths": [], "tags": []})
            if real not in into[key]["paths"]:
                into[key]["paths"].append(real)
            into[key]["tags"].append(tag)
    return list(dylibs.values()), list(confs.values())


def check_hardlink_scope(targets, kind):
    """Refuse a hard-linked file that is only partly selected.

    For the dylib, a name we are not replacing would keep the old inode, so
    any visible extra name refuses.  The live dylib currently carries a hidden
    ``.libvulkan_radeon.dylib.link.N`` sibling left by an earlier atomic
    install; it is not a load path, so it may keep the old inode.

    The conf is rewritten in place, so every one of its hard-link names is an
    actual target; selecting fewer than all of them would modify an unfrozen
    name.
    """
    if kind == "conf":
        for target in targets:
            first = target["paths"][0]
            st = os.lstat(first)
            if st.st_nlink != len(target["paths"]):
                raise Refused("conf-hardlink-not-covered",
                              "%s has %d links, %d selected" %
                              (first, st.st_nlink, len(target["paths"])))
        return
    if kind != "dylib":
        return
    for target in targets:
        first = target["paths"][0]
        st = os.lstat(first)
        selected = {str(Path(p)) for p in target["paths"]}
        hidden_name = re.compile(r"^\.%s\.link\.\d+$" % re.escape(Path(first).name))
        hidden = set()
        for path in target["paths"]:
            try:
                entries = list(os.scandir(str(Path(path).parent)))
            except OSError:
                entries = []
            for entry in entries:
                try:
                    est = entry.stat(follow_symlinks=False)
                except OSError:
                    continue
                if (est.st_dev, est.st_ino) != (st.st_dev, st.st_ino):
                    continue
                if str(Path(entry.path)) in selected:
                    continue
                if hidden_name.match(entry.name):
                    hidden.add(str(Path(entry.path)))
                    continue
                raise Refused("dylib-extra-hardlink", str(Path(entry.path)))
        accounted = len(selected) + len(hidden)
        if st.st_nlink != accounted:
            raise Refused("dylib-hardlink-not-covered",
                          "%s has %d links but %d accounted for; use --both" %
                          (first, st.st_nlink, accounted))


# ---- package / candidates ------------------------------------------------------------------------------------------
def package_candidates(package):
    manifest_path = package / "manifest.json"
    if not manifest_path.is_file():
        raise Refused("manifest-missing", str(manifest_path))
    try:
        manifest = json.loads(manifest_path.read_text())
    except ValueError as exc:
        raise Refused("manifest-invalid", str(exc))
    pair = manifest.get("pairs", {}).get("candidate")
    if not pair:
        raise Refused("manifest-candidate-missing")
    nv = package / pair["nvmtl"]["path"]
    mesa = package / pair["mesa"]["path"]
    for what, path, want in (("candidate NVMTL", nv, pair["nvmtl"]["sha256"]),
                             ("candidate Mesa", mesa, pair["mesa"]["sha256"])):
        if not path.is_file():
            raise Refused("candidate-missing", str(path))
        got = sha(path)
        if got != want:
            raise Refused("candidate-drift", "%s %s != %s" % (what, got, want))
    return manifest, nv, mesa


# ---- conf handling -------------------------------------------------------------------------------------------------
def striped_knob(data):
    """Remove NVMTL_PHX_SURFSHARE lines; return (bytes, had_exact_on)."""
    text = data.decode("utf-8", errors="surrogateescape")
    lines = text.splitlines(keepends=True)
    had = any(line == KNOB + "=1\n" or line == KNOB + "=1" for line in lines)
    kept = [line for line in lines if not line.startswith(KNOB + "=")]
    out = "".join(kept)
    if out and not out.endswith("\n"):
        out += "\n"
    return out.encode("utf-8", errors="surrogateescape"), had


def knob_on(data):
    stripped, had = striped_knob(data)
    if had and stripped == data:
        return data
    return stripped + (KNOB + "=1\n").encode()


def check_conf_links(target, root=None):
    """Prove the in-place conf target still has its frozen inode and link set.

    ``st_dev`` is not a durable identity across a reboot: the same APFS volume
    can present a different device number while the inode is unchanged (e730
    observed 16777224 -> 16777225).  The inode and the link set therefore stay
    mandatory, and a changed device is accepted only when the target still
    lives on the CURRENT root volume.  The frozen ``meta["dev"]`` is the anchor
    for a same-boot run, never a second identity to match forever.

    Returns the live stat of the first name; callers pin the rest of the
    mutation to its ``st_dev`` so a device change mid-run is still refused.
    """
    entries = target["paths"]
    first = entries[0]
    st = os.lstat(first["path"])
    if st.st_ino != target["inode"]:
        raise Refused("conf-inode-changed", first["path"])
    if root is not None:
        try:
            root_dev = os.lstat(str(root)).st_dev
        except OSError:
            raise Refused("conf-root-missing", str(root))
        # The file must be on the volume the run was started for; a stale
        # frozen device number is fine, a file that moved to another volume is
        # not.
        if st.st_dev != root_dev:
            raise Refused("conf-device-changed", first["path"])
    elif st.st_dev != first["meta"]["dev"]:
        raise Refused("conf-device-changed", first["path"])
    if st.st_nlink != len(entries):
        raise Refused("conf-hardlink-set-changed",
                      "%s has %d links, %d frozen" % (first["path"], st.st_nlink, len(entries)))
    for entry in entries[1:]:
        cur = os.lstat(entry["path"])
        if (cur.st_dev, cur.st_ino) != (st.st_dev, st.st_ino):
            raise Refused("conf-hardlink-set-split", entry["path"])
    return st


def write_in_place(path, data, expected_sha, meta, test=False, expect_dev=None):
    """Write the one conf inode in place, pinned to ``expect_dev`` when given."""
    expected_dev = meta["dev"] if expect_dev is None else expect_dev
    st_before = os.lstat(path)
    if stat.S_ISLNK(st_before.st_mode):
        raise Refused("conf-symlink", str(path))
    if (st_before.st_dev, st_before.st_ino) != (expected_dev, meta["ino"]):
        raise Refused("conf-inode-changed", str(path))
    if test:
        log = os.environ.get("PHX_TRIAL_WRITE_LOG")
        if log:
            with open(log, "a", encoding="utf-8") as handle:
                handle.write(str(path) + "\n")
    crash_bytes = 0
    if test and os.environ.get("PHX_TRIAL_CRASH_CONF_BYTES") is not None:
        crash_bytes = int(os.environ["PHX_TRIAL_CRASH_CONF_BYTES"])
    if test and os.environ.get("PHX_TRIAL_CRASH_BEFORE_CONF_WRITE") is not None:
        # A crash after the durable record but before the truncate leaves the
        # earlier attempt's fragment in place; recovery must still admit it
        # through the record's bounded history.
        os._exit(137)
    fd = os.open(str(path), os.O_WRONLY | os.O_NOFOLLOW)
    try:
        # lstat() and open() are two namespaced lookups: a concurrent rename can put a different regular file at
        # `path` between them, and O_NOFOLLOW does not stop that (it only refuses a final-component symlink).  The
        # write would then truncate and replace bytes the caller never proved.  Re-validate the OPENED descriptor
        # before the first mutation: it must be a regular file whose (device, inode) are exactly the pair this run
        # verified.  A mismatch is refused with the descriptor still closed and the substitute untouched.
        st_fd = os.fstat(fd)
        if not stat.S_ISREG(st_fd.st_mode):
            raise Refused("conf-not-regular", str(path))
        if (st_fd.st_dev, st_fd.st_ino) != (expected_dev, meta["ino"]):
            raise Refused("conf-inode-changed", str(path))
        os.ftruncate(fd, 0)
        os.lseek(fd, 0, os.SEEK_SET)
        payload = data[:crash_bytes] if crash_bytes else data
        view = memoryview(payload)
        while view:
            written = os.write(fd, view)
            if written <= 0:
                raise OSError("short write")
            view = view[written:]
        os.fsync(fd)
        if crash_bytes:
            # Deliberate abrupt exit, like a power loss mid-write: no rollback
            # runs, so the durable progress record is the only evidence.
            os._exit(137)
    finally:
        os.close(fd)
    if sha(path) != expected_sha:
        raise Refused("conf-readback-mismatch", str(path))
    st_after = os.lstat(path)
    if (st_after.st_dev, st_after.st_ino) != (expected_dev, meta["ino"]):
        raise Refused("conf-inode-changed", str(path))


# ---- atomic single-file replacement --------------------------------------------------------------------------------
def replace_atomic(source, target, meta, expected_sha, test):
    target = Path(target)
    st = os.lstat(target)
    if stat.S_ISLNK(st.st_mode):
        raise Refused("target-symlink", str(target))
    fd, tmp = tempfile.mkstemp(dir=str(target.parent), prefix=".phx-trial-")
    try:
        with os.fdopen(fd, "wb") as out, open(source, "rb") as inp:
            shutil.copyfileobj(inp, out)
            out.flush()
            os.fsync(out.fileno())
        apply_meta(tmp, meta, test)
        if sha(tmp) != expected_sha:
            raise Refused("staged-readback-mismatch", "%s != %s" % (sha(tmp), expected_sha))
        os.replace(tmp, target)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    fsync_dir(target.parent)


def link_replace(source, target, expected_sha, test):
    """Give ``target`` the same inode as ``source`` by linking then renaming.

    The original grouped hard links are kept one file, not split into two
    copies with equal bytes: the second (and later) names are replaced by a
    temporary hard link to the already-installed first name, then renamed over
    the target.  Metadata belongs to the shared inode and was applied once.
    """
    target = Path(target)
    st = os.lstat(target)
    if stat.S_ISLNK(st.st_mode):
        raise Refused("target-symlink", str(target))
    fd, tmp = tempfile.mkstemp(dir=str(target.parent), prefix=".phx-trial-link-")
    os.close(fd)
    os.unlink(tmp)
    try:
        os.link(str(source), tmp)
        if sha(tmp) != expected_sha:
            raise Refused("link-readback-mismatch", "%s != %s" % (sha(tmp), expected_sha))
        os.replace(tmp, target)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    fsync_dir(target.parent)


# ---- state ---------------------------------------------------------------------------------------------------------
def write_state(backup_dir, state):
    state["updated"] = int(time.time())
    tmp = backup_dir / "state.json.tmp"
    with open(tmp, "w", encoding="utf-8") as handle:
        json.dump(state, handle, indent=2, sort_keys=True)
        handle.write("\n")
        handle.flush()
        os.fsync(handle.fileno())
    os.replace(tmp, backup_dir / "state.json")
    fsync_dir(backup_dir)


def read_state(backup_dir):
    path = backup_dir / "state.json"
    if not path.is_file():
        raise Refused("state-missing", str(path))
    try:
        return json.loads(path.read_text())
    except ValueError as exc:
        raise Refused("state-invalid", str(exc))


CONF_PAYLOAD = {"install": "staged", "restore": "backup"}
MAX_CONF_HISTORY = 4


def conf_endpoints(target, operation):
    """The only (before, after) pair a conf operation may legitimately use."""
    if operation == "install":
        return target["orig_sha256"], target["new_sha256"]
    if operation == "restore":
        return target.get("post_sha256"), target["orig_sha256"]
    return None


def begin_progress(backup_dir, state, target, operation, before_sha, after_sha):
    """Durably record an in-place write before it starts.

    This is the only license to see a third hash in a conf at recovery time:
    the record names the exact target, the operation, and the two hashes the
    in-place write may legitimately pass through.  Records are per target, so
    one interrupted write never hides or licenses another target.  Without a
    matching record, a third hash is unrelated drift and recovery refuses.

    A previous unfinished record is carried as bounded history.  A crash can
    land after this new record is durable but before the in-place file is
    truncated, leaving the earlier attempt's proven fragment in place.  Each
    history entry is still validated exactly like the newest one (operation,
    endpoint identity and a verified payload prefix), so history never becomes
    a broad "any hash" override.
    """
    progress = state.setdefault("progress", {})
    prior = progress.get(target["id"])
    history = []
    if isinstance(prior, dict) and prior.get("phase") == "begin":
        for item in prior.get("history") or []:
            if isinstance(item, dict):
                history.append(dict(item))
        history.append({"operation": prior.get("operation"), "before": prior.get("before"),
                        "after": prior.get("after")})
    unique = []
    for item in history:
        key = (item.get("operation"), item.get("before"), item.get("after"))
        if key not in [(u.get("operation"), u.get("before"), u.get("after")) for u in unique]:
            unique.append(item)
    progress[target["id"]] = {
        "operation": operation, "phase": "begin", "before": before_sha,
        "after": after_sha, "started": int(time.time()),
        "history": unique[-MAX_CONF_HISTORY:]}
    write_state(backup_dir, state)


def clear_progress(state, target):
    progress = state.get("progress") or {}
    progress.pop(target["id"], None)
    state["progress"] = progress


def conf_payload_bytes(backup_dir, target, operation, endpoint):
    """Return the verified intended bytes for this operation, or None.

    The payload must exist, hash to the record's endpoint, and (for an
    install) still be exactly the knob-on transform of the frozen original
    backup.  That ties the bytes a fragment is compared against to both the
    journal and the verified backup, not merely to a hash the record names.
    """
    relative = CONF_PAYLOAD.get(operation)
    if not relative:
        return None
    path = backup_dir / target[relative]
    if not path.is_file():
        return None
    data = read_bytes(path)
    if hashlib.sha256(data).hexdigest() != endpoint:
        return None
    if operation == "install":
        original_path = backup_dir / target["backup"]
        if not original_path.is_file():
            return None
        original = read_bytes(original_path)
        if hashlib.sha256(original).hexdigest() != target["orig_sha256"]:
            return None
        if data != knob_on(original):
            return None
    return data


def conf_record_admits(backup_dir, target, record, current):
    """Prove ``current`` can be a partial truncate-then-write of this record.

    Admission is an exact byte prefix (including empty) of the verified
    intended payload, and the record's operation and endpoints must be the
    ones this target can actually pass through.  A foreign edit after an
    interrupted write is not a prefix and refuses; it is never licensed by the
    mere existence of a begin record.
    """
    if not isinstance(record, dict):
        return False
    operation = record.get("operation")
    endpoints = conf_endpoints(target, operation)
    if endpoints is None:
        return False
    before, after = endpoints
    if not before or not after:
        return False
    if record.get("before") != before or record.get("after") != after:
        return False
    payload = conf_payload_bytes(backup_dir, target, operation, after)
    if payload is None:
        return False
    return len(current) <= len(payload) and payload[:len(current)] == current


def interrupted_conf_write(backup_dir, state, target, current):
    progress = (state.get("progress") or {}).get(target["id"]) or {}
    if progress.get("phase") != "begin":
        return False
    records = [{"operation": progress.get("operation"), "before": progress.get("before"),
                "after": progress.get("after")}]
    for item in progress.get("history") or []:
        if isinstance(item, dict):
            records.append(item)
    return any(conf_record_admits(backup_dir, target, record, current) for record in records)


# ---- freeze --------------------------------------------------------------------------------------------------------
def freeze(root, test, selection, backup_dir, ctx):
    manifest, nv, mesa = package_candidates(PACKAGE)
    sign_tool = (os.environ.get("PHX_TRIAL_SIGN") or SIGN) if test else SIGN
    if os.path.lexists(str(backup_dir)):
        raise Refused("backup-exists", str(backup_dir))
    bundles = resolve_bundles(root, test, selection)
    dylibs, confs = resolve_files(root, test, selection)
    if not bundles and not dylibs and not confs:
        raise Refused("no-targets")
    check_hardlink_scope(dylibs, "dylib")
    check_hardlink_scope(confs, "conf")

    # Serialize against another stage/recover that may write the same target
    # directories, then prove the resolved set did not change while we locked.
    locks = DirLocks()
    locks.acquire(lock_directories(bundles, dylibs, confs))
    ctx["locks"] = locks
    again = (resolve_bundles(root, test, selection),) + tuple(resolve_files(root, test, selection))
    if not same_target_set(bundles, dylibs, confs, again):
        raise Refused("target-set-changed", "the live target set changed while acquiring locks")

    targets = []
    for bundle_index, entry in enumerate(bundles):
        real = entry["real"]
        exe = check_bundle(real, test)
        code = real / CODESIGN_DIR
        probe_writable(real / "Contents/MacOS")
        probe_writable(real / "Contents/_CodeSignature")
        for kind, suffix, path in (
                ("bundle-exe", "MacOS/NVMTLDriver", exe),
                ("bundle-code", "_CodeSignature/CodeResources", code)):
            meta = meta_of(path)
            targets.append({
                "id": "bundle-%d-%s" % (bundle_index, kind.split("-")[1]),
                "kind": kind,
                "bundle_index": bundle_index,
                "paths": [{"path": str(path), "alias": False, "meta": meta}],
                "bundle": str(real),
                "orig_sha256": meta["sha256"],
                "backup": "backup/bundle-%d-%s" % (bundle_index, kind.split("-")[1]),
                "staged": "staged/bundle-%d/NVMTLDriver.bundle/Contents/%s" % (bundle_index, suffix),
            })

    for index, group in enumerate(dylibs):
        for path in group["paths"]:
            check_dylib(path)
            probe_writable(path.parent)
        meta = meta_of(group["paths"][0])
        targets.append({
            "id": "dylib-%d" % index,
            "kind": "dylib",
            "paths": [{"path": str(p), "alias": len(group["paths"]) > 1,
                       "meta": meta_of(p)} for p in group["paths"]],
            "orig_sha256": meta["sha256"],
            "backup": "backup/dylib-%d" % index,
            "staged": "staged/dylib-%d/libvulkan_radeon.dylib" % index,
        })

    for index, group in enumerate(confs):
        for path in group["paths"]:
            if not os.access(path, os.R_OK | os.W_OK):
                raise Refused("conf-not-writable", str(path))
            probe_writable(path.parent)
            try:
                fd = os.open(str(path), os.O_WRONLY | os.O_NOFOLLOW)
                os.close(fd)
            except OSError as exc:
                raise Refused("conf-not-writable", "%s: %s" % (path, exc))
        inos = {(os.lstat(p).st_dev, os.lstat(p).st_ino) for p in group["paths"]}
        if len(inos) != 1:
            raise Refused("conf-hardlink-set-split", str([str(p) for p in group["paths"]]))
        meta = meta_of(group["paths"][0])
        original = read_bytes(group["paths"][0])
        new = knob_on(original)
        targets.append({
            "id": "conf-%d" % index,
            "kind": "conf",
            "paths": [{"path": str(p), "alias": len(group["paths"]) > 1,
                       "meta": meta_of(p)} for p in group["paths"]],
            "orig_sha256": meta["sha256"],
            "orig_size": len(original),
            "new_sha256": hashlib.sha256(new).hexdigest(),
            "backup": "backup/conf-%d" % index,
            "staged": "staged/conf-%d" % index,
            "inode": meta["ino"],
        })

    # Everything above is read-only.  Only now is the backup directory created,
    # exclusively, and its ownership token recorded before any copy or write.
    owner = create_backup_dir(backup_dir)
    ctx["owner"] = owner
    ctx["lock_fd"] = open_backup_lock(backup_dir, create=True)
    (backup_dir / "backup").mkdir(mode=0o700)
    (backup_dir / "staged").mkdir(mode=0o700)

    # Freeze every distinct content target first, then prove the copies read back.
    for target in targets:
        source = Path(target["paths"][0]["path"])
        dest = backup_dir / target["backup"]
        shutil.copy2(source, dest)
        if sha(dest) != target["orig_sha256"]:
            raise Refused("backup-readback-mismatch", str(dest))
        if target["kind"] == "conf":
            (backup_dir / target["staged"]).write_bytes(knob_on(read_bytes(dest)))
            if sha(backup_dir / target["staged"]) != target["new_sha256"]:
                raise Refused("conf-stage-readback-mismatch", target["id"])

    # Stage and sign each bundle in its own isolated directory.  The live
    # bundle is copied whole so Info.plist and nested libraries stay
    # byte-identical; only the executable and CodeResources may differ.
    for bundle_index, entry in enumerate(bundles):
        bundle_dir = backup_dir / "staged" / ("bundle-%d" % bundle_index)
        bundle_dir.mkdir(mode=0o700)
        staged = bundle_dir / "NVMTLDriver.bundle"
        shutil.copytree(entry["real"], staged, symlinks=False, copy_function=shutil.copy2)
        before = tree_hashes(entry["real"])
        if tree_hashes(staged) != before:
            raise Refused("bundle-stage-copy-mismatch", str(staged))
        shutil.copy2(nv, staged / "Contents/MacOS" / BUNDLE_EXE)
        live_exe = entry["real"] / "Contents/MacOS" / BUNDLE_EXE
        os.chmod(staged / "Contents/MacOS" / BUNDLE_EXE,
                 stat.S_IMODE(os.lstat(live_exe).st_mode))
        result = run([sign_tool, "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(staged)])
        if result.returncode:
            raise Refused("bundle-sign-failed", result.stderr.strip()[-300:])
        verify_signature(staged, True, "staged bundle")
        after = tree_hashes(staged)
        changed = {name for name in set(before) | set(after) if before.get(name) != after.get(name)}
        if not changed <= {"Contents/MacOS/NVMTLDriver", CODESIGN_DIR} or \
                "Contents/MacOS/NVMTLDriver" not in changed:
            raise Refused("bundle-stage-unexpected-diff", sorted(changed))
        if after.get("Contents/Info.plist") != before.get("Contents/Info.plist"):
            raise Refused("bundle-stage-plist-changed")

    for target in targets:
        if target["kind"] == "dylib":
            staged = backup_dir / target["staged"]
            Path(staged).parent.mkdir(mode=0o700)
            shutil.copy2(mesa, staged)
            os.chmod(staged, stat.S_IMODE(os.lstat(target["paths"][0]["path"]).st_mode))
            result = run([sign_tool, "--force", "--sign", "-", str(staged)])
            if result.returncode:
                raise Refused("dylib-sign-failed", result.stderr.strip()[-300:])
            verify_signature(staged, False, "staged dylib")

    kept = []
    for target in targets:
        staged = backup_dir / target["staged"]
        target["post_sha256"] = hashlib.sha256(read_bytes(staged)).hexdigest()
        # The main executable is sealed by its own embedded CodeDirectory, not
        # by CodeResources; a bundle whose resources did not change needs no
        # second live file written.
        if target["kind"] == "bundle-code" and target["post_sha256"] == target["orig_sha256"]:
            try:
                (backup_dir / target["backup"]).unlink()
            except OSError:
                pass
            continue
        kept.append(target)
    targets = kept

    state = {
        "tool": TOOL,
        "state_version": 2,
        "created": int(time.time()),
        "root": str(root),
        "backup": str(backup_dir),
        "backup_dev": owner["dev"],
        "backup_ino": owner["ino"],
        "token": owner["token"],
        "selection": selection,
        "status": "frozen",
        "mutation_started": False,
        "written": [],
        "progress": {},
        "candidate": {
            "commit": manifest["pairs"]["candidate"]["commit"],
            "nvmtl_sha256": manifest["pairs"]["candidate"]["nvmtl"]["sha256"],
            "mesa_sha256": manifest["pairs"]["candidate"]["mesa"]["sha256"],
        },
        "targets": targets,
    }
    write_state(backup_dir, state)
    return state


def tree_hashes(root):
    out = {}
    for path in sorted(Path(root).rglob("*")):
        if path.is_symlink():
            raise Refused("bundle-symlink", str(path))
        if path.is_file():
            out[str(path.relative_to(root))] = sha(path)
    return out


# ---- install / rollback / recover -----------------------------------------------------------------------------------
def install_target(backup_dir, state, target, test):
    staged = backup_dir / target["staged"]
    entries = target["paths"]
    if target["kind"] == "conf":
        live = check_conf_links(target, state.get("root"))
        for entry in entries:
            if sha(entry["path"]) != target["orig_sha256"]:
                raise Refused("target-changed", entry["path"])
        data = read_bytes(staged)
        begin_progress(backup_dir, state, target, "install",
                       target["orig_sha256"], target["new_sha256"])
        # One inode, one write: every name is the same file, so writing it
        # again per name would only repeat the same mutation.  `live.st_dev` is
        # the device proved for THIS boot; the frozen number may be stale.
        write_in_place(entries[0]["path"], data, target["new_sha256"], entries[0]["meta"], test,
                       expect_dev=live.st_dev)
        for entry in entries:
            st = os.lstat(entry["path"])
            if (st.st_dev, st.st_ino) != (live.st_dev, target["inode"]) or \
                    sha(entry["path"]) != target["new_sha256"]:
                raise Refused("conf-hardlink-set-broken", entry["path"])
        return

    first = entries[0]
    if test and os.environ.get("PHX_TRIAL_FAIL_DYLIB_PATH") == "0" \
            and target["kind"] == "dylib":
        raise Refused("test-fault-injected", "before %s path 0" % target["id"])
    if sha(first["path"]) != target["orig_sha256"]:
        raise Refused("target-changed", first["path"])
    replace_atomic(staged, first["path"], first["meta"], target["post_sha256"], test)
    for index, entry in enumerate(entries[1:], 1):
        if test and os.environ.get("PHX_TRIAL_FAIL_DYLIB_PATH") == str(index) \
                and target["kind"] == "dylib":
            raise Refused("test-fault-injected", "before %s path %d" % (target["id"], index))
        if sha(entry["path"]) != target["orig_sha256"]:
            raise Refused("target-changed", entry["path"])
        link_replace(first["path"], entry["path"], target["post_sha256"], test)


def link_identity(paths):
    identities = set()
    for entry in paths:
        st = os.lstat(entry["path"])
        identities.add((st.st_dev, st.st_ino))
    return identities


def verify_installed(backup_dir, target, test):
    for entry in target["paths"]:
        if sha(entry["path"]) != target["post_sha256"]:
            raise Refused("post-install-hash-mismatch", entry["path"])
    # The bundle's CodeResources is replaced after its executable, so the
    # signature is checked once both files are in place (cmd_stage, below).
    if target["kind"] == "dylib":
        if len(link_identity(target["paths"])) != 1:
            raise Refused("dylib-hardlink-split", target["id"])
        verify_signature(target["paths"][0]["path"], False, "installed dylib")
    if target["kind"] == "conf":
        live = os.lstat(target["paths"][0]["path"])
        for entry in target["paths"]:
            st = os.lstat(entry["path"])
            if (st.st_dev, st.st_ino) != (live.st_dev, target["inode"]):
                raise Refused("conf-inode-changed", entry["path"])


def restore_target(backup_dir, state, target, test):
    source = backup_dir / target["backup"]
    entries = target["paths"]
    if target["kind"] == "conf":
        live = check_conf_links(target, state.get("root"))
        data = read_bytes(source)
        begin_progress(backup_dir, state, target, "restore",
                       target.get("post_sha256"), target["orig_sha256"])
        write_in_place(entries[0]["path"], data, target["orig_sha256"], entries[0]["meta"], test,
                       expect_dev=live.st_dev)
        os.utime(entries[0]["path"],
                 ns=(entries[0]["meta"]["atime_ns"], entries[0]["meta"]["mtime_ns"]))
        for entry in entries:
            st = os.lstat(entry["path"])
            if (st.st_dev, st.st_ino) != (live.st_dev, target["inode"]) or \
                    sha(entry["path"]) != target["orig_sha256"]:
                raise Refused("conf-hardlink-set-broken", entry["path"])
        return

    current = sha(entries[0]["path"])
    if current not in (target["orig_sha256"], target.get("post_sha256")):
        raise Refused("target-changed-before-restore", entries[0]["path"])
    replace_atomic(source, entries[0]["path"], entries[0]["meta"], target["orig_sha256"], test)
    for entry in entries[1:]:
        current = sha(entry["path"])
        if current not in (target["orig_sha256"], target.get("post_sha256")):
            raise Refused("target-changed-before-restore", entry["path"])
        link_replace(entries[0]["path"], entry["path"], target["orig_sha256"], test)
    if len(link_identity(entries)) != 1:
        raise Refused("restored-hardlink-split", target["id"])
    if target["kind"] == "bundle-exe":
        # CodeResources is not a code object; the bundle signature is checked
        # after both its files are restored.
        verify_signature(Path(target["bundle"]), True, "restored bundle")
    elif target["kind"] == "dylib":
        verify_signature(entries[0]["path"], False, "restored dylib")


def rollback(backup_dir, state, written, test):
    errors = []
    for target in reversed(written):
        try:
            restore_target(backup_dir, state, target, test)
            if any(sha(entry["path"]) != target["orig_sha256"] for entry in target["paths"]):
                raise Refused("rollback-hash-mismatch", target["id"])
            clear_progress(state, target)
            # Same rule as recovery: a verified restore withdraws its begin
            # record durably before the next target is written.
            write_state(backup_dir, state)
        except Exception as exc:  # noqa: BLE001 - every failure must be reported
            errors.append({"target": target["id"], "error": str(exc)})
    state["status"] = "rolled-back" if not errors else "rollback-incomplete"
    state["rollback_errors"] = errors
    write_state(backup_dir, state)
    return errors


def release_context(ctx):
    locks = ctx.pop("locks", None)
    if locks is not None:
        locks.release()
    release_lock(ctx.pop("lock_fd", None))


def cmd_stage(root, test, selection, backup_dir):
    ctx = {"owner": None, "locks": None, "lock_fd": None}
    try:
        try:
            state = freeze(root, test, selection, backup_dir, ctx)
        except BaseException:
            # Only a directory this invocation created and still owns is a
            # cleanup candidate, and only before any live mutation.  A
            # caller-supplied path, a collision or another run's trial is
            # never removed.  The backup lock is still held while it is
            # removed, so no waiting recover can start against it.
            remove_owned_backup(backup_dir, ctx.get("owner"))
            release_context(ctx)
            raise
        written = []
        fail_after = None
        if test and os.environ.get("PHX_TRIAL_FAIL_AFTER") is not None:
            fail_after = int(os.environ["PHX_TRIAL_FAIL_AFTER"])
        crash_after = None
        if test and os.environ.get("PHX_TRIAL_CRASH_AFTER") is not None:
            crash_after = int(os.environ["PHX_TRIAL_CRASH_AFTER"])
        try:
            state["status"] = "staging"
            state["mutation_started"] = True
            state["written"] = []
            state["progress"] = {}
            write_state(backup_dir, state)
            order = {"bundle-exe": 0, "bundle-code": 1, "dylib": 2, "conf": 3}
            ordered = sorted(state["targets"], key=lambda t: order[t["kind"]])
            for index, target in enumerate(ordered):
                if fail_after is not None and index == fail_after:
                    raise Refused("test-fault-injected", "before target %s" % target["id"])
                # Record the target before touching any of its paths: a failed
                # or crashed multi-path write must still be restorable.  This
                # durable list, not process memory, is what recovery reads.
                written.append(target)
                state["written"] = [item["id"] for item in written]
                write_state(backup_dir, state)
                install_target(backup_dir, state, target, test)
                verify_installed(backup_dir, target, test)
                clear_progress(state, target)
                write_state(backup_dir, state)
                if crash_after is not None and index == crash_after:
                    os._exit(137)
            for target in state["targets"]:
                if target["kind"] == "bundle-exe":
                    verify_signature(target["bundle"], True, "installed bundle")
            state["status"] = "staged"
            state["written"] = [target["id"] for target in written]
            state["progress"] = {}
            write_state(backup_dir, state)
            print(json.dumps({"tool": TOOL, "status": "staged", "backup": str(backup_dir),
                              "targets": [target["id"] for target in state["targets"]]}, sort_keys=True))
            return 0
        except BaseException as exc:
            errors = rollback(backup_dir, state, written, test)
            print(json.dumps({"tool": TOOL, "status": state["status"], "error": str(exc),
                              "rollback_errors": errors, "backup": str(backup_dir)}, sort_keys=True),
                  file=sys.stderr)
            return 1
    finally:
        release_context(ctx)


def preflight_recovery(backup_dir, state):
    problems = []
    for target in state.get("targets", []):
        source = backup_dir / target["backup"]
        if not source.is_file():
            problems.append("%s backup missing" % target["id"])
        elif sha(source) != target["orig_sha256"]:
            problems.append("%s backup drifted" % target["id"])
        if target["kind"] == "conf":
            # The inode and its complete link set must still be the frozen
            # ones.  A third hash is accepted only for the exact target whose
            # in-place write the state records as begun and not finished;
            # an unrelated edit is drift and refuses before any target is
            # touched.
            try:
                check_conf_links(target, state.get("root"))
            except Refused as exc:
                problems.append(str(exc))
                continue
            for entry in target["paths"]:
                current = read_bytes(entry["path"])
                current_sha = hashlib.sha256(current).hexdigest()
                accepted = {target["orig_sha256"], target.get("post_sha256")}
                if current_sha in accepted:
                    continue
                # A third hash is admitted only when its exact bytes can still
                # be a partial write of this target and this journal
                # operation, proven against the verified payload.  Anything
                # else -- including an operator edit appended to a genuine
                # fragment -- is drift and refuses here, before any target is
                # modified.
                if not interrupted_conf_write(backup_dir, state, target, current):
                    problems.append("%s has an unexpected current hash" % entry["path"])
            continue
        for entry in target["paths"]:
            current = sha(entry["path"])
            if current not in (target["orig_sha256"], target.get("post_sha256")):
                problems.append("%s has an unexpected current hash" % entry["path"])
    if problems:
        raise Refused("recovery-preflight-failed", "; ".join(problems))


def cmd_recover(root, test, backup_dir):
    # Read-only ownership proof first: never create or write anything in a
    # directory that does not carry this tool's marker and frozen state.
    state = read_state(backup_dir)
    if state.get("tool") != TOOL:
        raise Refused("state-tool-mismatch")
    if state.get("root") != str(root):
        raise Refused("state-root-mismatch", "%s != %s" % (state.get("root"), root))
    if state.get("backup") != str(backup_dir):
        raise Refused("state-backup-mismatch", "%s != %s" % (state.get("backup"), backup_dir))
    token = state.get("token")
    owner = {"created": True, "dev": state.get("backup_dev"), "ino": state.get("backup_ino")}
    if not token or not prove_backup_owner(backup_dir, owner, token_expected=token,
                                           require_dev=False):
        raise Refused("backup-owner-mismatch", str(backup_dir))
    fd = open_backup_lock(backup_dir, create=False)
    locks = DirLocks()
    try:
        # Re-prove after locking: the directory and its state must still be the
        # same ones the pre-lock reads proved.
        if not prove_backup_owner(backup_dir, owner, token_expected=token, require_dev=False):
            raise Refused("backup-owner-mismatch", str(backup_dir))
        again = read_state(backup_dir)
        if again.get("token") != token or again.get("backup") != str(backup_dir):
            raise Refused("state-changed", str(backup_dir))
        state = again
        directories = set()
        for target in state.get("targets", []):
            for entry in target["paths"]:
                directories.add(str(Path(entry["path"]).parent))
        locks.acquire(directories)
        preflight_recovery(backup_dir, state)
        errors = []
        for target in reversed(state.get("targets", [])):
            try:
                restore_target(backup_dir, state, target, test)
                if any(sha(entry["path"]) != target["orig_sha256"] for entry in target["paths"]):
                    raise Refused("recovered-hash-mismatch", target["id"])
                clear_progress(state, target)
                # Persist the cleared permission for this target before the
                # next one is touched: a crash here must not leave a durable
                # begin record that would later license a third hash for a
                # write already completed and verified.
                write_state(backup_dir, state)
                if test and os.environ.get("PHX_TRIAL_CRASH_AFTER_RESTORE") == target["id"]:
                    os._exit(137)
            except Exception as exc:  # noqa: BLE001
                errors.append({"target": target["id"], "error": str(exc)})
        state["status"] = "recovered" if not errors else "recover-incomplete"
        state["recover_errors"] = errors
        write_state(backup_dir, state)
        print(json.dumps({"tool": TOOL, "status": state["status"], "backup": str(backup_dir),
                          "errors": errors}, sort_keys=True))
        return 0 if not errors else 1
    finally:
        locks.release()
        release_lock(fd)


# ---- status --------------------------------------------------------------------------------------------------------
def sysctl_gate(name):
    result = run(["/usr/sbin/sysctl", "-n", "debug." + name])
    if result.returncode:
        return None
    text = result.stdout.strip()
    return int(text) if text.lstrip("-").isdigit() else text


def cmd_status(root, test, selection):
    report = {"tool": TOOL, "status": "status", "root": str(root), "selection": selection,
              "manifest": None, "live": [], "backup": None, "gates": None}
    try:
        manifest, nv, mesa = package_candidates(PACKAGE)
        report["manifest"] = {
            "candidate_commit": manifest["pairs"]["candidate"]["commit"],
            "candidate_nvmtl": manifest["pairs"]["candidate"]["nvmtl"]["sha256"],
            "candidate_mesa": manifest["pairs"]["candidate"]["mesa"]["sha256"],
            "kernel": {name: info.get("executable_sha256")
                       for name, info in manifest.get("kernel_companions", {}).items()},
        }
    except Refused as exc:
        report["manifest"] = {"error": str(exc)}
    for entry in resolve_bundles(root, test, selection):
        exe = entry["real"] / "Contents/MacOS" / BUNDLE_EXE
        report["live"].append({"path": str(entry["real"]), "aliases": [str(a) for a in entry["aliases"]],
                               "sha256": sha(exe) if exe.is_file() else None})
    try:
        for group in resolve_files(root, test, selection)[0]:
            for path in group["paths"]:
                report["live"].append({"path": str(path), "sha256": sha(path)})
        for group in resolve_files(root, test, selection)[1]:
            for path in group["paths"]:
                report["live"].append({"path": str(path), "sha256": sha(path),
                                       "ino": os.lstat(path).st_ino})
    except Refused as exc:
        report["live"].append({"error": str(exc)})
    if not test:
        report["gates"] = {"debug.phx_surfshare": sysctl_gate("phx_surfshare"),
                           "debug.phxfb_zerocopy": sysctl_gate("phxfb_zerocopy")}
    print(json.dumps(report, indent=2, sort_keys=True))
    return 0


# ---- CLI -----------------------------------------------------------------------------------------------------------
def backup_default(root, test):
    stamp = time.strftime("%Y%m%d-%H%M%S")
    if test:
        return root / "private/tmp/surface-pair-" + stamp
    return Path("/Users/Shared/gpu/backup/surface-pair-" + stamp)


def main(argv=None):
    global PACKAGE
    parser = argparse.ArgumentParser(description="stage/recover the frozen selector-23 userspace pair")
    parser.add_argument("--package", type=Path, default=PACKAGE)
    parser.add_argument("command", choices=("status", "stage", "recover"))
    parser.add_argument("--gpubundles", action="store_const", const="gpubundles", dest="selection")
    parser.add_argument("--phxgpu", action="store_const", const="phxgpu", dest="selection")
    parser.add_argument("--both", action="store_const", const="both", dest="selection")
    parser.add_argument("--backup", type=Path)
    parser.add_argument("backup_positional", nargs="?", type=Path)
    args = parser.parse_args(argv)
    PACKAGE = args.package.resolve()
    selection = args.selection or "gpubundles"
    root, test = resolve_root(os.environ.get("PHX_TRIAL_ROOT"), args.command != "status")
    backup = args.backup or args.backup_positional
    if args.command == "status":
        try:
            return cmd_status(root, test, selection)
        except OSError as exc:
            print(json.dumps({"tool": TOOL, "status": "refused", "reason": "io-error",
                              "detail": str(exc)}, sort_keys=True), file=sys.stderr)
            return 2
    if backup is None:
        backup = backup_default(root, test)
    backup = backup.resolve()
    try:
        if test and not inside(root, backup):
            raise Refused("backup-escapes-test-root", str(backup))
        if args.command == "stage":
            return cmd_stage(root, test, selection, backup)
        return cmd_recover(root, test, backup)
    except Refused as exc:
        print(json.dumps({"tool": TOOL, "status": "refused", "reason": exc.reason,
                          "detail": exc.detail}, sort_keys=True), file=sys.stderr)
        return 2
    except OSError as exc:
        print(json.dumps({"tool": TOOL, "status": "refused", "reason": "io-error",
                          "detail": str(exc)}, sort_keys=True), file=sys.stderr)
        return 2


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Refused as exc:
        print(json.dumps({"tool": TOOL, "status": "refused", "reason": exc.reason,
                          "detail": exc.detail}, sort_keys=True), file=sys.stderr)
        sys.exit(2)
