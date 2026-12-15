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
                 instance. In the default `desktop: "auto"` entry the firmware framebuffer
                 (IONDRVFramebuffer) keeps the firmware desktop and this entry may claim NMXAccel under it;
                 PhxAMDFB is the M2 panel whose busy hold the supervised phxboot.sh owns, so `auto` fails
                 closed before bring-up (open target panel, released or unreadable hold, or the unsupported
                 M2 window are refused, never claimed). The explicit `desktop: "m2"` entry instead admits
                 ONLY a PhxAMDFB panel, waits for the AuxKC framebuffer, and after the verified claim
                 performs the audited display arming and releases the GPUWrangler hold itself;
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
  * the M2 takeover is opt-in only (`desktop: "m2"`, build 36, claim true). It refuses the legacy/tools
    branch: the v2 service contract must exist before the first GPU write, and every later step re-reads the
    CURRENT contract (queues, PM, claimed, fault) from the same `ioreg -a` provider as the panel. Before the
    hold release it re-reads the arming sysctls, the copy-path configuration (flip/zero-copy/SSE/VSync/
    flush), the registered+piped head 0, the framebuffer identity and the attributable WindowServer; the
    panel-open proof joins the target framebuffer's IORegistryEntryID to the IOFramebuffer snapshot's user
    clients, and the panel/present waits repeat all of it. It writes only the audited
    arming sysctls, never re-arms the one-shot NVRAM flag and never retries in a boot. Each arming write is
    guarded by a fresh `debug.phxfb_hold`/boot-budget read, and the budget can never exceed 90 s of the
    kernel's 120 s hold.
  * Item #77 in-kernel bring-up (`in_kernel_boot` config key or `--in-kernel-boot`): the QUEUES
    phase runs the kernel's own selector 129 `stage-fw` and then selector 128 `boot` (claim uses
    selector 128 op CLAIM); identity is read from `phx_boot_bringup layout` plus ioreg, faults from
    the kernel's read-only counters, and mesboot/phxctl/full.sh are never executed. It composes with
    the M2 takeover unchanged. `--no-phxdebug-plan` prints the exact boot-args edit and the reseal
    that removes the phxdebug boot-arg dependency, without changing anything.
