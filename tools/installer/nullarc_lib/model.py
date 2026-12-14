# SPDX-License-Identifier: MIT
"""Filesystem model, path mapping and subprocess hooks for the nullarc installer.

Every live path is defined *unrooted* (as it appears on a real Mac) and mapped
through ``--root``.  Tests point ``--root`` at a temporary directory and every
mutating tool at a mock through the documented ``*_BIN`` environment hooks.
"""

from __future__ import annotations

import hashlib
import os
import shutil
import stat
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable, Mapping

# --------------------------------------------------------------------------- #
# Components and canonical paths
# --------------------------------------------------------------------------- #

COMPONENTS = ("nvmtl", "nvrm-conf", "phxaccel", "phxbringup-efi", "daemons")
COMPONENT_ALIASES = {
    "nvrm-conf": "nvrm-conf",
    "nvrm_conf": "nvrm-conf",
    "nvrmconf": "nvrm-conf",
    "conf": "nvrm-conf",
    "efi": "phxbringup-efi",
    "phxbringup": "phxbringup-efi",
    "bringup": "phxbringup-efi",
    "launchdaemons": "daemons",
    "daemon": "daemons",
}

# Unrooted canonical layout.
GPUBUNDLES = "/Library/GPUBundles"
PHXGPU = "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
PLUGIN_BUNDLE = PHXGPU + "/NVMTLDriver.bundle"
PLUGIN_BIN = PLUGIN_BUNDLE + "/Contents/MacOS/NVMTLDriver"
PLUGIN_CODERESOURCES = PLUGIN_BUNDLE + "/Contents/_CodeSignature/CodeResources"
PLUGIN_ALIAS = GPUBUNDLES + "/NVMTLDriver.bundle"
NVMTL_DIR = PHXGPU + "/nvmtl"
NVMTL_ALIAS = GPUBUNDLES + "/nvmtl"
NVRM_CONF = NVMTL_DIR + "/nvrm610.conf"
NVRM_CONF_ALIAS = NVMTL_ALIAS + "/nvrm610.conf"
PHXVCNVT = NVMTL_DIR + "/libphxvcnvt.dylib"
EXTENSIONS = "/Library/Extensions"
PHXACCEL_KEXT = EXTENSIONS + "/PhxAccel.kext"
AUXKC = "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
LAUNCHDAEMONS = "/Library/LaunchDaemons"
# The live support directory is spelled "NullArc" (APFS is case-insensitive,
# so the historical "Nullarc" spelling resolves on a Mac; tests and any
# case-sensitive host need the exact name).
NULLARC_SUPPORT = "/Library/Application Support/NullArc"
GPU_SHARED = "/Users/Shared/gpu"
PKG_ROOT = "/private/var/db/nullarc-installer"

# Daemons that belong to nullarc.  Anything else in /Library/LaunchDaemons is
# never touched, including other nullarc-prefixed workstream daemons.
NULLARC_DAEMONS = (
    "local.phxboot.plist",
    "local.nullarc.phx-power-tune.plist",
    "local.nullarc.phx-m2-rearm.plist",
    "local.nullarc.phx-zerocopy.plist",
)
NULLARC_DAEMON_SCRIPTS = (
    "phx-power-tune.sh",
    "phx-m2-rearm.sh",
    "phx-zerocopy.sh",
)
KILL_SWITCHES = (
    GPU_SHARED + "/phxpm-off",
    GPU_SHARED + "/phxzc-off",
    GPU_SHARED + "/phxzc-async-off",
)

NULLARC_BUNDLE_IDS = frozenset({"com.luuumi.PhxAccel"})
NULLARC_BUNDLE_PREFIXES = ("org.drip.", "com.luuumi.")


def is_nullarc_bundle_id(bundle_id: str) -> bool:
    return bundle_id in NULLARC_BUNDLE_IDS or bundle_id.startswith(NULLARC_BUNDLE_PREFIXES)


def parse_components(value: str | Iterable[str] | None, *, for_uninstall: bool = False) -> list[str]:
    """Expand ``all`` / comma lists into the canonical ordered component list."""
    if value is None:
        value = "all"
    if isinstance(value, str):
        raw = [p.strip() for p in value.split(",") if p.strip()]
    else:
        raw = [p.strip() for p in value if p.strip()]
    if not raw or "all" in raw:
        selected = list(COMPONENTS)
        if for_uninstall:
            # Removing the OpenCore kext is deliberately opt-in: it lives in
            # EFI and the historical uninstaller leaves it there on purpose.
            selected.remove("phxbringup-efi")
        return selected
    out: list[str] = []
    for item in raw:
        if item == "all":
            for c in (COMPONENTS if not for_uninstall else COMPONENTS[:-1]):
                if c not in out:
                    out.append(c)
            continue
        canonical = COMPONENT_ALIASES.get(item, item)
        if canonical not in COMPONENTS:
            raise ValueError("unknown component: %s (choose from %s)" % (item, ", ".join(COMPONENTS)))
        if canonical not in out:
            out.append(canonical)
    return out


