# SPDX-License-Identifier: MIT
"""Filesystem model, path mapping and subprocess hooks for the nullarc installer.

Every live path is defined *unrooted* (as it appears on a real Mac) and mapped
through ``--root``.  Tests point ``--root`` at a temporary directory and every
mutating tool at a mock through the documented ``*_BIN`` environment hooks.
"""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import stat
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable, Mapping

# --------------------------------------------------------------------------- #
# Components and canonical paths
# --------------------------------------------------------------------------- #

COMPONENTS = ("nvmtl", "nvrm-conf", "nmtrust-list", "phxaccel", "daemons",
              "phxbringup-efi", "nmtrust-efi")
# Components that are deliberately opt-in for uninstall: they live in EFI and
# the historical uninstaller leaves them there unless explicitly asked.
UNINSTALL_OPT_IN = frozenset({"phxbringup-efi", "nmtrust-efi"})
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
    "nmtrust": "nmtrust-list",
    "nmtrustlist": "nmtrust-list",
    "trust-list": "nmtrust-list",
    "nmtrust-efi": "nmtrust-efi",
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
AIR_NIR = NVMTL_DIR + "/libnullarc_air_nir.dylib"
EXTENSIONS = "/Library/Extensions"
PHXACCEL_KEXT = EXTENSIONS + "/PhxAccel.kext"
# Strict AMFI support.  NMTrust.kext enforces a per-image allow-list read from
# NMTrustList.kext, so the list kext is part of the installed stack: it is a
# kext in /Library/Extensions and therefore an AuxKC member.
NMTRUST_KEXT = EXTENSIONS + "/NMTrust.kext"
NMTRUST_LIST_KEXT = EXTENSIONS + "/NMTrustList.kext"
NMTRUST_EFI_KEXT = "/Volumes/EFI/EFI/OC/Kexts/NMTrust.kext"
AUXKC = "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
LAUNCHDAEMONS = "/Library/LaunchDaemons"
# The live support directory is spelled "NullArc" (APFS is case-insensitive,
# so the historical "Nullarc" spelling resolves on a Mac; tests and any
# case-sensitive host need the exact name).
NULLARC_SUPPORT = "/Library/Application Support/NullArc"
GPU_SHARED = "/Users/Shared/gpu"
PKG_ROOT = "/private/var/db/nullarc-installer"
# Offline copy of PhxGPU for macOS-OTA wipe recovery (see ota.py).
OTA_BACKUP = PKG_ROOT + "/ota-phxgpu"
# Installer state / single-reboot upgrade / OTA / boot-guard records (all
# root-owned and confined to PKG_ROOT; never under /Users/Shared).
INSTALL_LOCK = PKG_ROOT + "/install.lock"
RESTORE_INCOMPLETE = PKG_ROOT + "/restore-incomplete"
BOOT_OK = PKG_ROOT + "/boot-ok"
FAIL_COUNT = PKG_ROOT + "/fail-count"
LASTGOOD_TRIGGER = PKG_ROOT + "/lastgood-trigger"
LASTGOOD_STATE = PKG_ROOT + "/lastgood.conf"
LASTGOOD_RESTORED = PKG_ROOT + "/lastgood-restored.json"
BOOTGUARD_ARMED = PKG_ROOT + "/bootguard.armed"
BOOTGUARD_REBOOTED = PKG_ROOT + "/bootguard-rebooted"
OTA_PENDING = PKG_ROOT + "/ota-pending.json"
OTA_FINISHED = PKG_ROOT + "/ota-finished.json"
PHX_V2_STARTUP_DIR = "/Users/Shared/phx-v2/startup"
APP_PROFILES = NVMTL_DIR + "/app-profiles.conf"
APP_PROFILES_ALIAS = NVMTL_ALIAS + "/app-profiles.conf"
BOOTGUARD_PLIST = LAUNCHDAEMONS + "/local.nullarc.bootguard.plist"
LASTGOOD_PLIST = LAUNCHDAEMONS + "/local.nullarc.lastgood.plist"
OTA_FINISH_PLIST = LAUNCHDAEMONS + "/local.nullarc.ota-finish.plist"
BOOTGUARD_SCRIPT = NULLARC_SUPPORT + "/phx-bootguard.sh"
LASTGOOD_SCRIPT = NULLARC_SUPPORT + "/phx-lastgood.sh"
OTA_FINISH_SCRIPT = NULLARC_SUPPORT + "/phx-ota-finish.sh"
GUARD_DAEMONS = ("local.nullarc.bootguard.plist",
                 "local.nullarc.lastgood.plist",
                 "local.nullarc.ota-finish.plist")
