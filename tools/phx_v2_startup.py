#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Explicit, supervised, once-per-boot startup for the PhxBringup v2 shell.

The startup contract this tool enforces, in the order the live build-36 acceptance measured:

    identity  -- the PhxBringup service is up, and it is build 34 (stable entry) or build 36 stage "V2",
                 with the pinned UMA geometry and the ABI-1.12 HELLO reply;
    sysctls   -- the HELLO/QUERYINFO client that ran as part of identity also registered the v2 sysctl
                 table (registration is lazy, from the first user client, because a boot-collection kext
                 starts before BSD). For build 36 the startup READ-BACK of debug.phx_wait_timeouts is a
                 required step; build 34 has no v2 sysctls and records the check as not applicable;
    hidpi     -- the display contract is explicit (the `phxfbhires` boot-arg the kernel reads) or an
                 explicitly sealed contract prepared in an EARLIER boot; the old /options-only shape is a
                 stale contract and refuses startup instead of being silently reinterpreted;
    queues    -- compute and gfx are adopted once. Partial adoption, a contract that disappears, or an
                 already-claimed accelerator that cannot report the contract refuses reinitialization;
    pm        -- the GPU PM policy is ready only when the contract's PM bit is set (the kernel sets it only
                 for BOTH adopted queues with a valid DPM range: state==1 AND dpm_min>0 AND
                 dpm_max>dpm_min). Before adoption the measured SMU answered state=1 with DPM 0..0.
                 `--pm-ready` is the probe a PM daemon must gate on; with expect_build 36 it requires the v2
                 contract and never falls back to the legacy DPM-only rule (build 34 keeps that rule), and
                 `--boot-state` tells the daemon whether THIS boot's startup finished, failed or is pending;
    desktop   -- which framebuffer actually owns the panel is read from `ioreg -rc IOFramebuffer -d2`, per
                 instance: the firmware framebuffer (IONDRVFramebuffer) keeps the firmware desktop and this
                 entry may claim NMXAccel under it; PhxAMDFB is the M2 panel whose busy hold the supervised
                 phxboot.sh owns, so this entry fails closed before bring-up (open target panel, released or
                 unreadable hold, or the unsupported M2 window are refused, never claimed);
    claim     -- the accelerator is claimed once per boot, inside the PRE-LOGIN window proven for the
                 observed desktop: on the firmware framebuffer its OWN panel client must be open, the console
                 must be readable and not a logged-in desktop, and the phxboot-off kill switch absent.
                 LaunchOnlyOnce/RunAtLoad are not proof of the window; another display's client is not
                 evidence; an unreadable console or IORegistry is never treated as pre-login, and a window
                 that does not open is refused, not forced.

No new kernel retry is needed for the PM ordering: the existing adoptQueue re-runs setup() after GFX IMU,
and this tool treats a boot where the range never becomes valid as a startup failure instead of claiming.

Safety properties:
  * the journal is written before the first device action, so a crash or a partial failure closes the boot;
    a second invocation in the same boot never re-runs bring-up and never claims again;
  * an already-adopted device (startup bits say so) skips bring-up and goes straight to PM/claim;
  * identity/geometry/ABI/HiDPI checks happen before any write, and a GPU fault bit fails fast;
  * bring-up runs ONLY the audited protected entry: the tool verifies that the packaged full.sh/bringup5.sh
    carry the require-supervision gate, never contain the shutdown-arming or `killall shutdown` code, passes
    PHX34_WATCHDOG_ACK (an owner-private file it creates), and runs the script in its own process group so a
    timeout kills the whole group. The tool itself never calls shutdown or killall;
  * every configured path is validated against ONE install root, so the tool cannot verify one set of tools
    while the scripts execute another from a live/HOME directory;
  * the tool installs nothing, edits no NVRAM/EFI/LaunchDaemons and never reboots; rollback is a reboot.