# --------------------------------------------------------------------------- #
# Root mapping and filesystem helpers
# --------------------------------------------------------------------------- #

def rooted(root: str, live_path: str) -> str:
    """Map an unrooted live path into the selected root."""
    if not live_path.startswith("/"):
        raise ValueError("live path must be absolute: %r" % (live_path,))
    if root in (None, "", "/"):
        return live_path
    return os.path.join(root.rstrip("/"), live_path.lstrip("/"))


def unrooted(root: str, path: str) -> str:
    """Best-effort inverse of :func:`rooted` (used in reports)."""
    if root in (None, "", "/"):
        return path
    r = root.rstrip("/")
    if path == r:
        return "/"
    if path.startswith(r + "/"):
        return path[len(r):]
    return path


def lstat_or_none(path: str) -> os.stat_result | None:
    try:
        return os.lstat(path)
    except OSError:
        return None


def realpath_or_none(path: str) -> str | None:
    if not os.path.lexists(path):
        return None
    try:
        return os.path.realpath(path)
    except OSError:
        # A 0700 parent (/Library/GPUBundles/nvmtl) cannot be traversed by a
        # non-root audit.  The caller reports the component as unreadable
        # rather than treating it as absent.
        return None


def kind_of(path: str) -> str:
    st = lstat_or_none(path)
    if st is None:
        return "missing"
    if stat.S_ISLNK(st.st_mode):
        return "symlink"
    if stat.S_ISDIR(st.st_mode):
        return "dir"
    if stat.S_ISREG(st.st_mode):
        return "file"
    return "other"


def mode_string(st: os.stat_result) -> str:
    return oct(stat.S_IMODE(st.st_mode))


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def tree_digest(path: str) -> str:
    """Deterministic digest of a directory tree (names, types, modes, contents)."""
    h = hashlib.sha256()
    base = Path(path)
    for entry in sorted(base.rglob("*"), key=lambda p: os.fsencode(str(p.relative_to(base)))):
        rel = str(entry.relative_to(base))
        st = os.lstat(entry)
        if stat.S_ISLNK(st.st_mode):
            h.update(b"L\0" + rel.encode() + b"\0" + os.readlink(entry).encode() + b"\0")
        elif stat.S_ISDIR(st.st_mode):
            h.update(b"D\0" + rel.encode() + b"\0" + oct(stat.S_IMODE(st.st_mode)).encode() + b"\0")
        elif stat.S_ISREG(st.st_mode):
            h.update(b"F\0" + rel.encode() + b"\0" + oct(stat.S_IMODE(st.st_mode)).encode() + b"\0")
            h.update(sha256_file(str(entry)).encode() + b"\0")
        else:
            h.update(b"O\0" + rel.encode() + b"\0")
    return h.hexdigest()


def digest_for(path: str) -> str:
    k = kind_of(path)
    if k == "file":
        return sha256_file(path)
    if k == "dir":
        return tree_digest(path)
    return ""


def ensure_dir(path: str) -> None:
    os.makedirs(path, exist_ok=True)


def remove_path(path: str) -> None:
    st = lstat_or_none(path)
    if st is None:
        return
    if stat.S_ISDIR(st.st_mode) and not stat.S_ISLNK(st.st_mode):
        shutil.rmtree(path)
    else:
        os.unlink(path)


def copy_tree(src: str, dst: str) -> None:
    if os.path.lexists(dst):
        remove_path(dst)
    shutil.copytree(src, dst, symlinks=True, copy_function=shutil.copy2)


def copy_file(src: str, dst: str) -> None:
    ensure_dir(os.path.dirname(dst) or ".")
    tmp = dst + ".nullarc-tmp.%d" % os.getpid()
    remove_path(tmp)
    shutil.copy2(src, tmp)
    os.replace(tmp, dst)


def copy_symlink(src: str, dst: str) -> None:
    target = os.readlink(src)
    ensure_dir(os.path.dirname(dst) or ".")
    tmp = dst + ".nullarc-tmp.%d" % os.getpid()
    remove_path(tmp)
    os.symlink(target, tmp)
    os.replace(tmp, dst)