GUARD_SCRIPTS = ("phx-bootguard.sh", "phx-lastgood.sh", "phx-ota-finish.sh")
PHX_OFF = GPU_SHARED + "/phx-off"
KEXTPOLICY_DB = "/var/db/SystemPolicyConfiguration/KextPolicy"

# Daemons that belong to nullarc v0.4.0.  Anything else in
# /Library/LaunchDaemons is never touched, including other nullarc-prefixed
# workstream daemons.
NULLARC_DAEMONS = (
    "local.phxv2startup.plist",
    "local.nullarc.phx-vcn.plist",
    "local.nullarc.phx-zerocopy.plist",
    "local.nullarc.phx-power-tune.plist",
    "local.nullarc.phx-m2-rearm.plist",
)
# v0.4.0 replaced the monolithic phxboot.sh daemon with the v2 startup plus
# four focused runtime daemons.  The legacy plist is audited and safely
# removable, but is never freshly installed.
LEGACY_DAEMONS = ("local.phxboot.plist",)
NULLARC_DAEMON_SCRIPTS = (
    "phx-zerocopy.sh",
    "phx-power-tune.sh",
    "phx-vcn.sh",
    "phx-m2-rearm.sh",
)
# Non-script runtime assets: staged only when the release ships them.
NULLARC_DAEMON_ASSETS = {
    "phx-vcnstage": 0o755,
    "vcn_4_0_2.bin": 0o644,
}
KILL_SWITCHES = (
    GPU_SHARED + "/phx-off",
    GPU_SHARED + "/phxpm-off",
    GPU_SHARED + "/phxzc-off",
    GPU_SHARED + "/phxzc-async-off",
    GPU_SHARED + "/phxvcn-off",
    GPU_SHARED + "/phxvcn-arena-bar0",
    GPU_SHARED + "/phxvcn-gpuvm-off",
    GPU_SHARED + "/phxhwcursor-off",
    GPU_SHARED + "/phxsdma-off",
    GPU_SHARED + "/phxgfxoff-off",
)

NULLARC_BUNDLE_IDS = frozenset({"com.luuumi.PhxAccel", "com.nullarc.NMTrustList",
                                "com.nullarc.NMTrust"})
NULLARC_BUNDLE_PREFIXES = ("org.drip.", "com.luuumi.", "com.nullarc.")


def is_nullarc_bundle_id(bundle_id: str) -> bool:
    return bundle_id in NULLARC_BUNDLE_IDS or bundle_id.startswith(NULLARC_BUNDLE_PREFIXES)


def parse_components(value: str | Iterable[str] | None, *, for_uninstall: bool = False) -> list[str]:
    """Expand ``all`` / comma lists into the canonical ordered component list."""
    if value is None:
        value = "all"
    if isinstance(value, str):
        raw = [p.strip() for p in value.split(",") if p.strip()]
    else:
        # ``--component a,b --component c`` yields ["a,b", "c"]; split each.
        raw = [p.strip() for item in value for p in str(item).split(",") if p.strip()]
    if not raw or "all" in raw:
        selected = list(COMPONENTS)
        if for_uninstall:
            # Removing EFI kexts is deliberately opt-in.
            selected = [c for c in selected if c not in UNINSTALL_OPT_IN]
        return selected
    out: list[str] = []
    for item in raw:
        if item == "all":
            for c in COMPONENTS:
                if for_uninstall and c in UNINSTALL_OPT_IN:
                    continue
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


# renamex_np(2) RENAME_SWAP: atomically exchange two paths on the same volume.
RENAME_SWAP = 0x00000002


