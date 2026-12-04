#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Stage, verify and recover the frozen selector-23 NVMTL/Mesa userspace pair.

This is the tool the generated ``build/surface-pair/trial-stage.sh`` runs.  It
never edits a live file in place by copying over it (the previous script did
that, which can SIGBUS a process that has the old inode mapped) and it never
tears a bundle down before installing a replacement.  The rules:

* preflight everything before the first live write: resolve the real target
  behind every alias, prove each target is the expected live artifact (bundle
  identifier/executable, Mach-O type, install name, live code signature), prove
  the target and backup directories are writable, and refuse when any of that
  cannot be shown;
* freeze every target's bytes, mode/owner/flags/times/xattrs and both
  ``nvrm610.conf`` links under a private backup directory, and verify the
  backup reads back before writing;
* sign the candidate bundle and dylib in an isolated directory, verify
  ``codesign --verify --deep --strict`` there, and re-hash before and after;
* install only by creating a new file in the target's own directory, applying
  the original metadata, fsyncing, checking the hash, and ``os.replace``-ing it
  over the target (the same atomic-new-inode flow as
  ``tools/vcn_uma_power_trial.py``).  The bundle keeps its directory, Info.plist
  and nested libraries; only the executable and its CodeResources are replaced.
* the configuration file is the one exception: it keeps its inode so the two
  ``nvrm610.conf`` hard links stay one file.  Its original bytes are frozen and
  restored through the same inode;
* any failure after the first write rolls every already-written target back
  from the frozen backups and verifies the original hashes;
* ``recover`` verifies every backup before writing anything and restores the
  frozen bytes, metadata and conf inode.

Nothing here writes EFI/AuxKC/NVRAM/sysctl, loads a kext, restarts WindowServer
or reboots.  The kernel gates (``debug.phx_surfshare``, ``debug.phxfb_zerocopy``)
are documented trial steps, not actions of this tool.

Test mode (``PHX_TRIAL_ROOT`` + ``PHX_TRIAL_TEST=1`` + a
``.phx-trial-sandbox`` marker) lets the offline drills exercise this exact
program against a temporary tree.  It is refused for ``/`` and every resolved
path is confined to that root.
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TOOL = "phx-surface-trial/1"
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


def check_conf_links(target):
    """Prove the in-place conf target still has its frozen inode and link set."""
    entries = target["paths"]
    first = entries[0]
    st = os.lstat(first["path"])
    if (st.st_dev, st.st_ino) != (first["meta"]["dev"], target["inode"]):
        raise Refused("conf-inode-changed", first["path"])
    if st.st_nlink != len(entries):
        raise Refused("conf-hardlink-set-changed",
                      "%s has %d links, %d frozen" % (first["path"], st.st_nlink, len(entries)))
    for entry in entries[1:]:
        cur = os.lstat(entry["path"])
        if (cur.st_dev, cur.st_ino) != (st.st_dev, st.st_ino):
            raise Refused("conf-hardlink-set-split", entry["path"])


def write_in_place(path, data, expected_sha, meta):
    st_before = os.lstat(path)
    if stat.S_ISLNK(st_before.st_mode):
        raise Refused("conf-symlink", str(path))
    fd = os.open(str(path), os.O_WRONLY | os.O_NOFOLLOW)
    try:
        os.ftruncate(fd, 0)
        os.lseek(fd, 0, os.SEEK_SET)
        view = memoryview(data)
        while view:
            written = os.write(fd, view)
            if written <= 0:
                raise OSError("short write")
            view = view[written:]
        os.fsync(fd)
    finally:
        os.close(fd)
    if sha(path) != expected_sha:
        raise Refused("conf-readback-mismatch", str(path))
    st_after = os.lstat(path)
    if (st_after.st_dev, st_after.st_ino) != (meta["dev"], meta["ino"]):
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