def atomic_write(path: str, data: bytes, mode: int = 0o644) -> None:
    """Create/replace ``path`` atomically with a new inode."""
    ensure_dir(os.path.dirname(path) or ".")
    tmp = path + ".nullarc-tmp.%d" % os.getpid()
    remove_path(tmp)
    with open(tmp, "wb") as fh:
        fh.write(data)
        fh.flush()
        os.fsync(fh.fileno())
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def write_in_place(path: str, data: bytes, mode: int | None = None) -> int:
    """Write bytes without replacing the inode (hardlinks stay intact).

    Returns the inode observed after the write.
    """
    ensure_dir(os.path.dirname(path) or ".")
    if not os.path.exists(path):
        # A brand-new file: this is the only case where an inode is created.
        with open(path, "wb") as fh:
            fh.write(data)
            fh.flush()
            os.fsync(fh.fileno())
        if mode is not None:
            os.chmod(path, mode)
        return os.stat(path).st_ino
    with open(path, "r+b") as fh:
        fh.seek(0)
        fh.write(data)
        fh.truncate()
        fh.flush()
        os.fsync(fh.fileno())
    if mode is not None:
        os.chmod(path, mode)
    return os.stat(path).st_ino


def link_or_replace(src: str, dst: str) -> None:
    ensure_dir(os.path.dirname(dst) or ".")
    tmp = dst + ".nullarc-tmp.%d" % os.getpid()
    remove_path(tmp)
    os.link(src, tmp)
    os.replace(tmp, dst)


def apply_owner(path: str, uid: int, gid: int) -> None:
    if os.geteuid() == 0:
        try:
            os.chown(path, uid, gid, follow_symlinks=False)
        except OSError:
            pass


def is_expandable_user_path(path: str) -> bool:
    return path.startswith("/Users/") or path.startswith("/private/var/db/")


# --------------------------------------------------------------------------- #
# Tool hooks
# --------------------------------------------------------------------------- #

HOOK_DEFAULTS = {
    "KMUTIL_BIN": ("kmutil", "/usr/bin/kmutil"),
    "CODESIGN_BIN": ("codesign", "/usr/bin/codesign"),
    "CSRUTIL_BIN": ("csrutil", "/usr/bin/csrutil"),
    "DISKUTIL_BIN": ("diskutil", "/usr/sbin/diskutil"),
    "OCVALIDATE_BIN": ("ocvalidate", "/usr/local/bin/ocvalidate"),
    "LAUNCHCTL_BIN": ("launchctl", "/bin/launchctl"),
    "PLUTIL_BIN": ("plutil", "/usr/bin/plutil"),
    "DITTO_BIN": ("ditto", "/usr/bin/ditto"),
    "KEXTSTAT_BIN": ("kextstat", "/usr/sbin/kextstat"),
    "SW_VERS_BIN": ("sw_vers", "/usr/bin/sw_vers"),
    "SHASUM_BIN": ("shasum", "/usr/bin/shasum"),
}


class ToolError(RuntimeError):
    pass


@dataclass
class Result:
    argv: list[str]
    returncode: int
    stdout: str
    stderr: str

    @property
    def ok(self) -> bool:
        return self.returncode == 0


class Runner:
    """Runs tools through injectable hooks.

    ``dry_run`` suppresses *mutating* invocations; read-only calls (status,
    inspect, lint) still run so the plan can be accurate.
    """

    def __init__(self, root: str, dry_run: bool = False, env: Mapping[str, str] | None = None,
                 verbose: bool = False):
        self.root = root
        self.dry_run = dry_run
        self.env = dict(os.environ if env is None else env)
        self.verbose = verbose
        self.log: list[Result] = []

    def resolve(self, hook: str) -> str | None:
        value = self.env.get(hook)
        if value:
            return value
        name, fallback = HOOK_DEFAULTS[hook]
        found = shutil.which(name)
        if found:
            return found
        if os.path.exists(fallback):
            return fallback
        return None

    def run(self, hook: str, args: list[str], *, check: bool = True, mutating: bool = False,
            input_text: str | None = None) -> Result:
        if mutating and self.dry_run:
            result = Result([hook] + list(args), 0, "", "")
            self.log.append(result)
            if self.verbose:
                print("[dry-run] %s %s" % (hook, " ".join(args)))
            return result
        exe = self.resolve(hook)
        if exe is None:
            raise ToolError("%s is not available (set %s)" % (hook, hook))
        try:
            proc = subprocess.run([exe] + list(args), capture_output=True, text=True,
                                  env=self.env, input=input_text)
        except OSError as exc:
            raise ToolError("%s failed to start: %s" % (hook, exc)) from exc
        result = Result([exe] + list(args), proc.returncode, proc.stdout, proc.stderr)
        self.log.append(result)
        if self.verbose:
            print("[tool] %s rc=%d %s" % (hook, result.returncode, " ".join(args)))
        if check and not result.ok:
            raise ToolError("%s exited %d: %s" % (hook, result.returncode,
                                                  (result.stderr or result.stdout).strip()))
        return result