"""
import argparse
import hashlib
import json
import os
import re
import signal
import stat
import subprocess
import sys
import time
from contextlib import contextmanager
from pathlib import Path

TOOL = "phx-v2-startup/2"
ABI_1_12 = 0xC0001
ADMITTED_BUILDS = (34, 36)
V2_STAGE = "V2"
BUILD34_STAGES = (None, "", "B34", "V1")

# The private root for the audited tools and scripts. It is deliberately NOT the live /Users/Shared/gpu:
# the package stages its own tools whose `~/gpu/...` references resolve inside THIS root (HOME = root), so the
# startup can never verify one set of scripts and execute another.
DEFAULT_ROOT = "/Users/Shared/phx-v2"
LIVE_PHXBOOT_OFF = "/Users/Shared/gpu/phxboot-off"

# The layout tools prove exactly this geometry (mesboot layout prints it back). The startup refuses to act on
# anything else before it opens a client or writes a register.
GEOMETRY = {
    "MC_base": 0x8000000000,
    "physical_base": 0x780000000,
    "VRAM_bytes": 0x100000000,
    "aperture_bytes": 0x10000000,
    "table_physical": 0x782400000,
    "default_physical": 0x782440000,
    "TMR_physical": 0x788000000,
    "system_aperture_high": (0x8000000000 + 0x100000000 - 1) >> 18,
}

# PhxV2Tables.h kStartup*: the additive startup contract the v2 candidate publishes as `phx-startup`.
STARTUP_SERVICE = 1 << 0
STARTUP_COMPUTE_QUEUE = 1 << 1
STARTUP_GFX_QUEUE = 1 << 2
STARTUP_PM = 1 << 3
STARTUP_CLAIMED = 1 << 4
STARTUP_FAULT = 1 << 5
STARTUP_QUEUES = STARTUP_COMPUTE_QUEUE | STARTUP_GFX_QUEUE

# `--boot-state` exit codes for the PM daemon: only 0 may lead to a policy write (and only after --pm-ready).
BOOT_STATE_EXIT = {"ready": 0, "failed": 1, "pending": 2, "running": 2, "unknown": 2,
                   "boot-unknown": 3, "journal-unknown": 2}

ADOPT_COMPUTE = "adopt queue -> kr 0x0"
ADOPT_GFX = "adopt gfx queue -> kr 0x0"

# The protected entry's markers (tools/build34_exact_bootstrap_once.py). A full.sh/bringup5.sh that does not
# carry the supervision gate, or that still carries the shutdown arming / cancellation, is refused before it
# is executed.
PROTECTED_MARKERS = ("PHX34_WATCHDOG_ACK", '[ ! -f "${PHX34_WATCHDOG_ACK:-}" ]')
FORBIDDEN_SCRIPT_TEXT = ("nohup shutdown", "killall shutdown", "shutdown -r")

# The desktop the panel actually shows, from the classes in `ioreg -rc IOFramebuffer -d2`. These are the two
# framebuffer classes the live machine presents; anything else is another display and is never the target.
FRAMEBUFFER_TARGETS = {"phxamdfb": "PhxAMDFB", "firmware": "IONDRVFramebuffer"}
PANEL_CLIENT_CLASS = "IOFramebufferUserClient"
PRELOGIN_CONSOLE_USERS = ("root", "_mbsetupuser", "loginwindow")

# Absolute command paths the adapter executes. The package pins these defaults; the `commands` config key is
# an explicit, root-owned override so the pseudo-environment tests can exercise the REAL entry point (the PM
# daemon runs this tool against fake sysctl/ioreg/stat binaries) without trusting a PATH or the environment.
DEFAULT_COMMANDS = {
    "sysctl": "/usr/sbin/sysctl",
    "ioreg": "/usr/sbin/ioreg",
    "nvram": "/usr/sbin/nvram",
    "stat": "/usr/bin/stat",
    "bash": "/bin/bash",
}


def install_paths(root):
    """The ONE mapping from the install root to every audited tool and script."""
    return {
        "mesboot": root + "/gpu/phxctl/mesboot",
        "phxctl": root + "/gpu/phxctl/phxctl",
        "phx_boot_bringup": root + "/gpu/phxctl/phx_boot_bringup",
        "full_sh": root + "/gpu/full.sh",
        "bringup_sh": root + "/gpu/bringup5.sh",
        "fw_dir": root + "/gpu/fw",
    }


DEFAULTS = {
    "version": 2,
    "install_root": DEFAULT_ROOT,
    "expect_build": None,
    "hidpi": "auto",
    "sealed_contract": None,
    "claim": False,
    "in_kernel_boot": False,
    "journal": "/var/db/phx-v2-startup",
    "mesboot": DEFAULT_ROOT + "/gpu/phxctl/mesboot",
    "phxctl": DEFAULT_ROOT + "/gpu/phxctl/phxctl",
    "full_sh": DEFAULT_ROOT + "/gpu/full.sh",
    "phxboot_off": LIVE_PHXBOOT_OFF,
    "commands": dict(DEFAULT_COMMANDS),
    "poll_s": 0.25,
    "timeouts": {"service_s": 60.0, "sysctl_s": 10.0, "bringup_s": 300.0, "pm_s": 90.0, "claim_s": 20.0},
}
CONFIG_KEYS = set(DEFAULTS)
TIMEOUT_KEYS = set(DEFAULTS["timeouts"])

# Printed by --rollback-dry-run and attached to every failed result. This tool changes no installed state:
# the only rollback that can ever be needed is a reboot (or restoring a staged kext from its EFI backup,
# which this tool never touches).
ROLLBACK_PLAN = {
    "changes_by_tool": [],
    "installs_files": False,
    "writes_nvram_or_efi": False,
    "reboots": False,
    "before_claim": "nothing to undo: the GPU is brought up but unclaimed, NMXAccel stays off, and the next "
                    "cold boot starts clean",
    "after_failed_claim": "the kernel claim is once per boot; do not retry in this boot. Verify the state and "
                          "reboot to start clean",
    "staged_kext": "the staged PhxBringup/PhxAccel candidates are restored from the pinned EFI backup by the "
                   "staging tool, never by this startup",
    "verify_commands": [
        "ioreg -l -n PhxBringup -r | grep -E 'phx-build|phx-stage|phx-startup'",
        "sysctl -n debug.phx_wait_timeouts debug.phx_pm_state debug.phx_pm_dpm_min debug.phx_pm_dpm_max",
        "sysctl -n debug.phx_hang_kills debug.phx_soft_resets",
        "ioreg -rc NMXAccel -d0",
    ],
}


# The exact, reversible dependency Item #77 removes: with selector 128 in the kext, the GPU comes up from the
# kernel, so phxdebug=1 (and with it every arbitrary root MMIO/VRAM/doorbell selector, for the life of the boot)
# no longer has to be present. Pure: this computes the edit and its sealing consequence, it changes nothing.
NO_PHXDEBUG_DEBUG_ARG = "phxdebug=1"


def no_phxdebug_plan(config, boot_args=""):
    tokens = [token for token in boot_args.split() if token != NO_PHXDEBUG_DEBUG_ARG]
    root = config["install_root"]
    paths = install_paths(root)
    tool = paths["phx_boot_bringup"]
    fw_dir = paths["fw_dir"]
    after = " ".join(tokens)
    digest = sha256_text(after)
    sealed = [root + "/startup/startup-config.m2.json",
              root + "/startup/startup-config.trial.json"]
    reseal_commands = [
        "python3 -c \"import json, pathlib; p=pathlib.Path('%s'); d=json.loads(p.read_text()); "
        "d['sealed_contract']['boot_args_sha256']='%s'; p.write_text(json.dumps(d, indent=2)+'\\n')\""
        % (path, digest) for path in sealed
    ]
    return {
        "tool": TOOL,
        "status": "no-phxdebug-plan",
        "selector": 128,
        "fw_stage_selector": 129,
        "selectors": [129, 128],
        "mode": "in-kernel-boot",
        "fw_dir": fw_dir,
        "tool_path": tool,
        "changes_by_tool": [],
        "installs_files": False,
        "writes_nvram_or_efi": False,
        "reboots": False,
        "boot_args_before": boot_args,
        "boot_args_after": after,
        "boot_args_sha256_after": digest,
        "had_debug_arg": NO_PHXDEBUG_DEBUG_ARG in boot_args.split(),
        "sealed_configs": sealed,
        "reseal_commands": reseal_commands,
        "steps": [
            "verify build 36 and that `%s layout` reports geometry_valid=1 hello_build=36" % tool,
            "verify selector 129: `%s fw-status` is readable and `%s stage-fw --fw-dir %s` reports "
            "stage-fw: ok (phase=3(done))" % (tool, tool, fw_dir),
            "verify selector 128: `%s boot` reports state=2(succeeded) after selector 129; the startup runs "
            "stage-fw before boot" % tool,
            "OpenCore: delete exactly the token phxdebug=1 from boot-args; change no other token",
            "boot-args after the edit: %s" % after,
            "reseal: set sealed_contract.boot_args_sha256 to sha256(boot_args_after)=%s in BOTH startup "
            "configs, or startup fails closed" % digest,
            "reseal command (run for each of %s): %s" % (" and ".join(sealed), " ; ".join(reseal_commands)),
            "reboot, then run this tool with --in-kernel-boot (or --in-kernel-fw-stage)",
            "startup runs `%s stage-fw --fw-dir %s`, then `%s boot`, then `%s claim`; it never runs "
            "bringup5.sh, phxctl, mesboot or full.sh" % (tool, fw_dir, tool, tool),
            "verify phx-startup carries QUEUES|PM|CLAIMED and `%s status` reports state 2" % tool,
        ],
        "rollback": "restore the previous boot-args token list (one OpenCore edit, including "
                    "phxdebug=1), reseal sealed_contract.boot_args_sha256 in BOTH startup configs with "
                    "the previous boot-args digest, then reboot; this plan changed no files, NVRAM or EFI",
        "rollback_steps": [
            "OpenCore: restore the previous boot-args value, including the token phxdebug=1",
            "reseal sealed_contract.boot_args_sha256 in both %s to sha256(previous boot-args)"
            % " and ".join(sealed),
            "reboot; no installed file, NVRAM variable or EFI entry was changed by this plan",
        ],
    }

class StartupRefused(RuntimeError):
    """A startup refusal with a stable machine-readable reason."""

    def __init__(self, reason, detail=None):
        super().__init__(reason if detail is None else "%s: %s" % (reason, detail))
        self.reason = reason
        self.detail = detail


def _token(value):
    if not isinstance(value, str) or re.fullmatch(r"[A-Za-z0-9_-]{1,64}", value) is None:
        raise ValueError("invalid boot identity")
    return value


def _absolute(value, name):
    if not isinstance(value, str) or not value or not os.path.isabs(value):
        raise ValueError("startup path %s must be an absolute path" % name)
    if os.path.normpath(value) != value or value == "/":
        raise ValueError("startup path %s must be normalized and not /" % name)
    return value


def sha256_text(value):
    return hashlib.sha256(value.encode("utf-8")).hexdigest()


def normalize_config(value):
    """Validate an explicit startup configuration; there is no implicit live default for an action run."""
    if not isinstance(value, dict):
        raise ValueError("startup configuration must be an object")
    unknown = set(value) - CONFIG_KEYS
    if unknown:
        raise ValueError("unknown startup configuration keys: %s" % ", ".join(sorted(unknown)))
    config = json.loads(json.dumps(DEFAULTS))
    config.update(value)
    if config["version"] != 2:
        raise ValueError("unsupported startup configuration version")
    root = _absolute(config["install_root"], "install_root")
    paths = install_paths(root)
    # The path-consistency contract: the tool verifies exactly the files the scripts will execute.
    for key in ("mesboot", "phxctl", "full_sh"):
        if config[key] != paths[key]:
            raise ValueError("startup path %s must be %s under install_root, not %s"
                             % (key, paths[key], config[key]))
    _absolute(config["journal"], "journal")
    _absolute(config["phxboot_off"], "phxboot_off")
    commands = config["commands"]
    if not isinstance(commands, dict) or not set(commands) <= set(DEFAULT_COMMANDS):
        raise ValueError("commands must be an object naming only %s" % ", ".join(sorted(DEFAULT_COMMANDS)))
    merged = dict(DEFAULT_COMMANDS)
    merged.update(commands)
    for name, command in merged.items():
        _absolute(command, "commands." + name)
    config["commands"] = merged
    if config["expect_build"] not in (None, 34, 36):
        raise ValueError("expect_build must be null, 34 or 36")
    if config["hidpi"] not in ("auto", "explicit", "off"):
        raise ValueError("hidpi must be auto, explicit or off")
    if type(config["claim"]) is not bool:
        raise ValueError("claim must be boolean")
    if type(config["in_kernel_boot"]) is not bool:
        raise ValueError("in_kernel_boot must be boolean")
    if type(config["poll_s"]) not in (int, float) or not 0 < config["poll_s"] <= 5:
        raise ValueError("poll_s must be in (0, 5]")
    timeouts = config["timeouts"]
    if not isinstance(timeouts, dict) or set(timeouts) != TIMEOUT_KEYS:
        raise ValueError("timeouts must name exactly %s" % ", ".join(sorted(TIMEOUT_KEYS)))
    for key, seconds in timeouts.items():
        if type(seconds) not in (int, float) or not 0 < seconds <= 600:
            raise ValueError("timeout %s must be in (0, 600]" % key)
    sealed = config["sealed_contract"]
    if sealed is not None:
        if not isinstance(sealed, dict) or set(sealed) != {"boot_args_sha256", "prepared_boot"}:
            raise ValueError("sealed_contract must carry boot_args_sha256 and prepared_boot")
        if not isinstance(sealed["boot_args_sha256"], str) or \
                re.fullmatch(r"[0-9a-f]{64}", sealed["boot_args_sha256"]) is None:
            raise ValueError("sealed boot-args digest must be 64 lowercase hex characters")
        _token(sealed["prepared_boot"])
    return config


def watchdog_ack_path(config):
    """The owner-private supervision token, inside the journal directory (created by the runner)."""
    return config["journal"] + "/watchdog-ack"


# ---- journal: durable once-per-boot state ---------------------------------------------------------------------------
class BootJournal:
    """Owner-private state directory holding at most one record, keyed by the boot session UUID.

    The first invocation for a boot writes {"outcome": "running"} before any device action. Success and
    failure replace it. Any record for the current boot -- running, failed or started -- closes the boot:
    another invocation reports it instead of re-running bring-up or claiming again. A different boot
    replaces it. I/O follows the repository's startup-recovery journal: no symlinks, owner-only, fsync.
    """

    def __init__(self, directory):
        self.directory = Path(directory)

    @staticmethod
    def _private(info, check_type):
        if (info.st_uid != os.geteuid() or info.st_mode & 0o077 or not check_type(info.st_mode)
                or (stat.S_ISREG(info.st_mode) and info.st_nlink != 1)):
            raise ValueError("unsafe startup journal")

    @contextmanager
    def _locked(self):
        directory = os.open(self.directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            self._private(os.fstat(directory), stat.S_ISDIR)
            lock = os.open("lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK,
                           0o600, dir_fd=directory)
            try:
                self._private(os.fstat(lock), stat.S_ISREG)
                import fcntl
                fcntl.flock(lock, fcntl.LOCK_EX)
                yield directory
            finally:
                os.close(lock)
        finally:
            os.close(directory)

    def _read(self, directory):
        try:
            fd = os.open("state.json", os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
        except FileNotFoundError:
            return None
        with os.fdopen(fd, "rb") as handle:
            self._private(os.fstat(handle.fileno()), stat.S_ISREG)
            blob = handle.read(4097)
        if len(blob) > 4096:
            raise ValueError("oversize startup journal")
        record = json.loads(blob)
        if not isinstance(record, dict) or record.get("tool") != TOOL:
            raise ValueError("invalid startup journal record")
        return record

    @staticmethod
    def _write(directory, record):
        temp = "state.json.tmp"
        # The lock is held: a leftover temp file can only be from a crash inside a previous write.
        try:
            os.unlink(temp, dir_fd=directory)
        except FileNotFoundError:
            pass
        fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=directory)
        try:
            with os.fdopen(fd, "w", encoding="ascii") as handle:
                json.dump(record, handle, sort_keys=True)
                handle.write("\n")
                handle.flush()
                os.fsync(handle.fileno())
            os.replace(temp, "state.json", src_dir_fd=directory, dst_dir_fd=directory)
            os.fsync(directory)
        except BaseException:
            try:
                os.unlink(temp, dir_fd=directory)
            except OSError:
                pass
            raise

    def status(self):
        with self._locked() as directory:
            return self._read(directory)

    def begin(self, boot):
        """Record the attempt; return an existing current-boot record instead of starting another."""
        boot = _token(boot)
        os.makedirs(self.directory, mode=0o700, exist_ok=True)   # the lock check rejects anything not private
        with self._locked() as directory:
            current = self._read(directory)
            if current is not None:
                if current.get("boot") == boot:
                    return current
                if not isinstance(current.get("boot"), str):
                    raise ValueError("invalid startup journal boot")
            self._write(directory, {"tool": TOOL, "boot": boot, "outcome": "running", "phase": "start",
                                    "updated": int(time.time())})
            return None

    def finish(self, boot, outcome, phase, detail=None, extra=None):
        boot = _token(boot)
        with self._locked() as directory:
            current = self._read(directory)
            if current is None or current.get("boot") != boot:
                raise ValueError("startup journal changed under this run")
            record = {"tool": TOOL, "boot": boot, "outcome": outcome, "phase": phase,
                      "updated": int(time.time())}
            if detail is not None:
                record["detail"] = str(detail)[:512]
            if extra:
                record.update(extra)
            self._write(directory, record)


# ---- HiDPI contract classification ----------------------------------------------------------------------------------
def hidpi_state(boot_args, dt_value):
    """Which display contract this boot actually presents.

    `explicit` is the sanctioned new shape (the kernel reads the phxfbhires boot-arg). `options-only` is
    the old shape: /options phxfb-hidpi set without the boot-arg -- the live acceptance proved that shape
    fails its sealed boot-args digest assertion, so it must never be silently treated as a new candidate.
    """
    tokens = boot_args.split() if isinstance(boot_args, str) else []
    hires = "phxfbhires" in tokens
    dt = dt_value == "1"
    if hires and dt:
        return "explicit+options"
    if hires:
        return "explicit"
    if dt:
        return "options-only"
    return "off"


def check_hidpi(state, config, boot, boot_args):
    mode = config["hidpi"]
    sealed = config["sealed_contract"]
    if mode == "off" and state != "off":
        raise StartupRefused("hidpi-unexpected", state)
    if mode == "explicit" and state == "off":
        raise StartupRefused("hidpi-missing-explicit-boot-arg")
    if state == "options-only":
        # The old shape is refused unless the owner intentionally resealed this boot's contract: a
        # `sealed_contract` naming this boot-args digest and the EARLIER boot it was prepared in. The
        # digest and next-boot checks below are the admission test; nothing else admits options-only.
        if not isinstance(boot_args, str) or not boot_args.strip():
            raise StartupRefused("hidpi-input-unreadable",
                                 "boot-args are unreadable while /options phxfb-hidpi is set")
        if sealed is None:
            raise StartupRefused("stale-hidpi-contract",
                                 "/options phxfb-hidpi is set but the phxfbhires boot-arg is absent; "
                                 "reseal the contract for this boot or move to the boot-arg")
    if sealed is not None:
        actual = sha256_text(boot_args if isinstance(boot_args, str) else "")
        if actual != sealed["boot_args_sha256"]:
            raise StartupRefused("hidpi-contract-digest-mismatch",
                                 "boot-args %s != sealed %s" % (actual, sealed["boot_args_sha256"]))
        # Next-trial sealing (the semantics tools/build34_startup_host.py uses): the contract is prepared in
        # `prepared_boot` and applies to a LATER boot. The boot UUID after a reboot cannot be known when the
        # contract is sealed, so equality can never be the test; sealing during THIS boot is what is refused.
        if boot == sealed["prepared_boot"]:
            raise StartupRefused("hidpi-contract-same-boot",
                                 "contract prepared in boot %s: it applies to the next boot" % boot)
    return state


# ---- the desktop the panel actually shows ---------------------------------------------------------------------------
def parse_framebuffer_tree(text):
    """Read `ioreg -rc IOFramebuffer -d2`, attributing each panel client to its own framebuffer instance.

    ioreg prints every matching framebuffer as a root (`+-o .Display_boot <class IONDRVFramebuffer, ...>`) and
    the open clients as children of the instance that owns them. A client on another display's framebuffer
    is therefore never evidence for the target. PhxAMDFB is the M2 panel; IONDRVFramebuffer is the firmware
    desktop. Anything unreadable or classifiable as neither is an unknown observation, not a window.
    """
    empty = {"read_ok": False, "instances": [], "mode": None, "target_class": None,
             "target_present": False, "target_panel_opened": False, "bypass_panel_opened": False}
    if not isinstance(text, str) or not text.strip():
        return empty
    instances = []
    current = None
    for line in text.splitlines():
        marker = line.find("+-o ")
        if marker < 0:
            continue
        node = line[marker + 4:]
        match = re.search(r"<class ([^,>]+)", node)
        if match is None:
            continue
        klass = match.group(1).strip()
        if marker // 2 == 0:
            current = {"name": node.split()[0] if node.split() else "", "class": klass,
                       "panel_opened": False}
            instances.append(current)
        elif current is not None and klass == PANEL_CLIENT_CLASS:
            current["panel_opened"] = True
    mode = None
    if any(instance["class"] == "PhxAMDFB" for instance in instances):
        mode = "phxamdfb"
    elif any(instance["class"] == "IONDRVFramebuffer" for instance in instances):
        mode = "firmware"
    target_class = FRAMEBUFFER_TARGETS.get(mode)
    targets = [instance for instance in instances if instance["class"] == target_class]
    bypass = [instance for instance in instances if instance["class"] != target_class]
    return {"read_ok": True, "instances": instances, "mode": mode, "target_class": target_class,
            "target_present": bool(targets),
            "target_panel_opened": any(instance["panel_opened"] for instance in targets),
            "bypass_panel_opened": any(instance["panel_opened"] for instance in bypass)}


def window_summary(window):
    """The diagnostic fields of one claim-window record (the tree itself stays out of refusal details)."""
    if not isinstance(window, dict):
        return window
    return {key: window.get(key) for key in
            ("mode", "target_class", "target_present", "target_panel_opened", "bypass_panel_opened",
             "hold", "console_user", "console_known", "desktop_busy", "framebuffer_read_ok",
             "kill_switch", "accelerator_present")}


def window_disposition(window):
    """Judge ONE claim-window observation: (state, refusal, timeout_reason).

    `ready` means claim; `refuse` stops at once; `wait` polls again and ends with `timeout_reason`.
    The firmware desktop keeps WindowServer on the firmware framebuffer, so its target panel client being
    open is the approved window. PhxAMDFB is the opposite: WindowServer must NOT have opened that panel
    before the supervised arming, and this candidate never arms or claims it. An unreadable console or
    IORegistry is never pre-login evidence: it stays `wait` and ends as claim-window-unknown.
    """
    if not isinstance(window, dict):
        return "wait", None, "claim-window-unknown"
    if window.get("kill_switch"):
        return "refuse", "phxboot-off", None
    if not window.get("framebuffer_read_ok"):
        return "wait", None, "claim-window-unknown"
    mode = window.get("mode")
    console_known = bool(window.get("console_known"))
    if mode == "phxamdfb":
        if window.get("target_panel_opened"):
            return "refuse", "m2-panel-open", None
        hold = window.get("hold")
        if hold is None:
            return "wait", None, "m2-hold-unknown"
        if hold != 1:
            return "refuse", "m2-hold-released", None
        if not console_known:
            return "wait", None, "claim-window-unknown"
        if window.get("desktop_busy"):
            return "refuse", "claim-window-missed", None
        # The safe M2 window exists, but this delivery does not arm or claim the PhxAMDFB panel: the
        # existing supervised phxboot.sh owns that path. Fail closed here instead of claiming it.
        return "refuse", "m2-supervised-path", None
    if mode == "firmware":
        if not console_known:
            return "wait", None, "claim-window-unknown"
        if window.get("desktop_busy"):
            return "refuse", "claim-window-missed", None
        if window.get("target_present") and window.get("target_panel_opened"):
            return "ready", None, None
        return "wait", None, "claim-window-missed"
    return "wait", None, "claim-window-unknown"


# ---- the startup state machine ---------------------------------------------------------------------------------------
class Startup:
    def __init__(self, config, journal, io, clock=time.monotonic, sleep=time.sleep):
        self.config = config
        self.journal = journal
        self.io = io
        self.clock = clock
        self.sleep = sleep
        self.phase = "journal"
        self.phases = []
        self.early = None
        self.observed = {}

    # -- helpers
    def _step(self, phase, outcome="ok", detail=None):
        self.phase = phase
        entry = {"phase": phase, "outcome": outcome}
        if detail is not None:
            entry["detail"] = str(detail)[:200]
        self.phases.append(entry)

    def _spent(self, started, timeout):
        return self.clock() - started >= timeout

    def _sleep_until(self, started, timeout):
        remaining = timeout - (self.clock() - started)
        if remaining > 0:
            self.sleep(min(self.config["poll_s"], remaining))

    def _poll(self, phase, read, ready, timeout):
        started = self.clock()
        detail = None
        while True:
            try:
                value = read()
                failure = None
            except StartupRefused:
                raise
            except Exception as exc:                       # an unreadable source is retried, then bounded
                value = None
                failure = str(exc)
            if failure is not None:
                detail = failure
            elif value is not None and ready(value):
                return value
            if self._spent(started, timeout):
                raise StartupRefused(phase + "-timeout", detail)
            self._sleep_until(started, timeout)

    def _fault_detail(self):
        try:
            fault = self.io.fault()
        except Exception:
            return None
        if not isinstance(fault, dict) or fault.get("valid") != 1:
            return None
        return {key: fault.get(key) for key in
                ("reason", "queue", "stage", "generation", "seq", "fence", "vmid", "pid", "name", "later_events")}

    def _raise_if_faulted(self, bits):
        if bits is not None and bits & STARTUP_FAULT:
            raise StartupRefused("gpu-fault", self._fault_detail())

    # -- phases
    # `self.phase` names the phase a refusal happened IN, not the last phase that completed: the journal
    # and `--boot-state` must attribute a failure to the step that refused (a missed claim window is a
    # claim failure even though PM was the last successful step).
    def _identity(self):
        self.phase = "service"
        service = self._poll("service", self.io.service, lambda v: isinstance(v, dict),
                             self.config["timeouts"]["service_s"])
        build = service.get("build")
        stage = service.get("stage")
        if build not in ADMITTED_BUILDS:
            raise StartupRefused("build-not-admitted", build)
        if build == 36 and stage != V2_STAGE:
            raise StartupRefused("build36-stage-not-v2", stage)
        if build == 34 and stage not in BUILD34_STAGES:
            raise StartupRefused("build34-stage-unexpected", stage)
        if self.config["expect_build"] is not None and build != self.config["expect_build"]:
            raise StartupRefused("build-not-expected", build)
        for key, expected in GEOMETRY.items():
            if service.get(key) != expected:
                raise StartupRefused("geometry-mismatch", "%s %r != %#x" % (key, service.get(key), expected))
        if service.get("GPU_commands") != 0:
            raise StartupRefused("layout-not-read-only", service.get("GPU_commands"))
        if service.get("hello_build") != build:
            raise StartupRefused("hello-build-mismatch", service.get("hello_build"))
        if service.get("hello_abi") != ABI_1_12:
            raise StartupRefused("abi-mismatch", service.get("hello_abi"))
        self.observed["service"] = {key: service.get(key) for key in
                                    ("build", "stage", "hello_build", "hello_abi")}
        self._step("service", detail="build %s stage %s" % (build, stage))

    def _sysctls(self):
        """The HELLO/QUERYINFO in _identity opened the first user client, which is what registers the table."""
        self.phase = "sysctls"
        if self.observed["service"]["build"] != 36:
            self._step("sysctls", "legacy-not-required")
            return
        started = self.clock()
        timeout = self.config["timeouts"]["sysctl_s"]
        while True:
            value = None
            try:
                value = self.io.sysctl_readback()
            except Exception:
                value = None
            if isinstance(value, int):
                self.observed["sysctl_wait_timeouts"] = value
                self._step("sysctls", "registered", "debug.phx_wait_timeouts=%d" % value)
                return
            if self._spent(started, timeout):
                raise StartupRefused("sysctl-not-registered",
                                     "debug.phx_wait_timeouts absent after HELLO (lazy registration failed)")
            self._sleep_until(started, timeout)

    def _hidpi(self, boot):
        self.phase = "hidpi"
        boot_args = self.io.boot_args()
        state = check_hidpi(hidpi_state(boot_args, self.io.dt_hidpi()), self.config, boot, boot_args)
        self.observed["hidpi"] = state
        self.observed["boot_args_sha256"] = sha256_text(boot_args if isinstance(boot_args, str) else "")
        self._step("hidpi", detail=state)

    def _desktop(self):
        """Fail closed at the candidate entry on the desktop this delivery does not support.

        The real `ioreg -rc IOFramebuffer -d2` tree decides: PhxAMDFB on the panel is the M2 path that the
        existing supervised phxboot.sh arms, so this candidate refuses before bring-up, claim or any PM
        policy. An open target panel is the hard failure; a released or unreadable busy hold is refused too;
        a still-held window with the panel closed is explicitly left to the supervised path. A tree that is
        not readable yet is retried briefly and then left to the claim window, which never treats an unknown
        observation as a window.
        """
        self.phase = "desktop"
        started = self.clock()
        timeout = self.config["timeouts"]["claim_s"]
        while True:
            try:
                window = self.io.claim_window()
            except Exception as exc:
                window = {"error": repr(exc)[:200]}
            if isinstance(window, dict):
                if window.get("kill_switch"):
                    raise StartupRefused("phxboot-off", window_summary(window))
                if window.get("framebuffer_read_ok") and window.get("mode") == "phxamdfb":
                    summary = window_summary(window)
                    if window.get("target_panel_opened"):
                        raise StartupRefused("m2-panel-open", summary)
                    hold = window.get("hold")
                    if hold is None:
                        if self._spent(started, timeout):
                            raise StartupRefused("m2-hold-unknown", summary)
                    elif hold != 1:
                        raise StartupRefused("m2-hold-released", summary)
                    else:
                        raise StartupRefused("m2-supervised-path", summary)
                elif window.get("framebuffer_read_ok") and window.get("mode") == "firmware":
                    self.observed["desktop"] = window_summary(window)
                    self._step("desktop", detail="firmware " + window.get("target_class", ""))
                    return
            if self._spent(started, timeout):
                self.observed["desktop"] = window_summary(window) if isinstance(window, dict) else window
                self._step("desktop", "unknown")
                return
            self._sleep_until(started, timeout)

    def _record_early(self, pm):
        if not isinstance(pm, dict) or self.early is not None:
            return
        if (pm.get("gfx_temp") or 0) > 0 or (pm.get("socket_mw") or 0) > 0:
            self.early = {key: pm.get(key) for key in
                          ("state", "dpm_min", "dpm_max", "gfx_temp", "soc_temp", "socket_mw",
                           "apu_mw", "vdd_mw", "gfxclk")}

    def _pm_before(self):
        """The pre-adoption sample: the measured boot showed state=1 with DPM 0..0 here, and temperature and
        power were already valid. Keep them; they are the evidence that the range, not state, is readiness."""
        try:
            pm = self.io.pm()
        except Exception:
            return None
        self._record_early(pm)
        if not isinstance(pm, dict):
            return None
        return {key: pm.get(key) for key in ("state", "dpm_min", "dpm_max")}

    @staticmethod
    def _pm_ready(pm):
        if not isinstance(pm, dict):
            return False
        lo, hi = pm.get("dpm_min") or 0, pm.get("dpm_max") or 0
        return pm.get("state") == 1 and lo > 0 and hi > lo

    def _queues(self, bits):
        self.phase = "queues"
        if self.config.get("in_kernel_boot", False):
            # Item #77: the kernel owns the bring-up (selector 128). There is no phxdebug and no mesboot here, and
            # the only acceptable answer is the contract's own queue bits -- never "the tool printed something".
            if bits is not None and (bits & STARTUP_QUEUES) == STARTUP_QUEUES:
                self._step("queues", "already-adopted", hex(bits))
                return bits, "contract-bits"
            if bits is None:
                raise StartupRefused("contract-missing-for-in-kernel-boot",
                                     "phx-startup must prove both queues before the kernel boot path runs")
            # Selector 129 first: bounded PSP firmware staging (TOC, TMR, 17 LOAD_IP_FW entries, SMU).
            # Selector 128 then programs MES/KIQ and adopts both queues. Both are root-only, boot-latched,
            # and never depend on the phxdebug boot-arg.
            self._step("queues", "in-kernel-fw-stage")
            staged = self.io.boot_fw_stage()
            if not isinstance(staged, dict) or staged.get("rc") != 0:
                raise StartupRefused("boot-fw-stage-failed",
                                     None if not isinstance(staged, dict) else staged.get("rc"))
            self._step("queues", "in-kernel-bringup")
            result = self.io.boot_bringup()
            if not isinstance(result, dict) or result.get("rc") != 0:
                raise StartupRefused("boot-bringup-failed",
                                     None if not isinstance(result, dict) else result.get("rc"))
            after = self.io.startup_bits()
            if after is None:
                raise StartupRefused("startup-contract-disappeared")
            self._raise_if_faulted(after)
            if (after & STARTUP_QUEUES) != STARTUP_QUEUES:
                raise StartupRefused("queue-adoption-missing", hex(after))
            self.observed["fw_stage"] = {"rc": 0, "mode": "in-kernel"}
            self.observed["bringup"] = {"rc": 0, "mode": "in-kernel"}
            self._step("queues", "adopted", "in-kernel")
            return after, "contract-bits"
        if bits is not None and bits & STARTUP_QUEUES:
            if (bits & STARTUP_QUEUES) != STARTUP_QUEUES:
                # One queue adopted and the other not: re-running bring-up would reinitialize the active ring.
                raise StartupRefused("queue-adoption-partial", hex(bits))
            self._step("queues", "already-adopted", hex(bits))
            return bits, "contract-bits"
        if bits is None:
            # No startup contract property. A claimed accelerator proves a device that is ALREADY driving and
            # cannot report queue readiness: refusing is the only safe answer, never reinitializing it.
            if self.io.claim_present():
                raise StartupRefused("active-device-without-contract",
                                     "an accelerator is already claimed and phx-startup is absent")
            # Legacy path: build 34's stable entry and the accepted build-36 image show adoption only through
            # the same-source tools' output; the journal is their once-per-boot guard.
            self._step("queues", "bringup")
            result = self.io.bringup()
            if not isinstance(result, dict) or result.get("rc") != 0:
                raise StartupRefused("bringup-failed", None if not isinstance(result, dict) else result.get("rc"))
            output = result.get("output") or ""
            if ADOPT_COMPUTE not in output or ADOPT_GFX not in output:
                raise StartupRefused("queue-adoption-missing", "adoption lines absent from bring-up output")
            after = self.io.startup_bits()
            if after is not None:
                self._raise_if_faulted(after)
                if (after & STARTUP_QUEUES) != STARTUP_QUEUES:
                    raise StartupRefused("queue-adoption-missing", hex(after))
            self.observed["bringup"] = {"rc": 0}
            self._step("queues", "adopted", "legacy-tools")
            return after, ("contract-bits" if after is not None else "legacy-tools")
        self._step("queues", "bringup")
        result = self.io.bringup()
        if not isinstance(result, dict) or result.get("rc") != 0:
            raise StartupRefused("bringup-failed", None if not isinstance(result, dict) else result.get("rc"))
        after = self.io.startup_bits()
        if after is None:
            raise StartupRefused("startup-contract-disappeared")
        self._raise_if_faulted(after)
        if (after & STARTUP_QUEUES) != STARTUP_QUEUES:
            raise StartupRefused("queue-adoption-missing", hex(after))
        self.observed["bringup"] = {"rc": 0}
        self._step("queues", "adopted", "contract-bits")
        return after, "contract-bits"

    def _pm(self, bits):
        self.phase = "pm"
        if self.observed["service"]["build"] == 34:
            pm = self.io.pm()                         # advisory only: the stable entry has no v2 PM sysctls
            self._record_early(pm)
            if self._pm_ready(pm):
                self.observed["pm"] = pm
                self._step("pm", "ready", "legacy")
            else:
                self._step("pm", "legacy-not-required")
            return bits
        started = self.clock()
        timeout = self.config["timeouts"]["pm_s"]
        while True:
            pm = self.io.pm()
            self._record_early(pm)
            bits_now = self.io.startup_bits()
            if bits is not None and bits_now is None:
                raise StartupRefused("startup-contract-disappeared")
            self._raise_if_faulted(bits_now)
            if bits_now is not None and (bits_now & STARTUP_QUEUES) != STARTUP_QUEUES:
                raise StartupRefused("queue-adoption-lost", hex(bits_now))
            contract_ready = True if bits_now is None else bool(bits_now & STARTUP_PM)
            if self._pm_ready(pm) and contract_ready:
                self.observed["pm"] = pm
                self._step("pm", "ready", "DPM %s..%s" % (pm.get("dpm_min"), pm.get("dpm_max")))
                return bits_now if bits_now is not None else bits
            if self._spent(started, timeout):
                # state==1 with an empty/invalid DPM range is exactly the pre-adoption condition: the PM
                # policy is NOT ready and claiming would publish an accelerator with no clock policy.
                raise StartupRefused("pm-not-ready", {key: pm.get(key) if isinstance(pm, dict) else None
                                                      for key in ("state", "dpm_min", "dpm_max")})
            self._sleep_until(started, timeout)

    def _claim_window(self):
        """The approved pre-login window for the desktop this boot presents, from evidence only.

        The desktop phase already refused PhxAMDFB; this check is repeated so a mode that appears late
        cannot slip through. On the firmware framebuffer the target's OWN panel client must be open and the
        console readable and pre-login; a client on another framebuffer is not evidence. An unreadable
        console or IORegistry is never treated as pre-login: that wait ends with claim-window-unknown, while
        a proven firmware window whose panel never opens ends with claim-window-missed.
        """
        started = self.clock()
        timeout = self.config["timeouts"]["claim_s"]
        window = None
        timeout_reason = "claim-window-unknown"
        while True:
            try:
                window = self.io.claim_window()
            except Exception as exc:
                window = {"error": repr(exc)[:200]}
            state, reason, wait_reason = window_disposition(window)
            if state == "ready":
                self.observed["claim_window"] = window
                self._step("claim", "window", "pre-login firmware framebuffer panel opened")
                return window
            if state == "refuse":
                raise StartupRefused(reason, window_summary(window))
            timeout_reason = wait_reason or timeout_reason
            if self._spent(started, timeout):
                raise StartupRefused(timeout_reason,
                                     window_summary(window) if isinstance(window, dict) else window)
            self._sleep_until(started, timeout)

    def _claim_visible(self, bits):
        if not self.io.claim_present():
            return False
        if bits is not None:
            bits_now = self.io.startup_bits()
            if bits_now is None:
                raise StartupRefused("startup-contract-disappeared")
            self._raise_if_faulted(bits_now)
            return bool(bits_now & STARTUP_CLAIMED)
        return True

    def _claim(self, bits):
        self.phase = "claim"
        if not self.config["claim"]:
            self._step("claim", "not-requested")
            return "ready-unclaimed", bits
        if bits is not None and bits & STARTUP_CLAIMED:
            self._step("claim", "already-claimed")
        else:
            self._claim_window()
            had_contract = bits is not None
            code = self.io.boot_claim() if self.config.get("in_kernel_boot", False) else self.io.claim()
            if code != 0:
                raise StartupRefused("claim-failed", code)
            if had_contract:
                bits = self.io.startup_bits()
                if bits is None:
                    raise StartupRefused("startup-contract-disappeared")
                self._raise_if_faulted(bits)
            self._step("claim", "requested")
        started = self.clock()
        timeout = self.config["timeouts"]["claim_s"]
        while True:
            if self._claim_visible(bits):
                self._step("claim", "verified")
                return "started", bits
            if self._spent(started, timeout):
                raise StartupRefused("claim-not-visible", "NMXAccel/claimed bit absent")
            self._sleep_until(started, timeout)

    # -- the PM daemon's readiness probes
    def _observed_build(self):
        try:
            reader = getattr(self.io, "build_identity", None)
            build = reader() if callable(reader) else None
        except Exception:
            return None
        return build if build in ADMITTED_BUILDS else None

    def pm_ready(self):
        """The ONLY readiness a PM policy may gate on, strict about the configured build.

        With expect_build 36 the v2 contract is required: both queue bits, the contract PM bit and a valid
        DPM range. The legacy DPM-only rule is kept only for build 34 (the stable entry, which has no v2
        sysctls), and for an unnamed build only when the running build is detected as 34. state==1 alone is
        never ready: that was the measured pre-adoption state. An unidentified or unexpected build is not
        ready either.
        """
        bits = self.io.startup_bits()
        self._raise_if_faulted(bits)
        pm = self.io.pm()
        self._record_early(pm)
        expected = self.config["expect_build"]
        observed = self._observed_build()
        if expected is None:
            expected = observed
        report = {"tool": TOOL, "status": "pm-not-ready", "source": "unknown",
                  "expected_build": expected, "observed_build": observed,
                  "startup_bits": bits, "pm": pm if isinstance(pm, dict) else None}
        if expected not in ADMITTED_BUILDS:
            report["reason"] = "build-unknown"
            return report
        if observed is not None and observed != expected:
            report["reason"] = "build-not-expected"
            return report
        if expected == 36:
            report["source"] = "contract-bits"
            if bits is None:
                report["reason"] = "startup-contract-missing"
            elif (bits & STARTUP_QUEUES) != STARTUP_QUEUES:
                report["reason"] = "queues-not-adopted"
            elif not bits & STARTUP_PM:
                report["reason"] = "pm-bit-absent"
            elif not self._pm_ready(pm):
                report["reason"] = "dpm-not-valid"
            else:
                report["status"] = "pm-ready"
            return report
        report["source"] = "legacy-dpm"
        if self._pm_ready(pm):
            report["status"] = "pm-ready"
        else:
            report["reason"] = "dpm-not-valid"
        return report

    def boot_state(self):
        """The once-per-boot startup state for the PM daemon, keyed by the running boot session.

        ready means started/ready-unclaimed, failed means this boot's startup closed with a failure, pending
        covers a missing/running/other-boot record, and boot-unknown means the boot identity could not be
        read. The daemon may apply GPU PM only on ready, and only after --pm-ready also passes.
        """
        try:
            boot = _token(self.io.boot_session())
        except Exception as exc:
            return {"tool": TOOL, "status": "boot-state", "state": "boot-unknown", "ready": False,
                    "detail": repr(exc)[:300]}
        if not os.path.isdir(self.journal.directory):
            return {"tool": TOOL, "status": "boot-state", "state": "pending", "ready": False,
                    "reason": "no-record", "boot": boot}
        try:
            record = self.journal.status()
        except (OSError, ValueError) as exc:
            return {"tool": TOOL, "status": "boot-state", "state": "journal-unknown", "ready": False,
                    "detail": str(exc)[:300]}
        if record is None:
            return {"tool": TOOL, "status": "boot-state", "state": "pending", "ready": False,
                    "reason": "no-record", "boot": boot}
        if record.get("boot") != boot:
            return {"tool": TOOL, "status": "boot-state", "state": "pending", "ready": False,
                    "reason": "other-boot", "boot": boot}
        outcome = record.get("outcome")
        state = {"started": "ready", "ready-unclaimed": "ready", "failed": "failed",
                 "running": "running"}.get(outcome, "unknown")
        result = {"tool": TOOL, "status": "boot-state", "state": state, "ready": state == "ready",
                  "outcome": outcome, "phase": record.get("phase"), "boot": boot,
                  "updated": record.get("updated")}
        if not result["ready"]:
            result["reason"] = "startup-" + str(state)
            if record.get("detail") is not None:
                result["detail"] = record["detail"]
        return result

    # -- entry points
    def run(self):
        boot = _token(self.io.boot_session())
        prior = self.journal.begin(boot)
        if prior is not None:
            if prior.get("outcome") == "started":
                return self._result("already-started", boot, prior=prior)
            return self._result("closed", boot, reason="previous-attempt-" + str(prior.get("outcome")),
                                prior=prior)
        try:
            self._identity()
            self._sysctls()
            self._hidpi(boot)
            bits = self.io.startup_bits()
            self.observed["startup_bits"] = bits
            # An accelerator claimed in this boot has no action left to take: the desktop gate protects the
            # actions (bring-up/claim), so an already-claimed boot verifies instead of refusing on its state.
            if bits is None or not bits & STARTUP_CLAIMED:
                self._desktop()
            self._raise_if_faulted(bits)
            self.observed["pm_before"] = self._pm_before()
            bits, source = self._queues(bits)
            bits = self._pm(bits)
            status, bits = self._claim(bits)
            self.observed["startup_bits"] = bits
            extra = {"build": self.observed["service"]["build"], "stage": self.observed["service"]["stage"],
                     "source": source, "hidpi": self.observed.get("hidpi"),
                     "pm_early": self.early}
            self.journal.finish(boot, status, self.phase, extra=extra)
            return self._result(status, boot, source=source)
        except StartupRefused as refusal:
            extra = {"build": self.observed.get("service", {}).get("build"),
                     "stage": self.observed.get("service", {}).get("stage"),
                     "hidpi": self.observed.get("hidpi"), "pm_early": self.early}
            self.journal.finish(boot, "failed", self.phase, detail=refusal.detail, extra=extra)
            return self._result("failed", boot, reason=refusal.reason, detail=refusal.detail)
        except Exception as exc:
            self.journal.finish(boot, "failed", self.phase, detail=repr(exc)[:512])
            raise

    def observe(self):
        """Read-only: the same admission checks, no journal, no bring-up, no claim."""
        boot = _token(self.io.boot_session())
        self._identity()
        self._sysctls()
        self._hidpi(boot)
        bits = self.io.startup_bits()
        self._raise_if_faulted(bits)
        pm = self.io.pm()
        self._record_early(pm)
        return self._result("observed", boot,
                            source="contract-bits" if bits is not None else "legacy-tools",
                            extra={"startup_bits": bits, "claimed": bool(self.io.claim_present()),
                                   "pm": pm if isinstance(pm, dict) else None})

    # -- results
    def _result(self, status, boot, source=None, reason=None, detail=None, prior=None, extra=None):
        result = {"tool": TOOL, "status": status, "boot": boot, "phases": self.phases,
                  "observations": self.observed, "pm_early": self.early}
        if source is not None:
            result["source"] = source
        if reason is not None:
            result["reason"] = reason
        if detail is not None:
            result["detail"] = detail
        if prior is not None:
            result["prior"] = prior
        if extra:
            result.update(extra)
        if status == "failed":
            result["rollback"] = ROLLBACK_PLAN
        return result


# ---- live adapter: read-only observation, then the audited protected bring-up ----------------------------------------
class LiveIO:
    """The only class that touches the machine; used by the supervised live entry, never by the tests."""

    def __init__(self, config, runner=subprocess.run):
        self.config = config
        self.runner = runner
        self.commands = config["commands"]

    def _run(self, argv, timeout=20, env=None, stdin=subprocess.DEVNULL):
        return self.runner(argv, stdin=stdin, capture_output=True, timeout=timeout,
                           env=env if env is not None else os.environ.copy())

    def _read(self, argv):
        result = self._run(argv)
        if result.returncode:
            raise RuntimeError("%s exited %d: %s" % (argv[0], result.returncode,
                                                     result.stderr.decode(errors="replace")[-300:]))
        return result.stdout.decode(errors="replace")

    def boot_session(self):
        return self._read([self.commands["sysctl"], "-n", "kern.bootsessionuuid"]).strip()

    @staticmethod
    def _parse_kernel_layout(text):
        lines = [line for line in text.splitlines() if line.strip()]
        if not lines:
            return None
        fields = dict(re.findall(r"([A-Za-z_][A-Za-z0-9_]*)=(0x[0-9a-fA-F]+|\d+)", lines[0]))
        required = ("mc_base", "fb_phys", "fb_bytes", "aperture_bytes", "table_phys",
                    "default_phys", "tmr_phys", "geometry_valid", "hello_abi", "hello_build")
        if any(key not in fields for key in required):
            return None
        return {key: int(value, 0) for key, value in fields.items()}

    def _kernel_service(self):
        """In-kernel identity from phx_boot_bringup layout + ioreg: never invokes mesboot or phxctl."""
        try:
            layout = self._run([self._boot_tool(), "layout"])
        except subprocess.TimeoutExpired:
            return None
        if layout.returncode:
            text = layout.stderr.decode(errors="replace")
            if "not root" in text or "geometry refused" in text or "bad shape" in text:
                raise StartupRefused("identity-refused", text.strip()[-300:])
            return None                                  # not registered yet: the caller keeps polling
        fields = self._parse_kernel_layout(layout.stdout.decode(errors="replace"))
        if fields is None:
            raise StartupRefused("layout-unreadable")
        if fields["geometry_valid"] != 1:
            raise StartupRefused("identity-refused", "geometry_valid=0")
        text = self._ioreg(["-l", "-n", "PhxBringup", "-r"])
        build_match = re.search(r'"phx-build"\s*=\s*(\d+)', text)
        stage_match = re.search(r'"phx-stage"\s*=\s*"([^"]*)"', text) or \
            re.search(r'"phx-stage"\s*=\s*([^\s}]+)', text)
        if build_match is None:
            return None
        build = int(build_match.group(1))
        stage = stage_match.group(1) if stage_match else None
        if build == 36 and stage is None:
            return None
        mc, fb_bytes = fields["mc_base"], fields["fb_bytes"]
        return {
            "MC_base": mc,
            "physical_base": fields["fb_phys"],
            "VRAM_bytes": fb_bytes,
            "aperture_bytes": fields["aperture_bytes"],
            "table_physical": fields["table_phys"],
            "default_physical": fields["default_phys"],
            "TMR_physical": fields["tmr_phys"],
            "system_aperture_high": ((mc + fb_bytes - 1) >> 18) if fb_bytes else 0,
            "GPU_commands": 0,
            "build": build,
            "stage": stage,
            "hello_abi": fields["hello_abi"],
            "hello_build": fields["hello_build"],
        }

    def service(self):
        if self.config.get("in_kernel_boot", False):
            return self._kernel_service()
        try:
            layout = self._run([self.config["mesboot"], "layout"])
            hello = self._run([self.config["phxctl"], "hello"])
        except subprocess.TimeoutExpired:
            return None
        if layout.returncode:
            text = layout.stderr.decode(errors="replace")
            if "admitted builds are 34 and 36" in text or "requires phx-stage" in text or \
                    "valid build-34/build-36 geometry required" in text:
                raise StartupRefused("identity-refused", text.strip()[-300:])
            return None                                  # not registered yet: the caller keeps polling
        record = json.loads(layout.stdout.decode(errors="replace").splitlines()[0])
        if hello.returncode:
            raise StartupRefused("hello-failed", hello.stderr.decode(errors="replace")[-300:])
        match = re.search(r"abi=(0x[0-9a-fA-F]+)\s+build=(\d+)", hello.stdout.decode(errors="replace"))
        if match is None:
            raise StartupRefused("hello-unreadable")
        record["hello_abi"] = int(match.group(1), 16)
        record["hello_build"] = int(match.group(2))
        return record

    def _ioreg(self, argv):
        result = self._run([self.commands["ioreg"]] + argv)
        if result.returncode:
            return ""
        return result.stdout.decode(errors="replace")

    def _ioreg_text(self, argv):
        """None on a failed read: an empty string is an answer, a read failure is not."""
        result = self._run([self.commands["ioreg"]] + argv)
        if result.returncode:
            return None
        return result.stdout.decode(errors="replace")

    def startup_bits(self):
        match = re.search(r'"phx-startup"\s*=\s*(\d+)', self._ioreg(["-l", "-n", "PhxBringup", "-r"]))
        return int(match.group(1)) if match else None

    def build_identity(self):
        match = re.search(r'"phx-build"\s*=\s*(\d+)', self._ioreg(["-l", "-n", "PhxBringup", "-r"]))
        return int(match.group(1)) if match else None

    def fault(self):
        if self.config.get("in_kernel_boot", False):
            return None                                  # no phxctl selector 114 on the in-kernel path
        result = self._run([self.config["phxctl"], "fault"])
        if result.returncode:
            return None
        try:
            return json.loads(result.stdout.decode(errors="replace").splitlines()[0])
        except (ValueError, IndexError):
            return None

    def boot_args(self):
        result = self._run([self.commands["nvram"], "boot-args"])
        if result.returncode:
            return ""
        text = result.stdout.decode(errors="replace")
        return text.split("\t", 1)[1].rstrip("\n") if "\t" in text else ""

    def dt_hidpi(self):
        match = re.search(r'"phxfb-hidpi"\s*=\s*<([0-9a-fA-F]+)>',
                          self._ioreg(["-p", "IODeviceTree", "-n", "options", "-r"]))
        if match is None:
            return None
        raw = bytes.fromhex(match.group(1))
        return raw.decode("ascii", errors="replace") if len(raw) == 1 else None

    def pm(self):
        names = {"phx_pm_state": "state", "phx_pm_dpm_min": "dpm_min", "phx_pm_dpm_max": "dpm_max",
                 "phx_pm_gfx_temp": "gfx_temp", "phx_pm_soc_temp": "soc_temp",
                 "phx_pm_socket_mw": "socket_mw", "phx_pm_apu_mw": "apu_mw",
                 "phx_pm_vdd_mw": "vdd_mw", "phx_pm_gfxclk": "gfxclk"}
        result = self._run([self.commands["sysctl"]] + ["debug." + name for name in names])
        values = {}
        for line in result.stdout.decode(errors="replace").splitlines():
            match = re.match(r"debug\.(\w+):\s*(-?\d+)", line)
            if match and match.group(1) in names:
                values[names[match.group(1)]] = int(match.group(2))
        return values or None

    def sysctl_readback(self):
        """The lazy-registration verification: the v2 table must be readable after the first client."""
        result = self._run([self.commands["sysctl"], "-n", "debug.phx_wait_timeouts"])
        if result.returncode:
            return None
        text = result.stdout.decode(errors="replace").strip()
        return int(text) if re.fullmatch(r"-?\d+", text) else None

    def claim_present(self):
        return "NMXAccel" in self._ioreg(["-rc", "NMXAccel", "-d0"])

    def _hold(self):
        """`debug.phxfb_hold` (1 = PhxAMDFB busy hold active): an integer, or None when unreadable."""
        result = self._run([self.commands["sysctl"], "-n", "debug.phxfb_hold"])
        if result.returncode:
            return None
        text = result.stdout.decode(errors="replace").strip()
        return int(text) if re.fullmatch(r"-?\d+", text) else None

    def claim_window(self):
        """The desktop and pre-login evidence, attributed to the framebuffer that actually owns it.

        The tree comes from `ioreg -rc IOFramebuffer -d2`, so a client on another display's framebuffer is
        never counted for the target. The console user is only pre-login evidence when the read succeeded:
        an empty string from a failed `stat` is NOT a console user. `debug.phxfb_hold` is read only for the
        PhxAMDFB desktop, where the supervised path requires it still held.
        """
        kill_switch = os.path.lexists(self.config["phxboot_off"])
        console = None
        try:
            text = self._read([self.commands["stat"], "-f", "%Su", "/dev/console"]).strip()
            console = text or None
        except Exception:
            console = None
        tree_text = self._ioreg_text(["-rc", "IOFramebuffer", "-d2"])
        tree = parse_framebuffer_tree(tree_text)
        hold = self._hold() if tree["mode"] == "phxamdfb" else None
        return {"kill_switch": kill_switch, "console_user": console,
                "console_known": console is not None,
                "desktop_busy": console is not None and console not in PRELOGIN_CONSOLE_USERS,
                "framebuffer_read_ok": tree["read_ok"], "mode": tree["mode"],
                "target_class": tree["target_class"], "target_present": tree["target_present"],
                "target_panel_opened": tree["target_panel_opened"],
                "bypass_panel_opened": tree["bypass_panel_opened"],
                "instances": tree["instances"], "hold": hold,
                "accelerator_present": self.claim_present()}

    def _require_protected(self):
        """Refuse to execute anything but the audited protected entry (no shutdown arming, no killall)."""
        for path in (self.config["full_sh"], install_paths(self.config["install_root"])["bringup_sh"]):
            try:
                with open(path, "r", encoding="utf-8", errors="replace") as handle:
                    text = handle.read(1 << 20)
            except OSError as exc:
                raise StartupRefused("bringup-script-unreadable", "%s: %s" % (path, exc))
            for marker in PROTECTED_MARKERS:
                if marker not in text:
                    raise StartupRefused("bringup-script-unprotected", "%s lacks %s" % (path, marker))
            for forbidden in FORBIDDEN_SCRIPT_TEXT:
                if forbidden in text:
                    raise StartupRefused("bringup-script-unprotected", "%s still has %r" % (path, forbidden))

    def _watchdog_ack(self):
        """Create/verify the owner-private PHX34_WATCHDOG_ACK token inside the journal directory."""
        directory = self.config["journal"]
        os.makedirs(directory, mode=0o700, exist_ok=True)
        info = os.lstat(directory)
        if info.st_uid != os.geteuid() or info.st_mode & 0o077 or not stat.S_ISDIR(info.st_mode):
            raise StartupRefused("watchdog-ack-unsafe", "journal directory is not owner-private")
        path = watchdog_ack_path(self.config)
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW, 0o600)
        try:
            handle_info = os.fstat(fd)
            if not stat.S_ISREG(handle_info.st_mode) or handle_info.st_nlink != 1 or \
                    handle_info.st_uid != os.geteuid():
                raise StartupRefused("watchdog-ack-unsafe", "supervision token is not a private file")
            os.write(fd, b"phx-v2 supervised\n")
            os.fsync(fd)
        finally:
            os.close(fd)
        return path

    def _run_group(self, argv, timeout, env):
        """Run in its own process group; on timeout kill the GROUP (a child may hold the device open)."""
        process = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, env=env, start_new_session=True)
        try:
            out, err = process.communicate(timeout=timeout)
            rc = process.returncode
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(process.pid), signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                process.kill()
            out, err = process.communicate()
            rc = 124
        return rc, (out or b""), (err or b"")

    def bringup(self):
        """The audited protected full.sh, with the supervision token and no reboot path it could take."""
        self._require_protected()
        ack = self._watchdog_ack()
        env = os.environ.copy()
        env.update({"HOME": self.config["install_root"], "MC": "1", "CS": "1", "ADOPT": "1", "GFX": "1",
                    "AG": "1", "PHX34_WATCHDOG_ACK": ack})
        rc, out, err = self._run_group([self.commands["bash"], self.config["full_sh"], "kiqsched"],
                                       self.config["timeouts"]["bringup_s"], env)
        output = (out + err).decode(errors="replace")[-65536:]
        return {"rc": rc, "output": output, "supervised": True}

    def claim(self):
        """Selector 113 (legacy) or 128 op CLAIM when the kernel owns the bring-up."""
        return self.boot_claim() if self.config["in_kernel_boot"] else self._legacy_claim()

    def _boot_tool(self):
        # Derived from install_root exactly like the other audited tools; no config key so existing configs stay valid.
        return install_paths(self.config["install_root"])["phx_boot_bringup"]

    def boot_fw_stage(self):
        """Selector 129: bounded in-kernel PSP firmware staging from the fixed firmware directory."""
        fw_dir = install_paths(self.config["install_root"])["fw_dir"]
        try:
            result = self._run([self._boot_tool(), "stage-fw", "--fw-dir", fw_dir],
                               timeout=self.config["timeouts"]["bringup_s"])
        except subprocess.TimeoutExpired:
            return {"rc": "timeout"}
        return {"rc": result.returncode,
                "output": result.stdout.decode(errors="replace"),
                "stderr": result.stderr.decode(errors="replace")[-300:]}

    def boot_bringup(self):
        """Selector 128 op BOOTSTRAP: the in-kernel MES/KIQ/GART sequence. Root only, one-shot, no phxdebug."""
        try:
            result = self._run([self._boot_tool(), "boot"],
                               timeout=self.config["timeouts"]["bringup_s"])
        except subprocess.TimeoutExpired:
            return {"rc": "timeout"}
        return {"rc": result.returncode,
                "output": result.stdout.decode(errors="replace"),
                "stderr": result.stderr.decode(errors="replace")[-300:]}

    def boot_claim(self):
        """Selector 128 op CLAIM."""
        result = self._run([self._boot_tool(), "claim"], timeout=20)
        return result.returncode

    def _legacy_claim(self):
        try:
            result = self._run([self.config["mesboot"], "claim"], timeout=30,
                               env=dict(os.environ, HOME=self.config["install_root"]))
        except subprocess.TimeoutExpired:
            return 124
        return result.returncode


def _load_config(path):
    with open(path, "r", encoding="utf-8") as handle:
        return normalize_config(json.load(handle))


def _print(value):
    print(json.dumps(value, sort_keys=True))


def main(argv=None):
    parser = argparse.ArgumentParser(description="explicit supervised PhxBringup v2 startup")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--journal", type=Path)
    parser.add_argument("--observe", action="store_true", help="read-only admission and state, no journal")
    parser.add_argument("--pm-ready", action="store_true",
                        help="read-only PM policy readiness (the build-36 contract or the build-34 DPM rule)")
    parser.add_argument("--boot-state", action="store_true",
                        help="once-per-boot startup state for the PM daemon (0 ready, 1 failed, "
                             "2 pending/running, 3 boot unknown)")
    parser.add_argument("--status", action="store_true", help="print the once-per-boot journal record")
    parser.add_argument("--rollback-dry-run", action="store_true", help="print the rollback plan and exit")
    parser.add_argument("--claim", dest="claim", action="store_true", default=None)
    parser.add_argument("--no-claim", dest="claim", action="store_false")
    parser.add_argument("--in-kernel-boot", dest="in_kernel_boot", action="store_true", default=None,
                        help="bring the queues up with selector 129 firmware staging + selector 128 "
                             "(no phxdebug, no mesboot/full.sh)")
    parser.add_argument("--in-kernel-fw-stage", dest="in_kernel_boot", action="store_true", default=None,
                        help="alias for --in-kernel-boot: selector 129 stage-fw before selector 128 boot")
    parser.add_argument("--legacy-boot", dest="in_kernel_boot", action="store_false",
                        help="keep the mesboot/full.sh path (requires the phxdebug boot-arg)")
    parser.add_argument("--no-phxdebug-plan", action="store_true",
                        help="print the exact boot-args + reseal edit that drops the phxdebug dependency, and exit")
    args = parser.parse_args(argv)

    if args.rollback_dry_run:
        _print({"tool": TOOL, "status": "rollback-dry-run", "rollback": ROLLBACK_PLAN})
        return 0
    if args.status:
        if args.journal is not None:
            directory = args.journal
        elif args.config is not None:
            try:
                directory = Path(_load_config(args.config)["journal"])
            except (OSError, ValueError) as exc:
                _print({"tool": TOOL, "status": "invalid-config", "detail": str(exc)})
                return 2
        else:
            directory = Path(DEFAULTS["journal"])
        try:
            record = BootJournal(directory).status()
        except (OSError, ValueError) as exc:
            _print({"tool": TOOL, "status": "journal", "journal": str(directory), "record": None,
                    "detail": str(exc)})
            return 0
        _print({"tool": TOOL, "status": "journal", "journal": str(directory), "record": record})
        return 0
    if args.config is None:
        parser.error("--config is required for an observe, boot-state or action run")
    try:
        config = _load_config(args.config)
    except (OSError, ValueError) as exc:
        _print({"tool": TOOL, "status": "invalid-config", "detail": str(exc)})
        return 2
    if args.journal is not None:
        config["journal"] = str(args.journal)
    if args.claim is not None:
        config["claim"] = args.claim
    if args.in_kernel_boot is not None:
        config["in_kernel_boot"] = args.in_kernel_boot
    io = LiveIO(config)
    if args.no_phxdebug_plan:
        try:
            boot_args = io.boot_args()
        except Exception:
            boot_args = ""
        _print(no_phxdebug_plan(config, boot_args))
        return 0
    if args.boot_state:
        try:
            report = Startup(config, BootJournal(config["journal"]), io).boot_state()
        except Exception as exc:
            report = {"tool": TOOL, "status": "boot-state", "state": "boot-unknown", "ready": False,
                      "detail": repr(exc)[:300]}
        _print(report)
        return BOOT_STATE_EXIT.get(report["state"], 2)
    if args.pm_ready:
        try:
            report = Startup(config, None, io).pm_ready()
            _print(report)
            return 0 if report["status"] == "pm-ready" else 75
        except StartupRefused as refusal:
            _print({"tool": TOOL, "status": "failed", "reason": refusal.reason, "detail": refusal.detail})
            return 75
        except Exception as exc:
            _print({"tool": TOOL, "status": "failed", "reason": "pm-ready-error", "detail": repr(exc)[:512]})
            return 75
    if args.observe:
        try:
            _print(Startup(config, None, io).observe())
            return 0
        except StartupRefused as refusal:
            _print({"tool": TOOL, "status": "failed", "reason": refusal.reason, "detail": refusal.detail})
            return 75
        except Exception as exc:
            _print({"tool": TOOL, "status": "failed", "reason": "observe-error", "detail": repr(exc)[:512]})
            return 75
    if os.geteuid() != 0:
        _print({"tool": TOOL, "status": "failed", "reason": "root-required"})
        return 77
    try:
        result = Startup(config, BootJournal(config["journal"]), io).run()
    except (OSError, ValueError) as exc:
        _print({"tool": TOOL, "status": "failed", "reason": "journal-error", "detail": str(exc)})
        return 75
    _print(result)
    return {"started": 0, "ready-unclaimed": 0, "already-started": 0}.get(result["status"], 75)


if __name__ == "__main__":
    sys.exit(main())