def rename_swap(first: str, second: str) -> bool:
    """Atomically exchange ``first`` and ``second`` (macOS ``renamex_np``).

    Returns False (never raises) when the platform or filesystem does not
    support it, so callers fall back to the two-rename sequence.
    """
    if sys.platform != "darwin":
        return False
    try:
        import ctypes
        import ctypes.util
        libc_name = ctypes.util.find_library("c") or "/usr/lib/libSystem.B.dylib"
        libc = ctypes.CDLL(libc_name, use_errno=True)
        renamex_np = libc.renamex_np
    except (OSError, AttributeError):
        return False
    renamex_np.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint]
    renamex_np.restype = ctypes.c_int
    try:
        rc = renamex_np(os.fsencode(first), os.fsencode(second), RENAME_SWAP)
    except (OSError, ValueError):
        return False
    return rc == 0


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
    "OTOOL_BIN": ("otool", "/usr/bin/otool"),
    "NM_BIN": ("nm", "/usr/bin/nm"),
    "CSRUTIL_BIN": ("csrutil", "/usr/bin/csrutil"),
    "DISKUTIL_BIN": ("diskutil", "/usr/sbin/diskutil"),
    "OCVALIDATE_BIN": ("ocvalidate", "/usr/local/bin/ocvalidate"),
    "LAUNCHCTL_BIN": ("launchctl", "/bin/launchctl"),
    "PLUTIL_BIN": ("plutil", "/usr/bin/plutil"),
    "DITTO_BIN": ("ditto", "/usr/bin/ditto"),
    "KEXTSTAT_BIN": ("kextstat", "/usr/sbin/kextstat"),
    "SW_VERS_BIN": ("sw_vers", "/usr/bin/sw_vers"),
    "SHASUM_BIN": ("shasum", "/usr/bin/shasum"),
    "NVRAM_BIN": ("nvram", "/usr/sbin/nvram"),
    "SYSCTL_BIN": ("sysctl", "/usr/sbin/sysctl"),
    "SHUTDOWN_BIN": ("shutdown", "/sbin/shutdown"),
    "IOREG_BIN": ("ioreg", "/usr/sbin/ioreg"),
    "STAT_BIN": ("stat", "/usr/bin/stat"),
    "PGREP_BIN": ("pgrep", "/usr/bin/pgrep"),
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

# csrutil's Custom Configuration subsystem names -> stable snake_case keys.
SIP_SUBSYSTEMS = {
    "apple internal": "apple_internal",
    "kext signing": "kext_signing",
    "filesystem protections": "filesystem_protections",
    "debugging restrictions": "debugging_restrictions",
    "dtrace restrictions": "dtrace_restrictions",
    "nvram protections": "nvram_protections",
    "base system requirements": "base_system_requirements",
    "booter integrity": "booter_integrity",
    "device configuration": "device_configuration",
    "enhanced apple virtualization": "enhanced_apple_virtualization",
    "executable policy": "executable_policy",
}