# --------------------------------------------------------------------------- #
# SIP and kmutil helpers
# --------------------------------------------------------------------------- #

def sip_status(runner: Runner) -> str:
    result = runner.run("CSRUTIL_BIN", ["status"], check=False)
    text = (result.stdout + "\n" + result.stderr).lower()
    if "disabled" in text:
        return "disabled"
    if "enabled" in text:
        return "enabled"
    return "unknown"


def require_sip_relaxed(runner: Runner, operation: str) -> None:
    if runner.dry_run:
        return
    status = sip_status(runner)
    if status == "disabled":
        return
    if status == "enabled":
        raise ToolError("System Integrity Protection is enabled; %s needs it relaxed "
                        "(OpenCore csr-active-config 7F080000). Refusing to mutate." % operation)
    raise ToolError("cannot determine SIP status; refusing to %s (fail closed). "
                    "Set CSRUTIL_BIN to a working csrutil." % operation)


def kmutil_inspect(runner: Runner, kc_path: str) -> dict[str, dict[str, str]]:
    """Parse ``kmutil inspect -a x86_64 -A <kc>`` into {bundle_id: {...}}."""
    result = runner.run("KMUTIL_BIN", ["inspect", "-a", "x86_64", "-A", kc_path], check=False)
    if not result.ok:
        raise ToolError("kmutil inspect failed for %s: %s" %
                        (kc_path, (result.stderr or result.stdout).strip()))
    entries: dict[str, dict[str, str]] = {}
    for line in result.stdout.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "Extension Information" in line:
            continue
        if line.lower().startswith(("no variant", "auxiliary kext collection", "bundle")):
            continue
        parts = line.split("\t")
        if len(parts) < 3:
            parts = line.split()
        if len(parts) < 3:
            continue
        bundle_id, version, path = parts[0], parts[1], parts[2]
        if "." not in bundle_id or not path.startswith("/"):
            continue
        entries[bundle_id] = {"version": version, "path": path, "raw": line}
    return entries


def preserved_kexts(entries: Mapping[str, Mapping[str, str]]) -> dict[str, dict[str, str]]:
    return {bid: dict(info) for bid, info in entries.items() if not is_nullarc_bundle_id(bid)}


def kmutil_create_aux(runner: Runner, root: str, new_kc: str, *, include_phxaccel: bool) -> Result:
    """Build a new AuxKC in ``new_kc`` (never publishes it)."""
    args = [
        "create", "-n", "aux",
        "--volume-root", root or "/",
        "--allow-missing-kdk",
        "--kernel", rooted(root, "/System/Library/Kernels/kernel"),
        "-B", rooted(root, "/System/Library/KernelCollections/BootKernelExtensions.kc"),
        "-S", rooted(root, "/System/Library/KernelCollections/SystemKernelExtensions.kc"),
        "--repository", rooted(root, "/Library/Extensions"),
        "--repository", rooted(root, "/Library/Apple/System/Library/Extensions"),
    ]
    if include_phxaccel:
        args += ["--bundle-path", rooted(root, PHXACCEL_KEXT)]
    # AppleHDA is restored by OCLP on Tahoe and must survive an AuxKC rebuild.
    hda = rooted(root, "/Library/Extensions/AppleHDA.kext")
    if os.path.isdir(hda):
        for rel in ("", "/Contents/PlugIns/IOHDAFamily.kext",
                    "/Contents/PlugIns/AppleHDAController.kext",
                    "/Contents/PlugIns/DspFuncLib.kext",
                    "/Contents/PlugIns/AppleHDAHardwareConfigDriver.kext",
                    "/Contents/PlugIns/AppleMikeyDriver.kext"):
            cand = hda + rel
            if os.path.exists(cand):
                args += ["--bundle-path", cand]
    args += ["-A", new_kc, "-z"]
    return runner.run("KMUTIL_BIN", args, check=False, mutating=True)


def codesign_identify(runner: Runner, path: str) -> dict[str, str]:
    result = runner.run("CODESIGN_BIN", ["-dv", "--verbose=4", path], check=False)
    text = result.stdout + "\n" + result.stderr
    out: dict[str, str] = {}
    for line in text.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            out[key.strip()] = value.strip()
    return out


def codesign_verify(runner: Runner, path: str, *, deep: bool = True) -> Result:
    args = ["--verify"]
    if deep:
        args.append("--deep")
    args += ["--strict", path]
    return runner.run("CODESIGN_BIN", args, check=False)


def plutil_lint(runner: Runner, path: str) -> Result:
    return runner.run("PLUTIL_BIN", ["-lint", path], check=False)