"""
import argparse
import hashlib
import json
import os
import plistlib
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

# The display-arming writes, in the order the live supervised phxboot.sh proved (2026-10-20/21). They are the
# only sysctls this runner writes, and only in `desktop: "m2"` mode, AFTER the accelerator claim is verified:
# the copy path is off first, then the panel head is registered with the display machine (1), the display-pipe
# capability is published, the head is registered for scanout (3, which also restores MetalPluginName), and the
# AppleGraphicsDeviceControl that reports PhxFB to WindowServer is created (phxagdc). The final two select the
# SSE frame copy and the VBL-tick completion. The GPUWrangler busy hold is released only after all of these
# read back.
M2_ARM_SEQUENCE = (
    ("debug.phxbos_flush", 0),
    ("debug.nvaccel_iop_flip", 0),
    ("debug.phxfb_zerocopy", 0),
    ("debug.nvaccelfb", 1),
    ("debug.nvaccel_iop", 1),
    ("debug.nvaccelfb", 3),
    ("debug.phxagdc", 1),
    ("debug.nvaccel_iop_sse", 1),
    ("debug.nvaccel_iop_vsync", 1),
)
# `debug.phxfb_zerocopy` is registered only by PhxAMDFB builds that carry the DCN zero-copy path (the current
# src/phxaccel tree). The live hardware-verified PhxAccel B20053A6 was built from d182b769, which has the
# native-copy path and never registers that OID: there an "unknown oid" read is the driver stating the feature
# does not exist, so the write is recorded `feature-absent` and skipped. A PRESENT OID must still accept the
# opt-out write and read back 0 -- an absent write target and a write that does not stick are different
# failures and are reported as such. Every other name is mandatory: an unknown OID means the running
# PhxAMDFB/PhxBringup is not the audited pair and fails the arm before the hold is released.
M2_ARM_OPTIONAL = frozenset({"debug.phxfb_zerocopy"})
# After the arm, these must read back before the hold may be released.
M2_ARM_READBACK = ("debug.nvaccelfb", "debug.nvaccel_iop", "debug.phxagdc")

# The single PCI provider this machine's panel and accelerator belong to (1002:1900, little-endian bytes as
# `ioreg -a` reports them). The M2 probe binds every observation to THIS provider rather than to a class count.
M2_TARGET_VENDOR = b"\x02\x10\x00\x00"
M2_TARGET_DEVICE = b"\x00\x19\x00\x00"
# PhxAMDFB::start sets IOFBDependentID = 'PHXF' << 32 | 1 and IOFBDependentIndex = 0 (src/phxaccel/accel/phxfb.cpp).
M2_DEPENDENT_ID = (0x50485846 << 32) | 1
M2_DEPENDENT_INDEX = 0
# `ioreg -a -l -r -d 2 -c IOPCIDevice`: roots are the IOPCIDevices, children are their services (PhxBringup,
# PhxAMDFB, NMXAccel), grandchildren are the panel clients. This is the repository's existing topology
# observation shape (tools/build34_dcn_mapper_observation.py), reused instead of a class-count grep.
M2_TOPOLOGY_QUERY = ("-a", "-l", "-r", "-d", "2", "-c", "IOPCIDevice")
# The panel clients are NOT children of the PhxAMDFB node in the PCI snapshot (`-d 2` stops at the
# framebuffer; `-d 3`/`-d 4` stop returning the target PCI as a plist root at all). `ioreg -a -l -r -d 2 -c
# IOFramebuffer` DOES carry them under each framebuffer root, so the runner joins the two snapshots by
# IORegistryEntryID: the target framebuffer's registry id from the PCI snapshot must name exactly one entry in
# this one, and only THAT entry's IOFramebufferUserClient children are the panel evidence.
M2_PANEL_QUERY = ("-a", "-l", "-r", "-d", "2", "-c", "IOFramebuffer")
M2_MAX_REGISTRY_BYTES = 8 << 20
# Head 0 is PhxAMDFB's own panel (IOFBDependentIndex 0); the global counter also counts other heads.
M2_FRAME_COUNTER = "debug.nvaccel_iop_ok_h0"
M2_GLOBAL_FRAME_COUNTER = "debug.nvaccel_iop_ok"
# PhxAMDFB's kBootHoldSec is 120 s from boot. The runner works from boot time, so it must finish well inside
# that window; 90 s is the largest accepted budget and leaves 30 s of margin for the release and present proof.
M2_KERNEL_HOLD_S = 120.0
M2_HOLD_BUDGET_MAX = 90.0
# The Metal plugin reads this path first and falls back to /Library/Extensions (src/nmplugin allow-list parser).
M2_ALLOW_FALLBACK = "/Library/Extensions/nvmtl-allow.txt"
M2_DIAGNOSTICS = "/Library/Logs/DiagnosticReports"

# Absolute command paths the adapter executes. The package pins these defaults; the `commands` config key is
# an explicit, root-owned override so the pseudo-environment tests can exercise the REAL entry point (the PM
# daemon runs this tool against fake sysctl/ioreg/stat binaries) without trusting a PATH or the environment.
DEFAULT_COMMANDS = {
    "sysctl": "/usr/sbin/sysctl",
    "ioreg": "/usr/sbin/ioreg",
    "nvram": "/usr/sbin/nvram",
    "stat": "/usr/bin/stat",
    "bash": "/bin/bash",
    "pgrep": "/usr/bin/pgrep",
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
    # Item #77: when true the QUEUES phase runs the kernel's own one-shot bring-up (selector 129
    # stage-fw, then selector 128 boot, then selector 128 claim) and never mesboot/full.sh/phxctl.
    "in_kernel_boot": False,
    # `auto` is the accepted entry: the firmware framebuffer is driven and a PhxAMDFB (M2) panel is refused to
    # the existing supervised phxboot.sh. `m2` is the explicitly authorised desktop takeover this branch adds:
    # only a PhxAMDFB panel is admitted, and the runner completes the display arming itself. The default never
    # changes the accepted firmware path.
    "desktop": "auto",
    "journal": "/var/db/phx-v2-startup",
    "mesboot": DEFAULT_ROOT + "/gpu/phxctl/mesboot",
    "phxctl": DEFAULT_ROOT + "/gpu/phxctl/phxctl",
    "full_sh": DEFAULT_ROOT + "/gpu/full.sh",
    "phxboot_off": LIVE_PHXBOOT_OFF,
    "commands": dict(DEFAULT_COMMANDS),
    "poll_s": 0.25,
    "timeouts": {"service_s": 60.0, "sysctl_s": 10.0, "bringup_s": 300.0, "pm_s": 90.0, "claim_s": 20.0},
    # M2 takeover knobs. They are only read when `desktop` is `m2`; `hold_budget_s` is measured from this boot,
    # which is earlier than PhxAMDFB's own 120 s busy hold, so staying inside it always leaves hold time.
    "m2": {
        "presence_s": 60.0,
        "hold_budget_s": 90.0,
        "arm_wait_s": 8.0,
        "panel_wait_s": 20.0,
        "settle_s": 30.0,
        "allow_file": "/Library/GPUBundles/nvmtl-allow.txt",
    },
}
CONFIG_KEYS = set(DEFAULTS)
TIMEOUT_KEYS = set(DEFAULTS["timeouts"])
M2_KEYS = set(DEFAULTS["m2"])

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
    "after_failed_m2": "the hold was NOT released when a release gate failed, but the kernel's 120 s timer "
                       "will release it and WindowServer then opens an unarmed panel (black). Do NOT assume a "
                       "power cycle returns to the firmware desktop: that is true only when phxfb-boot was "
                       "consumed by PhxAMDFB. If it was never consumed (AuxKC load failure, panic, power loss), "
                       "clear it from Recovery with `nvram -d phxfb-boot` or boot once with -phxfboff, read it "
                       "back as absent, then power-cycle. Never re-arm and never retry this boot",
    "staged_kext": "the staged PhxBringup/PhxAccel candidates are restored from the pinned EFI backup by the "
                   "staging tool, never by this startup",
    "verify_commands": [
        "ioreg -l -n PhxBringup -r | grep -E 'phx-build|phx-stage|phx-startup'",
        "sysctl -n debug.phx_wait_timeouts debug.phx_pm_state debug.phx_pm_dpm_min debug.phx_pm_dpm_max",
        "sysctl -n debug.phx_hang_kills debug.phx_soft_resets",
        "sysctl -n debug.nvaccelfb debug.nvaccel_iop debug.phxagdc debug.phxfb_hold "
        "debug.nvaccel_iop_ok_h0 debug.nvaccel_heads_registered debug.nvaccel_heads_piped",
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
    if config["desktop"] not in ("auto", "m2"):
        raise ValueError("desktop must be auto or m2")
    m2 = config["m2"]
    if not isinstance(m2, dict) or set(m2) != M2_KEYS:
        raise ValueError("m2 must name exactly %s" % ", ".join(sorted(M2_KEYS)))
    for key in M2_KEYS - {"allow_file"}:
        if type(m2[key]) not in (int, float):
            raise ValueError("m2.%s must be numeric" % key)
        upper = M2_HOLD_BUDGET_MAX if key == "hold_budget_s" else 600
        if not 0 < m2[key] <= upper:
            raise ValueError("m2.%s must be in (0, %s]" % (key, upper))
    _absolute(m2["allow_file"], "m2.allow_file")
    if config["desktop"] == "m2":
        # The takeover is irreversible in this boot (the claim is once per boot and the display is handed to
        # WindowServer). Refuse a configuration that cannot complete it, rather than a half-run.
        if config["expect_build"] != 36:
            raise ValueError("desktop m2 requires expect_build 36 (the v2 startup contract)")
        if not config["claim"]:
            raise ValueError("desktop m2 requires claim true")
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


def _int_property(entry, key):
    value = entry.get(key)
    return value if type(value) is int else None


def parse_m2_topology(blob):
    """Bind the panel, the accelerator and the startup contract to ONE IOPCIDevice from `ioreg -a`.

    `ioreg -a -l -r -d 2 -c IOPCIDevice` returns every PCI provider as a plist root, its services as direct
    children and their user clients one level deeper. The M2 target is the single PhxAMDFB service of the
    single 1002:1900 provider; the startup bits come from that provider's PhxBringup child, and the display
    machine's NMXAccel is counted on the same provider. A class-count grep cannot distinguish another
    provider's head or a second PCI device, so the runner never uses one for the M2 path. The function is
    pure; `read_ok` false means the snapshot itself is unusable, not that the target is absent.
    """
    result = {"read_ok": False, "error": None, "provider_count": None, "framebuffer_count": None,
              "target_count": None, "provider_id": None, "target_id": None,
              "dependent_id": None, "dependent_index": None, "panel_opened": None,
              "panel_clients": None, "nmxaccel_count": None, "startup_bits": None,
              "build": None, "stage": None, "identity": None}
    if type(blob) is not bytes or len(blob) > M2_MAX_REGISTRY_BYTES:
        result["error"] = "registry-snapshot-invalid"
        return result
    try:
        value = plistlib.loads(blob)
    except Exception:
        result["error"] = "registry-snapshot-unreadable"
        return result
    if type(value) is not list or not all(type(item) is dict for item in value):
        result["error"] = "registry-snapshot-shape"
        return result
    result["read_ok"] = True
    providers = [entry for entry in value if entry.get("IOObjectClass") == "IOPCIDevice"
                 and entry.get("vendor-id") == M2_TARGET_VENDOR
                 and entry.get("device-id") == M2_TARGET_DEVICE]
    result["provider_count"] = len(providers)
    # Count every PhxAMDFB under every provider, not only the target's: a second panel is ambiguous even when
    # it belongs to another provider.
    framebuffers = []
    for provider in value:
        if provider.get("IOObjectClass") != "IOPCIDevice":
            continue
        for child in provider.get("IORegistryEntryChildren") or []:
            if type(child) is dict and child.get("IOObjectClass") == "PhxAMDFB":
                framebuffers.append((provider, child))
    result["framebuffer_count"] = len(framebuffers)
    if len(providers) != 1:
        return result
    provider = providers[0]
    result["provider_id"] = _int_property(provider, "IORegistryEntryID")
    children = [child for child in provider.get("IORegistryEntryChildren") or [] if type(child) is dict]
    bringups = [child for child in children if child.get("IOObjectClass") == "PhxBringup"]
    targets = [child for child in children if child.get("IOObjectClass") == "PhxAMDFB"]
    result["target_count"] = len(targets)
    result["nmxaccel_count"] = sum(1 for child in children if child.get("IOObjectClass") == "NMXAccel")
    if len(bringups) == 1:
        service = bringups[0]
        result["build"] = _int_property(service, "phx-build")
        stage = service.get("phx-stage")
        result["stage"] = stage if isinstance(stage, str) else None
        result["startup_bits"] = _int_property(service, "phx-startup")
    if len(targets) == 1:
        target = targets[0]
        result["target_id"] = _int_property(target, "IORegistryEntryID")
        result["dependent_id"] = _int_property(target, "IOFBDependentID")
        result["dependent_index"] = _int_property(target, "IOFBDependentIndex")
        clients = [child for child in target.get("IORegistryEntryChildren") or []
                   if type(child) is dict and child.get("IOObjectClass") == PANEL_CLIENT_CLASS]
        result["panel_clients"] = len(clients)
        result["panel_opened"] = bool(clients)
        identity = (result["provider_id"], result["target_id"], result["dependent_id"],
                    result["dependent_index"])
        if all(item is not None for item in identity):
            result["identity"] = {"provider": result["provider_id"],
                                  "framebuffer": result["target_id"],
                                  "dependent_id": result["dependent_id"],
                                  "dependent_index": result["dependent_index"]}
    return result


def parse_m2_panels(blob, target_id, expected_class="PhxAMDFB"):
    """Bind the panel clients to the SAME framebuffer registry entry as the PCI snapshot.

    `ioreg -a -l -r -d 2 -c IOFramebuffer` returns every framebuffer as a root and its open
    `IOFramebufferUserClient` children. The PCI snapshot names the target PhxAMDFB by
    `IORegistryEntryID`; this parser finds exactly that entry and counts ONLY its direct
    `IOFramebufferUserClient` children. No id match, more than one match, a different class, or a failed /
    unreadable snapshot is `opened: None` with an error -- never "closed" and never another framebuffer's
    client. Only the counts/ids are returned; the registry tree itself is not retained.
    """
    result = {"read_ok": False, "error": None, "entries": None, "target_id": target_id,
              "matched": 0, "class": None, "clients": None, "opened": None}
    if type(blob) is not bytes or len(blob) > M2_MAX_REGISTRY_BYTES:
        result["error"] = "registry-snapshot-invalid"
        return result
    try:
        value = plistlib.loads(blob)
    except Exception:
        result["error"] = "registry-snapshot-unreadable"
        return result
    if type(value) is not list or not all(type(item) is dict for item in value):
        result["error"] = "registry-snapshot-shape"
        return result
    result["read_ok"] = True
    result["entries"] = len(value)
    if type(target_id) is not int:
        result["error"] = "target-unknown"
        return result
    matches = [entry for entry in value if _int_property(entry, "IORegistryEntryID") == target_id]
    result["matched"] = len(matches)
    if len(matches) != 1:
        result["error"] = "target-not-found" if not matches else "target-duplicate"
        return result
    node = matches[0]
    result["class"] = node.get("IOObjectClass") if isinstance(node.get("IOObjectClass"), str) else None
    if result["class"] != expected_class:
        result["error"] = "target-class-mismatch"
        return result
    children = node.get("IORegistryEntryChildren") or []
    if not isinstance(children, list):
        result["error"] = "panel-clients-shape"
        return result
    clients = [child for child in children if type(child) is dict
               and child.get("IOObjectClass") == PANEL_CLIENT_CLASS]
    result["clients"] = len(clients)
    result["opened"] = bool(clients)
    return result


def allow_list_decision(text, process="WindowServer", armed=False):
    """The Metal plugin's allow-list rule, exactly as its parser reads it (first match decides).

    `src/nmplugin` skips blank/`#` lines and leading spaces/tabs; a `-name` line denies only that exact name
    (and scanning continues); `*` or the exact name allows, unless the line is `!name` and the accelerator is
    not yet armed, in which case the parser BREAKS and the process is denied (a later line cannot rescue it).
    Trailing spaces are significant (`strcmp` on the remainder), so a line is never stripped on the right.
    """
    decision = {"decision": "indeterminate", "line": None, "rule": None, "armed": bool(armed),
                "process": process}
    if not isinstance(text, str):
        return decision
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.rstrip("\r\n")
        probe = line.lstrip(" \t")
        if not probe or probe.startswith("#"):
            continue
        if probe.startswith("-"):
            name = probe[1:].lstrip(" \t")
            if name == process:
                decision.update(decision="deny", line=number, rule=line[:64])
                return decision
            continue
        armed_only = probe.startswith("!")
        name = probe[1:].lstrip(" \t") if armed_only else probe
        if name not in ("*", process):
            continue
        if armed_only and not armed:
            decision.update(decision="armed-only", line=number, rule=line[:64])
            return decision
        decision.update(decision="allow", line=number, rule=line[:64])
        return decision
    decision.update(decision="not-listed")
    return decision


def m2_summary(probe):
    """The diagnostic fields of one M2 probe (no framebuffer tree, no personal data)."""
    if not isinstance(probe, dict):
        return probe
    window = probe.get("window") or {}
    topo = probe.get("topology") or {}
    return {"window": window_summary(window),
            "instances": probe.get("instances"), "headless": probe.get("headless"),
            "heads_published": probe.get("heads_published"),
            "heads_registered": probe.get("heads_registered"), "heads_piped": probe.get("heads_piped"),
            "armed": probe.get("armed"), "iop": probe.get("iop"), "agdc": probe.get("agdc"),
            "frames": probe.get("frames"), "head0_frames": probe.get("head0_frames"),
            "flip": probe.get("flip"), "sse": probe.get("sse"), "vsync": probe.get("vsync"),
            "bos_flush": probe.get("bos_flush"),
            "zerocopy": probe.get("zerocopy"), "zerocopy_state": probe.get("zerocopy_state"),
            "zc_faults": probe.get("zc_faults"),
            "panel": ({key: probe["panel"].get(key) for key in
                       ("read_ok", "error", "entries", "matched", "class", "clients", "opened")}
                      if isinstance(probe.get("panel"), dict) else probe.get("panel")),
            "allow_ready": probe.get("allow_ready"), "allow": probe.get("allow"),
            "nvram_consumed": probe.get("nvram_consumed"),
            "boot_elapsed_s": probe.get("boot_elapsed_s"),
            "window_server": probe.get("window_server"),
            "window_server_pids": probe.get("window_server_pids"),
            "window_server_reports": probe.get("window_server_reports"),
            "topology": {key: topo.get(key) for key in
                         ("read_ok", "provider_count", "framebuffer_count", "target_count", "build",
                          "stage", "startup_bits", "identity", "panel_opened", "nmxaccel_count")}}


def window_disposition(window, allow_m2=False):
    """Judge ONE claim-window observation: (state, refusal, timeout_reason).

    `ready` means claim; `refuse` stops at once; `wait` polls again and ends with `timeout_reason`.
    The firmware desktop keeps WindowServer on the firmware framebuffer, so its target panel client being
    open is the approved window. PhxAMDFB is the opposite: WindowServer must NOT have opened that panel
    before the supervised arming. With `allow_m2` (the explicit `desktop: "m2"` entry) a closed PhxAMDFB
    panel under a held busy window IS the approved window; without it this candidate never arms or claims
    the M2 panel. An unreadable console or IORegistry is never pre-login evidence: it stays `wait` and
    ends as claim-window-unknown.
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
        # The safe M2 window exists. Without explicit M2 authorisation this delivery leaves it to the
        # existing supervised phxboot.sh and fails closed; with it, this is the approved claim window.
        if allow_m2:
            return "ready", None, None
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
        self.m2 = config["desktop"] == "m2"
        self.m2_identity = None
        self.m2_frames_baseline = None
        self.m2_global_baseline = None
        self.m2_window_server_pids = None
        self.m2_reports_baseline = None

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

    def _m2_contract(self, bits, stage, queues=False, pm=False, claimed=False):
        """The explicit M2 entry never accepts the legacy/tools path, and never a stale contract.

        The v2 service bit must be present before the first GPU write; once queues/PM/claim are required,
        every later observation must still carry the CURRENT bits. A missing property is
        `m2-contract-missing`, not the build-34 compatibility branch.
        """
        if bits is None:
            raise StartupRefused("m2-contract-missing", {"stage": stage})
        self._raise_if_faulted(bits)
        if not bits & STARTUP_SERVICE:
            raise StartupRefused("m2-service-bit-absent", {"stage": stage, "bits": hex(bits)})
        if queues and (bits & STARTUP_QUEUES) != STARTUP_QUEUES:
            raise StartupRefused("m2-queues-lost", {"stage": stage, "bits": hex(bits)})
        if pm and not bits & STARTUP_PM:
            raise StartupRefused("m2-pm-lost", {"stage": stage, "bits": hex(bits)})
        if claimed and not bits & STARTUP_CLAIMED:
            raise StartupRefused("m2-claim-lost", {"stage": stage, "bits": hex(bits)})
        return bits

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
        """Classify the desktop the panel actually shows, before bring-up.

        `desktop: "auto"` keeps the accepted rule exactly: the firmware framebuffer is supported, PhxAMDFB is
        the M2 path owned by the supervised phxboot.sh and is refused before bring-up, claim or any PM policy
        (open target panel, released/unknown hold, or the still-held supervised window). `desktop: "m2"` is the
        explicit takeover: only a PhxAMDFB panel is admitted, and it may wait for the AuxKC framebuffer to
        publish (PhxAMDFB loads well after PhxBringup). A boot that never shows PhxAMDFB is refused, never
        silently taken over on the firmware desktop.
        """
        self.phase = "desktop"
        started = self.clock()
        timeout = self.config["m2"]["presence_s"] if self.m2 else self.config["timeouts"]["claim_s"]
        seen_m2 = False
        wait_reason = "m2-not-on-panel"
        while True:
            try:
                window = self.io.claim_window()
            except Exception as exc:
                window = {"error": repr(exc)[:200]}
            if isinstance(window, dict):
                if window.get("kill_switch"):
                    raise StartupRefused("phxboot-off", window_summary(window))
                if window.get("framebuffer_read_ok") and window.get("mode") == "phxamdfb":
                    seen_m2 = True
                    if self.m2:
                        if self._desktop_m2(window):
                            self.observed["desktop"] = window_summary(window)
                            self._step("desktop", detail="phxamdfb " + window.get("target_class", ""))
                            return
                        wait_reason = "m2-hold-unknown"
                    else:
                        summary = window_summary(window)
                        if window.get("target_panel_opened"):
                            raise StartupRefused("m2-panel-open", summary)
                        hold = window.get("hold")
                        if hold is None:
                            wait_reason = "m2-hold-unknown"
                        elif hold != 1:
                            raise StartupRefused("m2-hold-released", summary)
                        else:
                            raise StartupRefused("m2-supervised-path", summary)
                elif window.get("framebuffer_read_ok") and window.get("mode") == "firmware":
                    if not self.m2:
                        self.observed["desktop"] = window_summary(window)
                        self._step("desktop", detail="firmware " + window.get("target_class", ""))
                        return
                    # An explicitly authorised M2 boot may still be waiting for the AuxKC framebuffer: keep
                    # waiting for PhxAMDFB instead of taking the firmware panel over.
                elif window.get("framebuffer_read_ok"):
                    wait_reason = "claim-window-unknown"
            if self._spent(started, timeout):
                self.observed["desktop"] = window_summary(window) if isinstance(window, dict) else window
                if self.m2:
                    raise StartupRefused("m2-not-on-panel" if not seen_m2 else wait_reason,
                                         self.observed["desktop"])
                if seen_m2:
                    # The PhxAMDFB panel was visible but its busy hold stayed unreadable: refuse, never
                    # fall through to bring-up on the M2 panel.
                    raise StartupRefused(wait_reason if wait_reason != "m2-not-on-panel" else "m2-hold-unknown",
                                         self.observed["desktop"])
                self._step("desktop", "unknown")
                return
            self._sleep_until(started, timeout)

    def _desktop_m2(self, window):
        """Judge an explicit-M2 PhxAMDFB observation: True to proceed, False to keep waiting.

        Hard failures refuse at once; a transient unreadable hold or console keeps polling until the desktop
        budget expires. The static preflights (single target instance, allow-list, consumed NVRAM arming) are
        here so the run fails before bring-up.
        """
        summary = window_summary(window)
        instances = [item for item in window.get("instances") or []
                     if item.get("class") == FRAMEBUFFER_TARGETS["phxamdfb"]]
        self.observed["m2_instances"] = len(instances)
        if not window.get("target_present"):
            raise StartupRefused("m2-target-absent", summary)
        if len(instances) != 1:
            raise StartupRefused("m2-target-ambiguous", summary)
        if window.get("target_panel_opened"):
            raise StartupRefused("m2-panel-open", summary)
        hold = window.get("hold")
        if hold is not None and hold != 1:
            raise StartupRefused("m2-hold-released", summary)
        if not window.get("console_known"):
            return False
        if window.get("desktop_busy"):
            raise StartupRefused("claim-window-missed", summary)
        allow = self.io.m2_allow(armed=True)
        if not isinstance(allow, dict) or allow.get("ready") is not True:
            raise StartupRefused("m2-allow-list", {"allow": allow})
        nvram = self.io.m2_nvram_consumed()
        if nvram is not True:
            raise StartupRefused("m2-nvram-not-consumed" if nvram is False else "m2-nvram-unknown",
                                 {"consumed": nvram})
        elapsed = self.io.boot_elapsed_s()
        if isinstance(elapsed, (int, float)) and elapsed >= self.config["m2"]["hold_budget_s"]:
            raise StartupRefused("m2-hold-budget", {"elapsed_s": elapsed})
        if hold is None:
            return False
        return True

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
        if self.m2:
            self._m2_contract(bits, "queues")
        if self.config.get("in_kernel_boot", False):
            # Item #77: the kernel owns the bring-up (selector 128). There is no phxdebug and no mesboot
            # here, and the only acceptable answer is the contract's own queue bits -- never "the tool
            # printed something".
            if bits is not None and bits & STARTUP_QUEUES:
                if (bits & STARTUP_QUEUES) != STARTUP_QUEUES:
                    raise StartupRefused("queue-adoption-partial", hex(bits))
                if self.m2:
                    self._m2_contract(bits, "queues", queues=True)
                self._step("queues", "already-adopted", hex(bits))
                return bits, "contract-bits"
            if bits is None:
                raise StartupRefused("contract-missing-for-in-kernel-boot",
                                     "phx-startup must prove both queues before the kernel boot path runs")
            if self.m2:
                # Bring-up is the first GPU action; do not start it if the PhxAMDFB busy window cannot be
                # completed with it.
                self._m2_budget("pre-bringup")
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
            if self.m2:
                self._m2_contract(after, "queues", queues=True)
            self.observed["fw_stage"] = {"rc": 0, "mode": "in-kernel"}
            self.observed["bringup"] = {"rc": 0, "mode": "in-kernel"}
            self._step("queues", "adopted", "in-kernel")
            return after, "contract-bits"
        if bits is not None and bits & STARTUP_QUEUES:
            if (bits & STARTUP_QUEUES) != STARTUP_QUEUES:
                # One queue adopted and the other not: re-running bring-up would reinitialize the active ring.
                raise StartupRefused("queue-adoption-partial", hex(bits))
            if self.m2:
                self._m2_contract(bits, "queues", queues=True)
            self._step("queues", "already-adopted", hex(bits))
            return bits, "contract-bits"
        if self.m2:
            # Bring-up is the first GPU action; do not start it if the PhxAMDFB busy window cannot be
            # completed with it.
            self._m2_budget("pre-bringup")
        if bits is None:
            if self.m2:
                # Unreachable after the pre-bring-up check; kept so a future refactor cannot fall back.
                raise StartupRefused("m2-contract-missing", "queues")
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
        if self.m2:
            self._m2_contract(after, "queues", queues=True)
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
            if self.m2:
                # Every poll needs the CURRENT contract: a missing property, a lost queue or a fault is a
                # refusal, never a fall-through to the legacy DPM-only rule.
                self._m2_contract(bits_now, "pm", queues=True)
                contract_ready = bool(bits_now & STARTUP_PM)
            else:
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
            state, reason, wait_reason = window_disposition(window, allow_m2=self.m2)
            if state == "ready":
                self.observed["claim_window"] = window
                self._step("claim", "window",
                           "pre-login PhxAMDFB panel closed under the busy hold" if self.m2
                           else "pre-login firmware framebuffer panel opened")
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
        if self.m2:
            self._m2_contract(bits, "claim", queues=True, pm=True)
        if bits is not None and bits & STARTUP_CLAIMED:
            self._step("claim", "already-claimed")
        else:
            self._claim_window()
            # Irreversible action: re-read the whole M2 picture immediately before the once-per-boot claim.
            if self.m2:
                self._m2_gate("pre-claim")
            had_contract = bits is not None
            code = self.io.boot_claim() if self.config.get("in_kernel_boot", False) else self.io.claim()
            if code != 0:
                raise StartupRefused("claim-failed", code)
            if had_contract:
                bits = self.io.startup_bits()
                if bits is None:
                    raise StartupRefused("startup-contract-disappeared")
                self._raise_if_faulted(bits)
                if self.m2:
                    self._m2_contract(bits, "claim", queues=True, pm=True, claimed=True)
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

    # -- explicit M2 (PhxAMDFB) desktop takeover ---------------------------------------------------------------
    def _m2_budget(self, stage):
        """Refuse an M2 action when the boot-relative budget for PhxAMDFB's 120 s hold is gone."""
        elapsed = self.io.boot_elapsed_s()
        if not isinstance(elapsed, (int, float)) or elapsed >= self.config["m2"]["hold_budget_s"]:
            raise StartupRefused("m2-hold-budget", {"stage": stage, "elapsed_s": elapsed})

    def _m2_io_guard(self, at):
        """The per-sysctl guard LiveIO calls between arming writes: hold still held, boot budget not spent."""
        guard = getattr(self.io, "m2_step_guard", None)
        return guard(at) if callable(guard) else None

    @staticmethod
    def _m2_pids(probe):
        pids = probe.get("window_server_pids")
        return pids if isinstance(pids, list) else []

    def _m2_live(self, stage, probe, require_claimed=True):
        """The bound-contract half of one M2 observation, taken fresh at every gate and during both waits.

        The startup bits, the PCI provider, the PhxAMDFB instance, its IOFBDependentID/Index and the
        NMXAccel child all come from the SAME `ioreg -a` snapshot. A missing contract, a fault, a different
        provider/framebuffer, a non-zero dependent index or another head is a refusal, never a success.
        """
        if not isinstance(probe, dict):
            raise StartupRefused("m2-topology-unreadable", None)
        topology = probe.get("topology")
        if not isinstance(topology, dict) or topology.get("read_ok") is not True:
            raise StartupRefused("m2-topology-unreadable", m2_summary(probe))
        providers = topology.get("provider_count")
        if providers != 1:
            raise StartupRefused("m2-provider-absent" if providers == 0 else "m2-provider-ambiguous",
                                 m2_summary(probe))
        framebuffers = topology.get("framebuffer_count")
        if framebuffers != 1:
            raise StartupRefused("m2-target-absent" if framebuffers == 0 else "m2-target-ambiguous",
                                 m2_summary(probe))
        if topology.get("target_count") != 1:
            raise StartupRefused("m2-target-ambiguous", m2_summary(probe))
        if topology.get("build") != 36 or topology.get("stage") != V2_STAGE:
            raise StartupRefused("m2-service-contract",
                                 {"build": topology.get("build"), "stage": topology.get("stage")})
        self._m2_contract(topology.get("startup_bits"), stage, queues=True, pm=True,
                          claimed=require_claimed)
        identity = topology.get("identity")
        if not isinstance(identity, dict):
            raise StartupRefused("m2-identity-unknown", m2_summary(probe))
        if identity.get("dependent_index") != M2_DEPENDENT_INDEX:
            raise StartupRefused("m2-head-not-zero", identity)
        if identity.get("dependent_id") != M2_DEPENDENT_ID:
            raise StartupRefused("m2-identity-unexpected", identity)
        if self.m2_identity is None:
            self.m2_identity = dict(identity)
        elif identity != self.m2_identity:
            raise StartupRefused("m2-identity-changed", {"was": self.m2_identity, "now": identity})
        return topology

    def _m2_arming_evidence(self, probe):
        """The arming read-back must still be the CURRENT state, not the write report from before."""
        armed, iop, agdc = probe.get("armed"), probe.get("iop"), probe.get("agdc")
        registered, piped = probe.get("heads_registered"), probe.get("heads_piped")
        frames = probe.get("head0_frames")
        if not (isinstance(armed, int) and armed >= 1):
            raise StartupRefused("m2-arming-lost", {"armed": armed})
        if iop != 1 or agdc != 1:
            raise StartupRefused("m2-arming-lost", {"iop": iop, "agdc": agdc})
        if not (isinstance(registered, int) and registered & 1):
            raise StartupRefused("m2-head-not-registered", {"registered": registered})
        if not (isinstance(piped, int) and piped & 1):
            raise StartupRefused("m2-head-not-piped", {"piped": piped})
        if not isinstance(frames, int):
            raise StartupRefused("m2-head-counter-unreadable", {"head0_frames": frames})
        # The release must be the audited NATIVE-COPY path, re-read now rather than assumed from m2_arm().
        # `flip` selects scanout out of the surface's own VRAM; the copy path must have it off.
        if probe.get("flip") != 0:
            raise StartupRefused("m2-copy-path-changed", {"flip": probe.get("flip")})
        # Zero copy is either genuinely absent (the live B20053A6/native-copy build) or present AND opted
        # out (0). An unreadable OID is NOT absence: that would hide a re-enabled zero-copy path.
        zc_state, zc = probe.get("zerocopy_state"), probe.get("zerocopy")
        if zc_state == "present":
            if zc != 0:
                raise StartupRefused("m2-zerocopy-not-disabled", {"zerocopy": zc})
        elif zc_state != "absent":
            raise StartupRefused("m2-zerocopy-unreadable", {"state": zc_state, "zerocopy": zc})
        # The copy-path configuration the armed sequence selected; a later change means a different path.
        for key, wanted in (("bos_flush", 0), ("sse", 1), ("vsync", 1)):
            if probe.get(key) != wanted:
                raise StartupRefused("m2-copy-path-changed", {key: probe.get(key), "expected": wanted})

    def _m2_panel_evidence(self, probe, require_open):
        """The panel state of the BOUND PhxAMDFB, joined by IORegistryEntryID.

        Two `ioreg -a` snapshots are used because one depth cannot carry both facts: the PCI snapshot names
        the target framebuffer, the IOFramebuffer snapshot carries that node's user clients. The id must
        name exactly one PhxAMDFB entry and its direct IOFramebufferUserClient children decide open/closed.
        The old `-rc IOFramebuffer` class tree (`window.target_panel_opened`) is NOT used for M2: it does not
        bind the client to the PCI-selected PhxAMDFB instance. Returns True when the required state holds,
        False when a post-release wait should poll again; every unbound/unreadable/contradictory state raises.
        """
        panel = probe.get("panel")
        topology = probe.get("topology") if isinstance(probe.get("topology"), dict) else {}
        if not isinstance(panel, dict) or panel.get("read_ok") is not True:
            raise StartupRefused("m2-panel-unreadable", m2_summary(probe))
        if panel.get("target_id") != topology.get("target_id"):
            raise StartupRefused("m2-panel-unbound", m2_summary(probe))
        if panel.get("matched") != 1 or panel.get("class") != FRAMEBUFFER_TARGETS["phxamdfb"]:
            raise StartupRefused("m2-panel-unbound", m2_summary(probe))
        opened = panel.get("opened")
        if opened is True:
            if not require_open:
                raise StartupRefused("m2-panel-open", m2_summary(probe))
            return True
        if opened is False:
            if require_open:
                return False
            return True
        raise StartupRefused("m2-panel-unreadable", m2_summary(probe))

    def _m2_window(self, stage, probe, panel_open):
        """The window/evidence half of an observation after the hold release (panel/present waits)."""
        window = probe.get("window") or {}
        if window.get("kill_switch"):
            raise StartupRefused("phxboot-off", m2_summary(probe))
        if not window.get("framebuffer_read_ok") or window.get("mode") != "phxamdfb":
            raise StartupRefused("m2-target-disappeared", m2_summary(probe))
        if not window.get("target_present"):
            raise StartupRefused("m2-target-absent", m2_summary(probe))
        if probe.get("instances") != 1:
            raise StartupRefused("m2-target-ambiguous", m2_summary(probe))
        if not self._m2_panel_evidence(probe, require_open=panel_open):
            return False
        hold = window.get("hold")
        if hold is None:
            raise StartupRefused("m2-hold-unknown", m2_summary(probe))
        if hold == 1:
            # The runner released this hold earlier in the run; reading 1 again is not the same state.
            raise StartupRefused("m2-hold-restored", m2_summary(probe))
        if hold != 0:
            raise StartupRefused("m2-hold-unknown", m2_summary(probe))
        if probe.get("headless") == 1:
            raise StartupRefused("m2-headless", m2_summary(probe))
        published = probe.get("heads_published")
        if not (isinstance(published, int) and published & 1):
            raise StartupRefused("m2-head-not-published", m2_summary(probe))
        self._m2_arming_evidence(probe)
        topology = probe.get("topology") or {}
        if topology.get("nmxaccel_count") != 1:
            raise StartupRefused("m2-accelerator-missing", m2_summary(probe))
        allow = probe.get("allow") or {}
        if allow.get("ready") is not True:
            raise StartupRefused("m2-allow-list", {"allow": allow})
        if probe.get("nvram_consumed") is not True:
            raise StartupRefused("m2-nvram-not-consumed" if probe.get("nvram_consumed") is False
                                 else "m2-nvram-unknown", {"consumed": probe.get("nvram_consumed")})
        elapsed = probe.get("boot_elapsed_s")
        if not isinstance(elapsed, (int, float)) or elapsed >= self.config["m2"]["hold_budget_s"]:
            raise StartupRefused("m2-hold-budget", {"elapsed_s": elapsed})
        pids = self._m2_pids(probe)
        baseline_pids = self.m2_window_server_pids or []
        if not pids:
            raise StartupRefused("m2-window-server-absent", m2_summary(probe))
        if not baseline_pids:
            # A WindowServer that only appears after the release is not attributable to this takeover.
            raise StartupRefused("m2-window-server-new", {"now": pids})
        if not set(baseline_pids) & set(pids):
            raise StartupRefused("m2-window-server-restarted", {"before": baseline_pids, "now": pids})
        reports = probe.get("window_server_reports")
        if isinstance(reports, int) and isinstance(self.m2_reports_baseline, int) and \
                reports > self.m2_reports_baseline:
            raise StartupRefused("m2-window-server-reports",
                                 {"before": self.m2_reports_baseline, "now": reports})
        return True

    def _m2_gate(self, stage, probe=None):
        """Re-read the panel, hold, bound identity, fresh contract, fault, arming evidence and budget.

        `stage` is `pre-claim`, `pre-arm` or `pre-release`. Nothing has been written yet at pre-claim/pre-arm;
        pre-release is the last read before the GPUWrangler busy hold is released and is also the arming
        read-back gate: the CURRENT sysctls and the registered/piped head 0 must still be valid, not just the
        report `m2_arm()` returned. Every refusal is terminal for this boot.
        """
        probe = self.io.m2_probe() if probe is None else probe
        if not isinstance(probe, dict):
            raise StartupRefused("m2-topology-unreadable", None)
        require_claimed = stage != "pre-claim"
        self._m2_live(stage, probe, require_claimed=require_claimed)
        window = probe.get("window") or {}
        if window.get("kill_switch"):
            raise StartupRefused("phxboot-off", m2_summary(probe))
        if not window.get("framebuffer_read_ok") or window.get("mode") != "phxamdfb":
            raise StartupRefused("m2-target-disappeared", m2_summary(probe))
        if not window.get("target_present"):
            raise StartupRefused("m2-target-absent", m2_summary(probe))
        if probe.get("instances") != 1:
            raise StartupRefused("m2-target-ambiguous", m2_summary(probe))
        self._m2_panel_evidence(probe, require_open=False)
        hold = window.get("hold")
        if hold is None:
            raise StartupRefused("m2-hold-unknown", m2_summary(probe))
        if hold != 1:
            raise StartupRefused("m2-hold-released", m2_summary(probe))
        if not window.get("console_known"):
            raise StartupRefused("claim-window-unknown", m2_summary(probe))
        if window.get("desktop_busy"):
            raise StartupRefused("claim-window-missed", m2_summary(probe))
        topology = probe.get("topology") or {}
        if probe.get("headless") == 1:
            raise StartupRefused("m2-headless", m2_summary(probe))
        if stage != "pre-claim":
            if topology.get("nmxaccel_count") != 1 or not window.get("accelerator_present"):
                raise StartupRefused("m2-accelerator-missing", m2_summary(probe))
            published = probe.get("heads_published")
            if not (isinstance(published, int) and published & 1):
                raise StartupRefused("m2-head-not-published", m2_summary(probe))
        if stage == "pre-release":
            self._m2_arming_evidence(probe)
            if not self._m2_pids(probe):
                raise StartupRefused("m2-window-server-absent", m2_summary(probe))
            if not isinstance(probe.get("window_server_reports"), int):
                raise StartupRefused("m2-window-server-unknown", m2_summary(probe))
        allow = probe.get("allow") or {}
        if allow.get("ready") is not True:
            raise StartupRefused("m2-allow-list", {"allow": allow})
        if probe.get("nvram_consumed") is not True:
            raise StartupRefused("m2-nvram-not-consumed" if probe.get("nvram_consumed") is False
                                 else "m2-nvram-unknown", {"consumed": probe.get("nvram_consumed")})
        elapsed = probe.get("boot_elapsed_s")
        if not isinstance(elapsed, (int, float)) or elapsed >= self.config["m2"]["hold_budget_s"]:
            raise StartupRefused("m2-hold-budget", {"elapsed_s": elapsed})
        self.observed["m2_" + stage] = m2_summary(probe)
        return probe

    def _m2_wait(self, stage, ready, timeout, reason):
        started = self.clock()
        while True:
            try:
                probe = self.io.m2_probe()
            except Exception as exc:
                probe = {"error": repr(exc)[:200]}
            if isinstance(probe, dict) and ready(probe):
                self.observed["m2_" + stage] = m2_summary(probe)
                return probe
            if self._spent(started, timeout):
                self.observed["m2_" + stage] = m2_summary(probe)
                raise StartupRefused(reason, m2_summary(probe))
            self._sleep_until(started, timeout)

    def _arm_m2(self, bits):
        """Arm the PhxAMDFB panel and hand it to WindowServer, only after the claim is verified.

        Order: fresh contract/pre-arm re-check -> the audited sysctl writes with a hold/budget guard before
        EVERY write and read-back (a child process cannot outlive the 120 s hold) -> fresh pre-release gate
        (current contract/fault/identity, arming read-back, registered+piped head 0, attributable
        WindowServer) -> release the GPUWrangler busy hold -> wait for the target panel with the same fresh
        checks -> require head 0's OWN frame counter to advance and the same WindowServer to stay alive.
        Any failure leaves the journal `failed`; the hold is NOT released on a failed pre-release check.
        """
        self.phase = "arm"
        self._m2_contract(bits, "arm", queues=True, pm=True, claimed=True)
        self._m2_gate("pre-arm")
        report = self.io.m2_arm(guard=self._m2_io_guard)
        self.observed["m2_arm"] = report
        if not isinstance(report, dict) or not report.get("ok"):
            raise StartupRefused("m2-arming-failed", report)
        self._step("arm", "armed", "nvaccelfb=%s phxagdc=%s" %
                   (report.get("readback", {}).get("debug.nvaccelfb"),
                    report.get("readback", {}).get("debug.phxagdc")))
        # Last read before the irreversible release; this is also the arming read-back gate.
        self.phase = "release"
        probe = self._m2_gate("pre-release")
        self.m2_frames_baseline = probe.get("head0_frames")
        self.m2_global_baseline = probe.get("frames")
        self.m2_window_server_pids = list(self._m2_pids(probe))
        self.m2_reports_baseline = probe.get("window_server_reports")
        release = self.io.m2_release(guard=self._m2_io_guard)
        if not isinstance(release, dict) or not release.get("ok"):
            raise StartupRefused("m2-release-failed", release)
        self._step("release", "released")
        self.phase = "panel"

        def panel_ready(probe_now):
            self._m2_live("panel", probe_now, require_claimed=True)
            return self._m2_window("panel", probe_now, panel_open=True)

        self._m2_wait("panel", panel_ready, self.config["m2"]["panel_wait_s"],
                      "m2-panel-not-opened")
        self._step("panel", "opened")
        self.phase = "present"

        def present_ready(probe_now):
            self._m2_live("present", probe_now, require_claimed=True)
            if not self._m2_window("present", probe_now, panel_open=True):
                return False
            head0 = probe_now.get("head0_frames")
            total = probe_now.get("frames")
            if (isinstance(head0, int) and isinstance(self.m2_frames_baseline, int)
                    and head0 > self.m2_frames_baseline):
                return True
            if (isinstance(total, int) and isinstance(self.m2_global_baseline, int)
                    and total > self.m2_global_baseline):
                # Frames advanced on SOME head, but not on head 0 (this panel): another display's traffic is
                # a control, not this takeover's present.
                raise StartupRefused("m2-present-other-head",
                                     {"head0": head0, "head0_baseline": self.m2_frames_baseline,
                                      "global": total, "global_baseline": self.m2_global_baseline})
            return False

        settle = self._m2_wait("present", present_ready, self.config["m2"]["settle_s"],
                               "m2-present-stalled")
        self._step("present", "frames",
                   "head0 %s -> %s" % (self.m2_frames_baseline, settle.get("head0_frames")))
        return bits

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
            # The explicit M2 entry has no legacy compatibility branch: the v2 service contract must exist
            # BEFORE the first GPU write (bring-up), and every later phase re-reads it fresh.
            if self.m2:
                self.phase = "contract"
                self._m2_contract(bits, "pre-bringup")
            # An accelerator claimed in this boot has no action left to take: the desktop gate protects the
            # actions (bring-up/claim), so an already-claimed boot verifies instead of refusing on its state.
            if bits is None or not bits & STARTUP_CLAIMED:
                self._desktop()
            self._raise_if_faulted(bits)
            self.observed["pm_before"] = self._pm_before()
            bits, source = self._queues(bits)
            bits = self._pm(bits)
            status, bits = self._claim(bits)
            if self.m2 and status == "started":
                bits = self._arm_m2(bits)
            self.observed["startup_bits"] = bits
            extra = {"build": self.observed["service"]["build"], "stage": self.observed["service"]["stage"],
                     "source": source, "hidpi": self.observed.get("hidpi"),
                     "pm_early": self.early}
            if self.m2:
                extra["desktop"] = "m2"
                extra["m2"] = self.observed.get("m2_present") or self.observed.get("m2_panel")
            self.journal.finish(boot, status, self.phase, extra=extra)
            return self._result(status, boot, source=source)
        except StartupRefused as refusal:
            extra = {"build": self.observed.get("service", {}).get("build"),
                     "stage": self.observed.get("service", {}).get("stage"),
                     "hidpi": self.observed.get("hidpi"), "pm_early": self.early,
                     "reason": refusal.reason}
            if self.m2:
                extra["desktop"] = "m2"
                extra["m2"] = (self.observed.get("m2_present") or self.observed.get("m2_panel")
                               or self.observed.get("m2_pre-release") or self.observed.get("m2_pre-arm")
                               or self.observed.get("m2_pre-claim"))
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
        extra = {"startup_bits": bits, "claimed": bool(self.io.claim_present()),
                 "pm": pm if isinstance(pm, dict) else None}
        if self.m2:
            try:
                extra["m2"] = m2_summary(self.io.m2_probe())
            except Exception as exc:
                extra["m2"] = {"error": repr(exc)[:200]}
        return self._result("observed", boot,
                            source="contract-bits" if bits is not None else "legacy-tools", extra=extra)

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
        # Set by m2_step_guard: the monotonic instant at which the boot-relative M2 budget is spent. Child
        # timeouts are clamped to what is left, so one hung sysctl/ioreg cannot outlive the hold unnoticed.
        self._m2_deadline = None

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
            return self._kernel_fault()
        result = self._run([self.config["phxctl"], "fault"])
        if result.returncode:
            return None
        try:
            return json.loads(result.stdout.decode(errors="replace").splitlines()[0])
        except (ValueError, IndexError):
            return None

    # The read-only kernel fault counters that mirror phxctl's selector 114 record on the in-kernel path.
    KERNEL_FAULT_COUNTERS = ("phx_uma_vram_faults", "phx_hang_kills", "phx_soft_resets", "phx_pm_errors")

    def _kernel_fault(self):
        """The in-kernel fault record from the kernel's own counters: never invokes `phxctl fault`.

        All four counters at zero is the only healthy state. A non-zero counter, or an unreadable
        counter, is reported with `valid` 1/None so the startup's fault gate can attribute it; the
        individual counts are carried for diagnosis.
        """
        names = self.KERNEL_FAULT_COUNTERS
        result = self._run([self.commands["sysctl"], "-n"] + ["debug." + name for name in names])
        if result.returncode:
            return None
        values = [line.strip() for line in result.stdout.decode(errors="replace").splitlines()
                  if line.strip()]
        if len(values) != len(names):
            return None
        try:
            counts = {name: int(value) for name, value in zip(names, values)}
        except ValueError:
            return None
        if not any(counts.values()):
            return {"valid": 0, "source": "kernel-sysctls", "counters": counts}
        return dict({"valid": 1, "reason": "kernel-fault-counters", "source": "kernel-sysctls",
                     "counters": counts}, **counts)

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

    def _sysctl_int(self, name, timeout=20):
        result = self._run([self.commands["sysctl"], "-n", name], timeout=timeout)
        if result.returncode:
            return None
        text = result.stdout.decode(errors="replace").strip()
        return int(text) if re.fullmatch(r"-?\d+", text) else None

    def _sysctl_many(self, names):
        """One keyed sysctl read for the whole probe; a name the kernel omits falls back to its own read.

        The keyed form (`debug.name: value`) still prints the known OIDs when one name is unknown, so an
        absent diagnostic like `debug.phxfb_zc_faults` does not force a separate subprocess per name.
        """
        result = self._run([self.commands["sysctl"]] + list(names))
        values = {name: None for name in names}
        for line in result.stdout.decode(errors="replace").splitlines():
            match = re.match(r"\s*([A-Za-z0-9_.]+):\s*(-?\d+)\s*$", line)
            if match and match.group(1) in values:
                values[match.group(1)] = int(match.group(2))
        for name, value in values.items():
            if value is None:
                values[name] = self._sysctl_int(name)
        return values

    def _sysctl_probe(self, name, timeout=20):
        """(state, detail) for one arming sysctl: present+value, absent, or unreadable.

        Only the kernel's own "unknown oid" answer counts as ABSENCE. Any other failed read (permission,
        timeout, a garbled value) is `unreadable`, which is never treated as "the feature does not exist":
        the caller must fail closed rather than silently skip a write the live driver expected.
        """
        result = self._run([self.commands["sysctl"], "-n", name], timeout=timeout)
        text = result.stdout.decode(errors="replace").strip()
        if result.returncode == 0:
            if re.fullmatch(r"-?\d+", text):
                return "present", int(text)
            return "unreadable", text[-200:]
        message = result.stderr.decode(errors="replace").strip()
        if re.search(r"unknown oid", message, re.IGNORECASE):
            return "absent", message[-200:]
        return "unreadable", message[-200:] or ("exit %d" % result.returncode)

    def _sysctl_write(self, name, value, timeout=20):
        result = self._run([self.commands["sysctl"], "-w", "%s=%d" % (name, value)], timeout=timeout)
        return result.returncode, result.stderr.decode(errors="replace")[-200:]

    def m2_topology(self):
        """The bound `ioreg -a` snapshot: one provider, its PhxBringup contract, PhxAMDFB and NMXAccel."""
        try:
            result = self._run([self.commands["ioreg"]] + list(M2_TOPOLOGY_QUERY))
        except subprocess.TimeoutExpired:
            return {"read_ok": False, "error": "registry-snapshot-timeout"}
        if result.returncode:
            return {"read_ok": False, "error": "registry-snapshot-failed"}
        return parse_m2_topology(result.stdout)

    def m2_panels(self, target_id):
        """The panel clients of the bound framebuffer, from the IOFramebuffer snapshot joined by entry id."""
        try:
            result = self._run([self.commands["ioreg"]] + list(M2_PANEL_QUERY))
        except subprocess.TimeoutExpired:
            return {"read_ok": False, "error": "registry-snapshot-timeout", "entries": None,
                    "target_id": target_id, "matched": 0, "class": None, "clients": None,
                    "opened": None}
        if result.returncode:
            return {"read_ok": False, "error": "registry-snapshot-failed", "entries": None,
                    "target_id": target_id, "matched": 0, "class": None, "clients": None,
                    "opened": None}
        return parse_m2_panels(result.stdout, target_id)

    def m2_allow(self, armed):
        """The plugin's own allow-list answer for WindowServer at the release-time armed state.

        The plugin reads the GPUBundles file first and falls back to /Library/Extensions. This method reads
        the same two paths and applies `allow_list_decision`; it does not write the file. It cannot prove
        which bundle the running WindowServer loaded (see docs/V2-M2-DESKTOP.md).
        """
        paths = (self.config["m2"]["allow_file"], M2_ALLOW_FALLBACK)
        text = None
        path = paths[0]
        for candidate in paths:
            try:
                with open(candidate, "r", encoding="utf-8", errors="replace") as handle:
                    text = handle.read(1 << 20)
                path = candidate
                break
            except OSError:
                continue
        if text is None:
            return {"ready": None, "path": None, "decision": "indeterminate", "line": None,
                    "rule": None, "armed": bool(armed), "sha256": None}
        decision = allow_list_decision(text, "WindowServer", bool(armed))
        decision.update(path=path, sha256=hashlib.sha256(text.encode("utf-8")).hexdigest())
        decision["ready"] = decision["decision"] == "allow"
        return decision

    def m2_allow_ready(self):
        """Compatibility wrapper: readiness is judged at the release-time armed state."""
        return self.m2_allow(armed=True)["ready"]

    def m2_nvram_consumed(self):
        """The one-shot NVRAM arming must already be consumed by PhxAMDFB's takeBootArming()."""
        result = self._run([self.commands["nvram"], "phxfb-boot"])
        if result.returncode == 1 and b"not found" in result.stderr:
            return True
        if result.returncode == 0:
            return False
        return None

    def boot_elapsed_s(self):
        result = self._run([self.commands["sysctl"], "-n", "kern.boottime"])
        if result.returncode:
            return None
        match = re.search(r"sec\s*=\s*(\d+)", result.stdout.decode(errors="replace"))
        return max(0.0, time.time() - int(match.group(1))) if match else None

    def window_server_alive(self):
        result = self._run([self.commands["pgrep"], "-x", "WindowServer"])
        return result.returncode == 0

    def window_server_pids(self):
        result = self._run([self.commands["pgrep"], "-x", "WindowServer"])
        if result.returncode != 0:
            return []
        return sorted(int(token) for token in result.stdout.decode(errors="replace").split()
                      if token.isdigit())

    def window_server_reports(self):
        """Count WindowServer crash/watchdog reports; only names are read, never their contents."""
        try:
            names = os.listdir(M2_DIAGNOSTICS)
        except OSError:
            return None
        return sum(1 for name in names if name.startswith("WindowServer-") or name.startswith("WindowServer_"))

    def m2_step_guard(self, at):
        """Called before EVERY arming read, write and read-back: hold held and boot budget not spent.

        On success it records the monotonic deadline for the remaining boot budget; the caller clamps every
        child timeout to `_m2_step_timeout()`, so a hung sysctl cannot consume budget unnoticed.
        """
        hold = self._hold()
        elapsed = self.boot_elapsed_s()
        if hold is None:
            return {"reason": "m2-hold-unknown", "at": at}
        if hold != 1:
            return {"reason": "m2-hold-released", "at": at}
        budget = self.config["m2"]["hold_budget_s"]
        if not isinstance(elapsed, (int, float)) or elapsed >= budget:
            return {"reason": "m2-hold-budget", "at": at, "elapsed_s": elapsed}
        self._m2_deadline = time.monotonic() + max(0.0, budget - elapsed)
        return None

    def _m2_step_timeout(self):
        """The timeout for one child: never longer than the remaining boot budget (and never above 20 s)."""
        if self._m2_deadline is None:
            return 20.0
        return max(0.1, min(20.0, self._m2_deadline - time.monotonic()))

    def m2_probe(self):
        """One read-only M2 observation bound to the same provider, framebuffer and head 0.

        The framebuffer tree gives the panel/count, `m2_topology()` gives the PCI provider and the startup
        contract from that provider's PhxBringup child, the sysctls give the head state and head 0's OWN
        frame counter, and the WindowServer witnesses are its pid set and report count (a restarted or newly
        appeared WindowServer is not attributed to this takeover).
        """
        window = self.claim_window()
        topology = self.m2_topology()
        panel = self.m2_panels(topology.get("target_id"))
        names = ("debug.nmxaccel_headless", "debug.nvaccel_heads_published",
                 "debug.nvaccel_heads_registered", "debug.nvaccel_heads_piped",
                 "debug.nvaccelfb", "debug.nvaccel_iop", "debug.phxagdc",
                 "debug.nvaccel_iop_flip", "debug.nvaccel_iop_sse", "debug.nvaccel_iop_vsync",
                 "debug.phxbos_flush", M2_GLOBAL_FRAME_COUNTER, M2_FRAME_COUNTER,
                 "debug.phxfb_zc_faults")
        values = self._sysctl_many(names)
        # The zero-copy OID is a TRI-state, not an int: absent (native-copy build), present, or unreadable.
        # `_sysctl_many` cannot express that, so it is probed on its own; the release gate uses the state.
        zc_state, zc_detail = self._sysctl_probe("debug.phxfb_zerocopy")
        pids = self.window_server_pids()
        allow = self.m2_allow(armed=True)
        instances = [item for item in window.get("instances") or []
                     if item.get("class") == FRAMEBUFFER_TARGETS["phxamdfb"]]
        return {"window": window, "topology": topology, "panel": panel,
                "instances": len(instances),
                "headless": values.get("debug.nmxaccel_headless"),
                "heads_published": values.get("debug.nvaccel_heads_published"),
                "heads_registered": values.get("debug.nvaccel_heads_registered"),
                "heads_piped": values.get("debug.nvaccel_heads_piped"),
                "armed": values.get("debug.nvaccelfb"),
                "iop": values.get("debug.nvaccel_iop"),
                "agdc": values.get("debug.phxagdc"),
                "flip": values.get("debug.nvaccel_iop_flip"),
                "sse": values.get("debug.nvaccel_iop_sse"),
                "vsync": values.get("debug.nvaccel_iop_vsync"),
                "bos_flush": values.get("debug.phxbos_flush"),
                "frames": values.get(M2_GLOBAL_FRAME_COUNTER),
                "head0_frames": values.get(M2_FRAME_COUNTER),
                "zerocopy": zc_detail if zc_state == "present" else None,
                "zerocopy_state": zc_state,
                "zc_faults": values.get("debug.phxfb_zc_faults"),
                "allow": allow, "allow_ready": allow.get("ready"),
                "nvram_consumed": self.m2_nvram_consumed(),
                "boot_elapsed_s": self.boot_elapsed_s(),
                "window_server": bool(pids), "window_server_pids": pids,
                "window_server_reports": self.window_server_reports()}

    def m2_arm(self, guard=None):
        """Write the audited display-arming sysctls in order, then require their read-back.

        Each name is probed before it is written: an OPTIONAL name the running driver never registered
        (`debug.phxfb_zerocopy` on the native-copy B20053A6 build) is recorded `feature-absent` and skipped;
        a mandatory name that is absent, any unreadable probe, a refused write, or a present-but-not-sticking
        opt-out is a failure. `guard` is the runner's fresh hold/budget check and runs before EVERY write and
        read-back: each sysctl may spend its own 20 s subprocess timeout, so the hold is never assumed to
        survive the loop. No timer, reboot or NVRAM write. A failed write, guard or read-back is reported,
        never retried.
        """
        writes = []
        expected = {}
        absent = set()

        def stopped(at):
            if guard is None:
                return None
            stop = guard(at)
            if stop is None:
                return None
            return {"ok": False, "reason": "guard", "at": at, "guard": stop, "writes": writes}

        for name, value in M2_ARM_SEQUENCE:
            failure = stopped(name)
            if failure is not None:
                return failure
            # The probe is a child too; clamp it to the remaining boot budget.
            state, detail = self._sysctl_probe(name, timeout=self._m2_step_timeout())
            if state == "absent":
                if name in M2_ARM_OPTIONAL:
                    absent.add(name)
                    writes.append({"name": name, "value": value, "skipped": "feature-absent",
                                   "detail": detail})
                    continue
                return {"ok": False, "reason": "feature-missing", "at": name, "error": detail,
                        "writes": writes}
            if state != "present":
                return {"ok": False, "reason": "probe-failed", "at": name, "error": detail,
                        "writes": writes}
            # The probe may itself have spent the budget; re-check IMMEDIATELY before the write.
            failure = stopped(name)
            if failure is not None:
                return failure
            rc, error = self._sysctl_write(name, value, timeout=self._m2_step_timeout())
            writes.append({"name": name, "value": value, "rc": rc})
            if rc != 0:
                return {"ok": False, "reason": "write-failed", "at": name, "error": error, "writes": writes}
            expected[name] = value
        started = time.monotonic()
        timeout = self.config["m2"]["arm_wait_s"]
        read_names = list(dict.fromkeys(list(M2_ARM_READBACK) + list(expected)))
        read_names.append("debug.nvaccel_heads_registered")
        while True:
            readback = {}
            for read_name in read_names:
                failure = stopped("readback:" + read_name)
                if failure is not None:
                    return failure
                readback[read_name] = self._sysctl_int(read_name,
                                                       timeout=self._m2_step_timeout())
            heads = readback.get("debug.nvaccel_heads_registered")
            # `debug.nvaccelfb` reads the driver's armed flag (0/1), not the last value written (1 then 3).
            mismatched = [name for name, value in expected.items()
                          if not (isinstance(readback.get(name), int)
                                  and (readback[name] >= 1 if name == "debug.nvaccelfb"
                                       else readback[name] == value))]
            if (not mismatched and readback.get("debug.nvaccel_iop") == 1
                    and readback.get("debug.phxagdc") == 1
                    and isinstance(heads, int) and heads & 1):
                # The arm is reported ready only while the hold and budget still hold right now.
                failure = stopped("readback:complete")
                if failure is not None:
                    return failure
                return {"ok": True, "writes": writes, "readback": readback,
                        "features": {name: ("absent" if name in absent else "present")
                                     for name, _ in M2_ARM_SEQUENCE}}
            if time.monotonic() - started >= timeout:
                return {"ok": False, "reason": "readback", "writes": writes, "readback": readback,
                        "mismatched": mismatched}
            remaining = (self._m2_deadline - time.monotonic()
                         if self._m2_deadline is not None else self.config["poll_s"])
            time.sleep(max(0.0, min(self.config["poll_s"], remaining)))

    def m2_release(self, guard=None):
        """Release the GPUWrangler busy hold and require it read back released."""
        if guard is not None:
            stop = guard("release")
            if stop is not None:
                return {"ok": False, "reason": "guard", "guard": stop}
        rc, error = self._sysctl_write("debug.phxfb_hold", 0)
        if rc != 0:
            return {"ok": False, "reason": "write-failed", "error": error}
        started = time.monotonic()
        timeout = self.config["m2"]["arm_wait_s"]
        while True:
            hold = self._sysctl_int("debug.phxfb_hold")
            if hold == 0:
                return {"ok": True, "hold": hold}
            if time.monotonic() - started >= timeout:
                return {"ok": False, "reason": "readback", "hold": hold}
            time.sleep(self.config["poll_s"])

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

    def _boot_tool(self):
        # Derived from install_root exactly like the other audited tools; no config key so existing configs
        # stay valid.
        return install_paths(self.config["install_root"])["phx_boot_bringup"]

    def boot_fw_stage(self):
        """Selector 129: bounded in-kernel PSP firmware staging from the fixed firmware directory.

        The owner-private supervision token is still created first, so the once-per-boot reservation
        contract (and the journal's refusal to re-run a closed boot) is identical to the legacy path;
        the kernel's own kIOReturnExclusiveAccess latch is the second guard on selectors 128/129.
        """
        self._watchdog_ack()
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

    def bringup(self):
        """The audited protected full.sh, with the supervision token and no reboot path it could take.

        On the in-kernel path (Item #77) there is no full.sh at all: selector 129 stage-fw runs first,
        then selector 128 boot, and a failure of either is returned as its own rc.
        """
        if self.config.get("in_kernel_boot", False):
            staged = self.boot_fw_stage()
            if staged.get("rc") != 0:
                return {"rc": staged.get("rc"), "output": staged.get("output", ""),
                        "stderr": staged.get("stderr", ""), "mode": "in-kernel"}
            boot = self.boot_bringup()
            boot["mode"] = "in-kernel"
            return boot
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
        """Selector 128 op CLAIM when the kernel owns the bring-up, mesboot claim otherwise."""
        if self.config.get("in_kernel_boot", False):
            return self.boot_claim()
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
                        help="print the exact boot-args + reseal edit that drops the phxdebug dependency, "
                             "and exit")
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