def parse_csrutil_status(text: str) -> dict[str, Any]:
    """Parse ``csrutil status`` in both legacy and Custom Configuration form.

    Legacy (0x87F): ``System Integrity Protection status: disabled.``
    Custom (0x803/0x843): ``... status: unknown (Custom Configuration)`` plus
    subsystem lines.  A minimal runtime trial is relaxed only when both
    ``Kext Signing`` and ``Filesystem Protections`` are explicitly disabled.
    Any unknown/missing/partial output fails closed.
    """
    raw = text or ""
    lines = raw.splitlines()
    status = "unknown"
    raw_status = ""
    saw_header = False
    subsystems: dict[str, bool | None] = {key: None for key in SIP_SUBSYSTEMS.values()}
    nvram_protections: bool | None = None
    for line in lines:
        stripped = line.strip()
        header = re.match(r"^System Integrity Protection status\s*:\s*(.*?)\s*$",
                          stripped, re.I)
        if header:
            saw_header = True
            raw_status = header.group(1)
            low = raw_status.lower()
            if "custom configuration" in low:
                status = "custom"
            elif re.search(r"\bdisabled\b", low):
                status = "disabled"
            elif re.search(r"\benabled\b", low):
                status = "enabled"
            else:
                status = "unknown"
            continue
        match = re.match(r"^([A-Za-z][A-Za-z0-9 /_-]*?)\s*:\s*(enabled|disabled)\.?\s*$",
                         stripped, re.I)
        if not match:
            continue
        name = re.sub(r"\s+", " ", match.group(1).strip().lower())
        if name in ("configuration", "system integrity protection status"):
            continue
        key = SIP_SUBSYSTEMS.get(name)
        if key is None:
            key = re.sub(r"[^a-z0-9]+", "_", name).strip("_")
        value = match.group(2).lower() == "enabled"
        subsystems[key] = value
        if key == "nvram_protections":
            nvram_protections = value
    kext_ok = subsystems.get("kext_signing") is False
    fs_ok = subsystems.get("filesystem_protections") is False
    relaxed = False
    if saw_header:
        if status == "disabled":
            # Legacy disabled mask disables every subsystem, including both
            # required ones; refuse if output contradicts that.
            relaxed = subsystems.get("kext_signing") is not True and \
                subsystems.get("filesystem_protections") is not True
        elif status == "custom":
            relaxed = kext_ok and fs_ok
    flags: dict[str, bool | None] = {}
    names: dict[str, str | None] = {}
    for key, value in subsystems.items():
        flags[key] = value
        names[key] = None if value is None else ("enabled" if value else "disabled")
    if nvram_protections is None:
        nvram_state = "unknown"
    else:
        nvram_state = "enabled" if nvram_protections else "disabled"
    return {
        "status": status,
        "raw_status": raw_status,
        "relaxed": relaxed,
        "kext_signing": names.get("kext_signing", "unknown") or "unknown",
        "filesystem_protections": names.get("filesystem_protections", "unknown") or "unknown",
        "nvram_protections": nvram_state,
        "nvram_protections_enabled": nvram_protections,
        "flags": flags,
        "subsystems": names,
        "raw": raw.strip(),
    }


def sip_detail(runner: Runner) -> dict[str, Any]:
    result = runner.run("CSRUTIL_BIN", ["status"], check=False)
    text = result.stdout + "\n" + result.stderr
    detail = parse_csrutil_status(text)
    detail["returncode"] = result.returncode
    return detail


def sip_status(runner: Runner) -> str:
    return str(sip_detail(runner)["status"])


def require_sip_relaxed(runner: Runner, operation: str) -> None:
    if runner.dry_run:
        return
    detail = sip_detail(runner)
    if detail["relaxed"]:
        return
    status = detail["status"]
    if status == "enabled":
        raise ToolError("System Integrity Protection is enabled; %s needs it relaxed "
                        "(OpenCore csr-active-config 0x0000087F, 0x00000803, or 0x00000843). "
                        "Refusing to mutate." % operation)
    if status == "custom":
        raise ToolError("System Integrity Protection Custom Configuration is not relaxed "
                        "enough; %s needs both Kext Signing and Filesystem Protections "
                        "disabled (got kext_signing=%s filesystem_protections=%s). "
                        "Refusing to mutate." % (
                            operation, detail["kext_signing"],
                            detail["filesystem_protections"]))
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


def kmutil_create_aux(runner: Runner, root: str, new_kc: str, *, include_phxaccel: bool,
                      extra_bundles: Iterable[str] = ()) -> Result:
    """Build a new AuxKC in ``new_kc`` (never publishes it).

    Strict-AMFI kexts are always passed explicitly with ``--bundle-path``.
    In particular NMTrustList.kext must never be silently stripped from a
    rebuild that keeps PhxAccel: the installed stack would then load a plugin
    whose CDHash the allow-list does not cover.
    """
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
    explicit: list[str] = []
    if include_phxaccel:
        explicit.append(rooted(root, PHXACCEL_KEXT))
    # NMTrust.kext and NMTrustList.kext are part of the strict-AMFI stack and
    # are always preserved when present, whether or not PhxAccel is included.
    for live_path in (NMTRUST_KEXT, NMTRUST_LIST_KEXT):
        explicit.append(rooted(root, live_path))
    for live_path in extra_bundles:
        explicit.append(rooted(root, live_path) if live_path.startswith("/") else live_path)
    seen: set[str] = set()
    for path in explicit:
        if path in seen or not os.path.isdir(path):
            continue
        seen.add(path)
        args += ["--bundle-path", path]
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