# ---- freeze --------------------------------------------------------------------------------------------------------
def freeze(root, test, selection, backup_dir):
    manifest, nv, mesa = package_candidates(PACKAGE)
    sign_tool = (os.environ.get("PHX_TRIAL_SIGN") or SIGN) if test else SIGN
    if backup_dir.exists():
        raise Refused("backup-exists", str(backup_dir))
    bundles = resolve_bundles(root, test, selection)
    dylibs, confs = resolve_files(root, test, selection)
    if not bundles and not dylibs and not confs:
        raise Refused("no-targets")
    check_hardlink_scope(dylibs, "dylib")
    check_hardlink_scope(confs, "conf")

    targets = []
    for entry in bundles:
        real = entry["real"]
        exe = check_bundle(real, test)
        code = real / CODESIGN_DIR
        probe_writable(real / "Contents/MacOS")
        probe_writable(real / "Contents/_CodeSignature")
        for kind, path in (("bundle-exe", exe), ("bundle-code", code)):
            meta = meta_of(path)
            targets.append({
                "id": kind,
                "kind": kind,
                "paths": [{"path": str(path), "alias": False, "meta": meta}],
                "bundle": str(real),
                "orig_sha256": meta["sha256"],
                "backup": "backup/" + kind,
                "staged": "staged/NVMTLDriver.bundle/Contents/" +
                          ("MacOS/NVMTLDriver" if kind == "bundle-exe" else "_CodeSignature/CodeResources"),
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
            "staged": "staged/libvulkan_radeon.dylib",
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

    backup_dir.mkdir(parents=True, mode=0o700)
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

    # Stage and sign in the isolated directory.  The live bundle is copied whole
    # so Info.plist and nested libraries stay byte-identical; only the executable
    # and CodeResources may differ after signing.
    for entry in bundles:
        staged = backup_dir / "staged/NVMTLDriver.bundle"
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
        if target["id"] == "bundle-code" and target["post_sha256"] == target["orig_sha256"]:
            try:
                (backup_dir / target["backup"]).unlink()
            except OSError:
                pass
            continue
        kept.append(target)
    targets = kept

    state = {
        "tool": TOOL,
        "created": int(time.time()),
        "root": str(root),
        "selection": selection,
        "status": "frozen",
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
def install_target(backup_dir, target, test):
    staged = backup_dir / target["staged"]
    if target["kind"] == "conf":
        check_conf_links(target)
        for entry in target["paths"]:
            if sha(entry["path"]) != target["orig_sha256"]:
                raise Refused("target-changed", entry["path"])
        data = read_bytes(staged)
        for entry in target["paths"]:
            write_in_place(entry["path"], data, target["new_sha256"], entry["meta"])
        return
    for index, entry in enumerate(target["paths"]):
        if test and os.environ.get("PHX_TRIAL_FAIL_DYLIB_PATH") == str(index) \
                and target["kind"] == "dylib":
            raise Refused("test-fault-injected", "before %s path %d" % (target["id"], index))
        if sha(entry["path"]) != target["orig_sha256"]:
            raise Refused("target-changed", entry["path"])
        replace_atomic(staged, entry["path"], entry["meta"], target["post_sha256"], test)


def target_hashes(target):
    return {entry["path"]: sha(entry["path"]) for entry in target["paths"]}


def verify_installed(backup_dir, target, test):
    for entry in target["paths"]:
        if sha(entry["path"]) != target["post_sha256"]:
            raise Refused("post-install-hash-mismatch", entry["path"])
    # The bundle's CodeResources is replaced after its executable, so the
    # signature is checked once both files are in place (cmd_stage, below).
    if target["kind"] == "dylib":
        verify_signature(target["paths"][0]["path"], False, "installed dylib")
    if target["kind"] == "conf":
        for entry in target["paths"]:
            if os.lstat(entry["path"]).st_ino != target["inode"]:
                raise Refused("conf-inode-changed", entry["path"])


def restore_target(backup_dir, target, test):
    source = backup_dir / target["backup"]
    if target["kind"] == "conf":
        check_conf_links(target)
        data = read_bytes(source)
        for entry in target["paths"]:
            write_in_place(entry["path"], data, target["orig_sha256"], entry["meta"])
            os.utime(entry["path"], ns=(entry["meta"]["atime_ns"], entry["meta"]["mtime_ns"]))
        if os.lstat(target["paths"][0]["path"]).st_ino != target["inode"]:
            raise Refused("conf-inode-changed", target["paths"][0]["path"])
        return
    for entry in target["paths"]:
        current = sha(entry["path"])
        if current not in (target["orig_sha256"], target.get("post_sha256")):
            raise Refused("target-changed-before-restore", entry["path"])
        replace_atomic(source, entry["path"], entry["meta"], target["orig_sha256"], test)
    if target["kind"] == "bundle-exe":
        # CodeResources is not a code object; the bundle signature is checked
        # after both its files are restored.
        verify_signature(Path(target["bundle"]), True, "restored bundle")
    elif target["kind"] == "dylib":
        verify_signature(target["paths"][0]["path"], False, "restored dylib")


def rollback(backup_dir, state, written, test):
    errors = []
    for target in reversed(written):
        try:
            restore_target(backup_dir, target, test)
            if any(sha(entry["path"]) != target["orig_sha256"] for entry in target["paths"]):
                raise Refused("rollback-hash-mismatch", target["id"])
        except Exception as exc:  # noqa: BLE001 - every failure must be reported
            errors.append({"target": target["id"], "error": str(exc)})
    state["status"] = "rolled-back" if not errors else "rollback-incomplete"
    state["rollback_errors"] = errors
    write_state(backup_dir, state)
    return errors


def cmd_stage(root, test, selection, backup_dir):
    try:
        state = freeze(root, test, selection, backup_dir)
    except BaseException:
        if backup_dir.exists() and not (backup_dir / "state.json").exists():
            shutil.rmtree(backup_dir, ignore_errors=True)
        raise
    written = []
    fail_after = None
    if test and os.environ.get("PHX_TRIAL_FAIL_AFTER") is not None:
        fail_after = int(os.environ["PHX_TRIAL_FAIL_AFTER"])
    try:
        state["status"] = "staging"
        write_state(backup_dir, state)
        order = {"bundle-exe": 0, "bundle-code": 1, "dylib": 2, "conf": 3}
        ordered = sorted(state["targets"], key=lambda t: order[t["kind"]])
        for index, target in enumerate(ordered):
            if fail_after is not None and index == fail_after:
                raise Refused("test-fault-injected", "before target %s" % target["id"])
            # Record the target before touching any of its paths: a multi-path
            # dylib/conf partly written must still be restored on failure.
            written.append(target)
            install_target(backup_dir, target, test)
            verify_installed(backup_dir, target, test)
        for target in state["targets"]:
            if target["kind"] == "bundle-exe":
                verify_signature(target["bundle"], True, "installed bundle")
        state["status"] = "staged"
        state["written"] = [target["id"] for target in written]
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


def preflight_recovery(backup_dir, state):
    problems = []
    for target in state.get("targets", []):
        source = backup_dir / target["backup"]
        if not source.is_file():
            problems.append("%s backup missing" % target["id"])
        elif sha(source) != target["orig_sha256"]:
            problems.append("%s backup drifted" % target["id"])
        if target["kind"] == "conf":
            # An interrupted in-place conf write can leave a third hash; the
            # frozen backup is still the authority for recovery, but the
            # inode/link set must still be ours.
            try:
                check_conf_links(target)
            except Refused as exc:
                problems.append(str(exc))
            continue
        for entry in target["paths"]:
            current = sha(entry["path"])
            if current not in (target["orig_sha256"], target.get("post_sha256")):
                problems.append("%s has an unexpected current hash" % entry["path"])
    if problems:
        raise Refused("recovery-preflight-failed", "; ".join(problems))


def cmd_recover(root, test, backup_dir):
    state = read_state(backup_dir)
    if state.get("tool") != TOOL:
        raise Refused("state-tool-mismatch")
    if state.get("root") != str(root):
        raise Refused("state-root-mismatch", "%s != %s" % (state.get("root"), root))
    preflight_recovery(backup_dir, state)
    errors = []
    for target in reversed(state.get("targets", [])):
        try:
            restore_target(backup_dir, target, test)
            if any(sha(entry["path"]) != target["orig_sha256"] for entry in target["paths"]):
                raise Refused("recovered-hash-mismatch", target["id"])
        except Exception as exc:  # noqa: BLE001
            errors.append({"target": target["id"], "error": str(exc)})
    state["status"] = "recovered" if not errors else "recover-incomplete"
    state["recover_errors"] = errors
    write_state(backup_dir, state)
    print(json.dumps({"tool": TOOL, "status": state["status"], "backup": str(backup_dir),
                      "errors": errors}, sort_keys=True))
    return 0 if not errors else 1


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
