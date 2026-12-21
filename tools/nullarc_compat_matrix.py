#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""NullArc Real-World App Compatibility & Stability Matrix Harness.

Stdlib-only Python 3 reproducible compatibility, stability, and telemetry harness
for NullArc on macOS RDNA 3 (gfx1103 / Radeon 780M).

Modes:
  --inventory   Strictly read-only inventory of installed apps/CLIs, repo probe
                targets, live NVMTL app-profiles.conf mappings, and baseline
                read-only host telemetry snapshot (zero GPU submissions).
  --dry-run     Prints exact workload plans, commands, mandatory environment
                variables (including RDNA 3 Wave32 compute interlock), pre/post
                hardware fault gates, and pass/fail thresholds without launching
                any GPU/VCN workload or mutating any system file.
  --run         Gated live execution path. Requires BOTH ``--run`` AND
                ``--i-understand-live-gpu`` AND ``--suite <name|all>`` (plus
                optional ``--case <id>``). Enforces pre/post hardware watchdog
                across WindowServer PID and all 7 Phx/VCN/ZC fault sysctls and
                aborts remaining cases immediately on any fault increment or
                WindowServer PID change.

Never mutates EFI, AuxKC, NVRAM, SIP, AMFI, kexts, NVMTLDriver.bundle, or
nvrm610.conf. Reports are PII-scrubbed before writing Markdown or JSON output.
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime as _dt
import getpass
import json
import os
import pathlib
import plistlib
import re
import shutil
import socket
import subprocess
import sys
import time
from typing import Any, Callable, Iterable, Sequence

# --------------------------------------------------------------------------- #
# Constants & Safety Contracts
# --------------------------------------------------------------------------- #

SCHEMA_VERSION = "nullarc-compat-matrix/1"
EXPECTED_KEXT_BUILD = 36

# All 7 fault sysctls monitored by the fail-fast hardware watchdog.
FAULT_SYSCTLS: tuple[str, ...] = (
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_vcn_errors",
    "debug.phx_vcn_resets",
)

# Additional telemetry sysctls sampled around every workload case.
TELEMETRY_SYSCTLS: tuple[str, ...] = (
    "debug.phx_vcn_decodes",
    "debug.phx_vcn_encodes",
    "debug.phx_vcn_gpuvm_bos",
    "debug.phx_pm_stapm_cur_mw",
    "debug.phx_pm_gfx_temp",
    "debug.phx_pm_soc_temp",
    "debug.phx_smc_enabled",
    "debug.phx_smc_temp_mc",
    "debug.phx_smc_pkg_mw",
    "debug.phx_smc_gpu_temp_mc",
    "debug.phxfb_zerocopy",
    "debug.phxfb_zc_async",
    "debug.phxfb_zc_flips",
    "debug.phxfb_hwcursor",
)

ALL_WATCHDOG_SYSCTLS: tuple[str, ...] = FAULT_SYSCTLS + TELEMETRY_SYSCTLS

# Mandatory RDNA 3 Wave32 compute interlock (never weaken or omit for compute/MPS).
WAVE32_INTERLOCK_ENV: dict[str, str] = {
    "NVMTL_COMPUTE_WAVE_SIZE": "32",
    "RADV_PERFTEST": "cswave32",
}

FORBIDDEN_ALLOW_NN_VALUES: frozenset[str] = frozenset({"1", "all", "*", "true", "yes"})

DEFAULT_APP_PROFILES_PATH = "/Library/GPUBundles/nvmtl/app-profiles.conf"

# Curated real-world apps & CLIs inspected in read-only inventory mode.
# Only app name, category, executable name, and version are recorded (no user paths).
INVENTORY_GUI_APPS: tuple[dict[str, Any], ...] = (
    {
        "id": "iina",
        "name": "IINA",
        "category": "video",
        "paths": ("/Applications/IINA.app",),
        "default_exe": "IINA",
    },
    {
        "id": "quicktime",
        "name": "QuickTime Player",
        "category": "video",
        "paths": ("/System/Applications/QuickTime Player.app",),
        "default_exe": "QuickTime Player",
    },
    {
        "id": "vlc",
        "name": "VLC",
        "category": "video",
        "paths": ("/Applications/VLC.app",),
        "default_exe": "VLC",
    },
    {
        "id": "uuremote",
        "name": "UURemote",
        "category": "remote_streaming",
        "paths": (
            "/Applications/UURemote.app",
            "/Applications/UU Remote.app",
            "/Applications/UU远程.app",
        ),
        "default_exe": "UURemote",
    },
    {
        "id": "chrome",
        "name": "Google Chrome",
        "category": "browser",
        "paths": ("/Applications/Google Chrome.app",),
        "default_exe": "Google Chrome",
    },
    {
        "id": "safari",
        "name": "Safari",
        "category": "browser",
        "paths": (
            "/Applications/Safari.app",
            "/System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app",
        ),
        "default_exe": "Safari",
    },
    {
        "id": "zen",
        "name": "Zen Browser",
        "category": "browser",
        "paths": ("/Applications/Zen.app",),
        "default_exe": "zen",
    },
    {
        "id": "firefox",
        "name": "Firefox",
        "category": "browser",
        "paths": ("/Applications/Firefox.app",),
        "default_exe": "firefox",
    },
    {
        "id": "facetime",
        "name": "FaceTime",
        "category": "video_call",
        "paths": ("/System/Applications/FaceTime.app",),
        "default_exe": "FaceTime",
    },
    {
        "id": "photo_booth",
        "name": "Photo Booth",
        "category": "camera",
        "paths": ("/System/Applications/Photo Booth.app",),
        "default_exe": "Photo Booth",
    },
    {
        "id": "apple_tv",
        "name": "Apple TV",
        "category": "video",
        "paths": ("/System/Applications/TV.app",),
        "default_exe": "TV",
    },
    {
        "id": "geekbench",
        "name": "Geekbench 7",
        "category": "benchmark",
        "paths": ("/Applications/Geekbench 7.app",),
        "default_exe": "Geekbench 7",
    },
    {
        "id": "magpie",
        "name": "magpie",
        "category": "ai_ml",
        "paths": ("/Applications/magpie.app",),
        "default_exe": "magpie",
    },
    {
        "id": "davinci_resolve",
        "name": "DaVinci Resolve",
        "category": "pro_creative",
        "paths": ("/Applications/DaVinci Resolve/DaVinci Resolve.app",),
        "default_exe": "Resolve",
    },
    {
        "id": "blender",
        "name": "Blender",
        "category": "pro_creative",
        "paths": ("/Applications/Blender.app",),
        "default_exe": "Blender",
    },
    {
        "id": "final_cut_pro",
        "name": "Final Cut Pro",
        "category": "pro_creative",
        "paths": ("/Applications/Final Cut Pro.app",),
        "default_exe": "Final Cut Pro",
    },
    {
        "id": "crossover",
        "name": "CrossOver",
        "category": "gaming_compat",
        "paths": ("/Applications/CrossOver.app",),
        "default_exe": "CrossOver",
    },
    {
        "id": "obs",
        "name": "OBS Studio",
        "category": "streaming",
        "paths": ("/Applications/OBS.app",),
        "default_exe": "OBS",
    },
)

INVENTORY_CLI_TOOLS: tuple[dict[str, Any], ...] = (
    {"id": "ffmpeg", "name": "ffmpeg", "category": "video", "cmd": "ffmpeg", "version_args": ("-version",)},
    {"id": "ffprobe", "name": "ffprobe", "category": "video", "cmd": "ffprobe", "version_args": ("-version",)},
    {"id": "llama_cli", "name": "llama-cli", "category": "llm", "cmd": "llama-cli", "version_args": ("--version",)},
    {"id": "llama_bench", "name": "llama-bench", "category": "llm", "cmd": "llama-bench", "version_args": ("--version",)},
    {"id": "ollama", "name": "ollama", "category": "llm", "cmd": "ollama", "version_args": ("--version",)},
    {"id": "mpv", "name": "mpv", "category": "video", "cmd": "mpv", "version_args": ("--version",)},
    {"id": "python3", "name": "python3", "category": "runtime", "cmd": "python3", "version_args": ("--version",)},
    {"id": "xcrun", "name": "xcrun", "category": "toolchain", "cmd": "xcrun", "version_args": ("--version",)},
)

INVENTORY_PYTHON_MODULES: tuple[dict[str, str], ...] = (
    {"id": "py_mlx", "name": "mlx", "category": "llm"},
    {"id": "py_mlx_lm", "name": "mlx_lm", "category": "llm"},
    {"id": "py_torch", "name": "torch", "category": "ai_ml"},
    {"id": "py_coremltools", "name": "coremltools", "category": "ai_ml"},
)

SUITE_ORDER: tuple[str, ...] = ("compute", "video", "browser", "render")


# --------------------------------------------------------------------------- #
# Command Runner & Platform Probe Abstraction (injectable for offline tests)
# --------------------------------------------------------------------------- #

@dataclasses.dataclass(frozen=True)
class CmdResult:
    argv: tuple[str, ...]
    rc: int
    stdout: str
    stderr: str
    elapsed_sec: float = 0.0


class CommandRunner:
    """Thin subprocess wrapper with root-prefixing and mocking support for tests."""

    def __init__(
        self,
        *,
        root: str = "/",
        repo_root: str | None = None,
        probe_dirs: Sequence[str] = (),
        exec_fn: Callable[..., CmdResult] | None = None,
        which_fn: Callable[[str], str | None] | None = None,
    ) -> None:
        self.root = os.path.abspath(root) if root != "/" else "/"
        self.repo_root = os.path.abspath(repo_root) if repo_root else str(
            pathlib.Path(__file__).resolve().parent.parent
        )
        self.probe_dirs: tuple[str, ...] = tuple(
            os.path.realpath(p) for p in probe_dirs if p
        )
        self._exec_fn = exec_fn
        self._which_fn = which_fn or shutil.which

    def path(self, abs_path: str) -> str:
        if self.root == "/":
            return abs_path
        rel = abs_path.lstrip("/")
        return os.path.join(self.root, rel)

    def repo_path(self, rel_path: str) -> str:
        return os.path.join(self.repo_root, rel_path)

    def resolve_probe_path(self, rel_path: str) -> str | None:
        """Resolve a repo probe binary or script, honoring ``probe_dirs`` for built probes.

        Only ``build/...`` paths consult ``probe_dirs`` (explicit ``--probe-dir``
        or auto-discovered staged probe directories). Source/script paths like
        ``tools/vcn/vcn_media_e2e.sh`` always resolve from ``repo_root``.
        """
        direct = self.repo_path(rel_path)
        if os.path.exists(direct):
            return direct
        norm = rel_path.replace("\\", "/")
        if not norm.startswith("build/"):
            return None
        sub = norm[len("build/"):]
        base = os.path.basename(norm)
        for pdir in self.probe_dirs:
            for candidate in (
                os.path.join(pdir, norm),
                os.path.join(pdir, sub),
                os.path.join(pdir, base),
            ):
                if os.path.isfile(candidate):
                    return candidate
        return None

    def which(self, name: str) -> str | None:
        return self._which_fn(name)

    def run(
        self,
        argv: Sequence[str],
        *,
        env: dict[str, str] | None = None,
        timeout: float = 30.0,
        cwd: str | None = None,
    ) -> CmdResult:
        argv_t = tuple(str(a) for a in argv)
        if self._exec_fn is not None:
            return self._exec_fn(argv_t, env=env, timeout=timeout, cwd=cwd)
        t0 = time.monotonic()
        try:
            proc = subprocess.run(
                argv_t,
                env=env,
                cwd=cwd,
                capture_output=True,
                text=True,
                timeout=timeout,
            )
            return CmdResult(
                argv=argv_t,
                rc=proc.returncode,
                stdout=proc.stdout.strip(),
                stderr=proc.stderr.strip(),
                elapsed_sec=time.monotonic() - t0,
            )
        except FileNotFoundError as exc:
            return CmdResult(argv=argv_t, rc=127, stdout="", stderr=str(exc), elapsed_sec=time.monotonic() - t0)
        except subprocess.TimeoutExpired as exc:
            out = exc.stdout if isinstance(exc.stdout, str) else (exc.stdout.decode("utf-8", "replace") if exc.stdout else "")
            err = exc.stderr if isinstance(exc.stderr, str) else (exc.stderr.decode("utf-8", "replace") if exc.stderr else "")
            return CmdResult(
                argv=argv_t,
                rc=124,
                stdout=out.strip(),
                stderr=(err + "\nTIMEOUT").strip(),
                elapsed_sec=time.monotonic() - t0,
            )


def utc_now_iso() -> str:
    return _dt.datetime.now(tz=_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


# --------------------------------------------------------------------------- #
# PII Scrubbing (aligned with tools/nullarc_ctl/inspect_ops.py)
# --------------------------------------------------------------------------- #

_MAC_ADDR_RE = re.compile(r"\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b")
_USER_HOME_RE = re.compile(r"/Users/(?!Shared(?:/|$))([A-Za-z0-9._-]+)")
_SERIAL_KV_RE = re.compile(
    r"(?i)(\b(?:serial(?:\s*number)?|IOPlatformSerialNumber|MLB|ROM|SystemSerialNumber)\s*[:=]\s*['\"]?)"
    r"([A-Za-z0-9-]{6,32})"
)
_EMAIL_RE = re.compile(r"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b")
_IPV4_PRIVATE_RE = re.compile(
    r"\b(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}|"
    r"192\.168\.\d{1,3}\.\d{1,3}|"
    r"172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b"
)
_UUID_RE = re.compile(
    r"\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b"
)


def scrub_pii_text(
    text: str,
    *,
    usernames: tuple[str, ...] = (),
    hostnames: tuple[str, ...] = (),
    serials: tuple[str, ...] = (),
    scrub_uuids: bool = False,
) -> str:
    """Scrub usernames, hostnames, serials, MAC addresses, private IPs, and emails."""
    out = text
    out = _USER_HOME_RE.sub("/Users/<REDACTED_USER>", out)
    out = _MAC_ADDR_RE.sub("<REDACTED_MAC>", out)
    out = _EMAIL_RE.sub("<REDACTED_EMAIL>", out)
    out = _SERIAL_KV_RE.sub(r"\1<REDACTED_SERIAL>", out)
    out = _IPV4_PRIVATE_RE.sub("<REDACTED_IP>", out)
    if scrub_uuids:
        out = _UUID_RE.sub("<REDACTED_UUID>", out)

    for serial in sorted({s for s in serials if s and len(s) >= 6}, key=len, reverse=True):
        out = out.replace(serial, "<REDACTED_SERIAL>")
    for host in sorted({h for h in hostnames if h and len(h) >= 3}, key=len, reverse=True):
        out = re.sub(re.escape(host), "<REDACTED_HOST>", out, flags=re.IGNORECASE)
    for user in sorted(
        {u for u in usernames if u and len(u) >= 2 and u not in ("root", "Shared", "wheel")},
        key=len,
        reverse=True,
    ):
        out = re.sub(rf"(?<![A-Za-z0-9_]){re.escape(user)}(?![A-Za-z0-9_])", "<REDACTED_USER>", out)
    return out


def scrub_pii_obj(
    obj: Any,
    *,
    usernames: tuple[str, ...] = (),
    hostnames: tuple[str, ...] = (),
    serials: tuple[str, ...] = (),
    scrub_uuids: bool = False,
) -> Any:
    if isinstance(obj, str):
        return scrub_pii_text(
            obj,
            usernames=usernames,
            hostnames=hostnames,
            serials=serials,
            scrub_uuids=scrub_uuids,
        )
    if isinstance(obj, list):
        return [
            scrub_pii_obj(
                v,
                usernames=usernames,
                hostnames=hostnames,
                serials=serials,
                scrub_uuids=scrub_uuids,
            )
            for v in obj
        ]
    if isinstance(obj, dict):
        return {
            scrub_pii_text(
                str(k),
                usernames=usernames,
                hostnames=hostnames,
                serials=serials,
                scrub_uuids=scrub_uuids,
            ): scrub_pii_obj(
                v,
                usernames=usernames,
                hostnames=hostnames,
                serials=serials,
                scrub_uuids=scrub_uuids,
            )
            for k, v in obj.items()
        }
    return obj


def detect_local_pii_tokens(runner: CommandRunner) -> tuple[tuple[str, ...], tuple[str, ...], tuple[str, ...]]:
    """Detect local username/hostname/platform-serial tokens for defense-in-depth scrubbing."""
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
    res = runner.run(["/usr/sbin/ioreg", "-rd1", "-c", "IOPlatformExpertDevice"], timeout=5)
    if res.rc == 0 and res.stdout:
        for key in ("IOPlatformSerialNumber", "IOPlatformUUID"):
            m = re.search(rf'"{key}"\s*=\s*"([^"]+)"', res.stdout)
            if m and len(m.group(1)) >= 6:
                serials.add(m.group(1))

    return tuple(sorted(users)), tuple(sorted(hosts)), tuple(sorted(serials))


# --------------------------------------------------------------------------- #
# NVMTL app-profiles.conf Read-Only Parser & Resolver
# --------------------------------------------------------------------------- #

@dataclasses.dataclass(frozen=True)
class AppProfileConfig:
    path: str
    present: bool
    profiles: dict[str, dict[str, str]]
    rules: tuple[tuple[str, str, str], ...]  # (directive: app|deny, pattern, profile_name)
    parse_errors: tuple[str, ...] = ()

    def resolve(self, exe_name: str) -> str:
        """Resolve an executable base name using NVMTL first-match-wins semantics."""
        if not self.present or self.parse_errors:
            return "default"
        for directive, pattern, profile_name in self.rules:
            if pattern == "*" or pattern == exe_name:
                if directive == "deny":
                    return "default"
                return profile_name
        return "default"

    def to_dict(self) -> dict[str, Any]:
        return {
            "path": self.path,
            "present": self.present,
            "profiles": self.profiles,
            "rule_count": len(self.rules),
            "rules": [
                {"directive": d, "app": pat, "profile": prof}
                for d, pat, prof in self.rules
            ],
            "parse_errors": list(self.parse_errors),
        }


def _tokenize_profile_line(line: str) -> list[str]:
    """Tokenize an app-profiles.conf line supporting double-quoted app names."""
    tokens: list[str] = []
    cur: list[str] = []
    in_quotes = False
    for ch in line:
        if ch == '"':
            in_quotes = not in_quotes
        elif ch.isspace() and not in_quotes:
            if cur:
                tokens.append("".join(cur))
                cur = []
        else:
            cur.append(ch)
    if in_quotes:
        raise ValueError("unterminated quote")
    if cur:
        tokens.append("".join(cur))
    return tokens


def parse_app_profiles_text(text: str, *, path: str = DEFAULT_APP_PROFILES_PATH) -> AppProfileConfig:
    profiles: dict[str, dict[str, str]] = {}
    rules: list[tuple[str, str, str]] = []
    errors: list[str] = []

    for lineno, raw in enumerate(text.splitlines(), start=1):
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        try:
            tokens = _tokenize_profile_line(stripped)
        except ValueError as exc:
            errors.append(f"line {lineno}: {exc}")
            continue
        if not tokens:
            continue
        kind = tokens[0]
        if kind == "profile":
            if len(tokens) < 2:
                errors.append(f"line {lineno}: missing profile name")
                continue
            name = tokens[1]
            opts: dict[str, str] = {}
            for tok in tokens[2:]:
                if "=" not in tok:
                    errors.append(f"line {lineno}: malformed option '{tok}'")
                    continue
                k, v = tok.split("=", 1)
                opts[k] = v
            profiles[name] = opts
        elif kind == "app":
            if len(tokens) != 3:
                errors.append(f"line {lineno}: app directive expects 2 arguments")
                continue
            rules.append(("app", tokens[1], tokens[2]))
        elif kind == "deny":
            if len(tokens) != 2:
                errors.append(f"line {lineno}: deny directive expects 1 argument")
                continue
            rules.append(("deny", tokens[1], "default"))
        else:
            errors.append(f"line {lineno}: unknown directive '{kind}'")

    return AppProfileConfig(
        path=path,
        present=True,
        profiles=profiles,
        rules=tuple(rules),
        parse_errors=tuple(errors),
    )


def load_app_profiles(runner: CommandRunner, path: str = DEFAULT_APP_PROFILES_PATH) -> AppProfileConfig:
    mapped = runner.path(path)
    if not os.path.isfile(mapped):
        return AppProfileConfig(path=path, present=False, profiles={}, rules=())
    try:
        text = pathlib.Path(mapped).read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        return AppProfileConfig(
            path=path,
            present=True,
            profiles={},
            rules=(),
            parse_errors=(f"read error: {exc}",),
        )
    return parse_app_profiles_text(text, path=path)


# --------------------------------------------------------------------------- #
# Hardware Telemetry Snapshot & Fail-Fast Watchdog
# --------------------------------------------------------------------------- #

@dataclasses.dataclass(frozen=True)
class TelemetrySnapshot:
    timestamp_utc: str
    windowserver_pid: int | None
    faults: dict[str, int | None]
    vram_used_bytes: int | None
    vram_used_source: str
    vcn_decodes: int | None
    vcn_encodes: int | None
    stapm_cur_mw_raw: int | None  # SMU13 StapmCurrentLimit (live units: W despite sysctl name)
    gfx_temp_c: float | None
    soc_temp_c: float | None
    smc_enabled: int | None
    cpu_temp_c: float | None
    cpu_pkg_mw: int | None
    smc_gpu_temp_c: float | None
    zc_enabled: int | None
    zc_flips: int | None
    phx_build: int | None
    phx_boot_state: int | None
    vcn_gpuvm_bos: int | None = None

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


def _parse_int_or_none(raw: str | None) -> int | None:
    if raw is None:
        return None
    s = raw.strip()
    if re.fullmatch(r"-?\d+", s):
        return int(s)
    return None


def read_sysctls(runner: CommandRunner, names: Sequence[str]) -> dict[str, int | None]:
    out: dict[str, int | None] = {}
    for name in names:
        res = runner.run(["/usr/sbin/sysctl", "-n", name], timeout=5)
        if res.rc != 0 or not res.stdout:
            out[name] = None
            continue
        first = res.stdout.splitlines()[0].strip()
        out[name] = _parse_int_or_none(first)
    return out


def read_windowserver_pid(runner: CommandRunner) -> int | None:
    res = runner.run(["/usr/bin/pgrep", "-x", "WindowServer"], timeout=5)
    if res.rc != 0 or not res.stdout:
        return None
    first = res.stdout.splitlines()[0].strip()
    return int(first) if first.isdigit() else None


def _parse_ioreg_int(text: str, key: str) -> int | None:
    m = re.search(rf'"{re.escape(key)}"\s*=\s*(-?\d+)', text)
    if not m:
        return None
    return int(m.group(1))


def read_vram_and_bringup_props(runner: CommandRunner) -> dict[str, Any]:
    """Read PhxBringup build/boot-state and VRAM used bytes (preferring phx-vram-used-bytes,
    falling back to NMXAccel PerformanceStatistics.vramUsedBytes)."""
    phx_build: int | None = None
    phx_boot_state: int | None = None
    vram_used_bytes: int | None = None
    vram_source = "unavailable"

    res_pb = runner.run(["/usr/sbin/ioreg", "-r", "-c", "PhxBringup", "-d", "1"], timeout=5)
    if res_pb.rc == 0 and res_pb.stdout:
        phx_build = _parse_ioreg_int(res_pb.stdout, "phx-build")
        phx_boot_state = _parse_ioreg_int(res_pb.stdout, "phx-boot-state")
        pb_vram = _parse_ioreg_int(res_pb.stdout, "phx-vram-used-bytes")
        if pb_vram is not None:
            vram_used_bytes = pb_vram
            vram_source = "PhxBringup:phx-vram-used-bytes"

    if vram_used_bytes is None:
        res_acc = runner.run(["/usr/sbin/ioreg", "-r", "-c", "NMXAccel", "-d", "1"], timeout=5)
        if res_acc.rc == 0 and res_acc.stdout:
            acc_vram = _parse_ioreg_int(res_acc.stdout, "vramUsedBytes")
            if acc_vram is not None:
                vram_used_bytes = acc_vram
                vram_source = "NMXAccel:vramUsedBytes"

    return {
        "phx_build": phx_build,
        "phx_boot_state": phx_boot_state,
        "vram_used_bytes": vram_used_bytes,
        "vram_used_source": vram_source,
    }


def _decode_smu_centideg(val: int | None) -> float | None:
    if val is None or val < 0:
        return None
    return round(val / 100.0, 2)


def _decode_millideg(val: int | None) -> float | None:
    if val is None or val < -40000:
        return None
    if val == -1:
        return None
    return round(val / 1000.0, 2)


def capture_telemetry_snapshot(runner: CommandRunner) -> TelemetrySnapshot:
    ws_pid = read_windowserver_pid(runner)
    sc = read_sysctls(runner, ALL_WATCHDOG_SYSCTLS)
    io_props = read_vram_and_bringup_props(runner)

    faults = {k: sc.get(k) for k in FAULT_SYSCTLS}
    smc_gpu_raw = sc.get("debug.phx_smc_gpu_temp_mc")
    smc_gpu_c = _decode_millideg(smc_gpu_raw) if (smc_gpu_raw is not None and smc_gpu_raw >= 0) else None

    return TelemetrySnapshot(
        timestamp_utc=utc_now_iso(),
        windowserver_pid=ws_pid,
        faults=faults,
        vram_used_bytes=io_props["vram_used_bytes"],
        vram_used_source=io_props["vram_used_source"],
        vcn_decodes=sc.get("debug.phx_vcn_decodes"),
        vcn_encodes=sc.get("debug.phx_vcn_encodes"),
        stapm_cur_mw_raw=sc.get("debug.phx_pm_stapm_cur_mw"),
        gfx_temp_c=_decode_smu_centideg(sc.get("debug.phx_pm_gfx_temp")),
        soc_temp_c=_decode_smu_centideg(sc.get("debug.phx_pm_soc_temp")),
        smc_enabled=sc.get("debug.phx_smc_enabled"),
        cpu_temp_c=_decode_millideg(sc.get("debug.phx_smc_temp_mc")),
        cpu_pkg_mw=sc.get("debug.phx_smc_pkg_mw"),
        smc_gpu_temp_c=smc_gpu_c,
        zc_enabled=sc.get("debug.phxfb_zerocopy"),
        zc_flips=sc.get("debug.phxfb_zc_flips"),
        phx_build=io_props["phx_build"],
        phx_boot_state=io_props["phx_boot_state"],
        vcn_gpuvm_bos=sc.get("debug.phx_vcn_gpuvm_bos"),
    )


@dataclasses.dataclass(frozen=True)
class WatchdogVerdict:
    passed: bool
    abort_remaining: bool
    reasons: tuple[str, ...]
    fault_deltas: dict[str, int | None]
    vram_delta_bytes: int | None
    vcn_decodes_delta: int | None
    vcn_encodes_delta: int | None
    zc_flips_delta: int | None
    windowserver_pid_changed: bool
    vcn_gpuvm_bos_delta: int | None = None

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


def evaluate_watchdog(pre: TelemetrySnapshot, post: TelemetrySnapshot) -> WatchdogVerdict:
    """Compare pre/post snapshots. Any fault counter increment or WindowServer PID change
    fails the case AND triggers immediate abort of all remaining cases."""
    reasons: list[str] = []
    fault_deltas: dict[str, int | None] = {}
    abort = False

    ws_changed = False
    if pre.windowserver_pid is None or post.windowserver_pid is None:
        reasons.append(
            f"WindowServer PID unavailable (pre={pre.windowserver_pid}, post={post.windowserver_pid})"
        )
        ws_changed = pre.windowserver_pid != post.windowserver_pid
        abort = True
    elif pre.windowserver_pid != post.windowserver_pid:
        reasons.append(
            f"WindowServer PID changed ({pre.windowserver_pid} -> {post.windowserver_pid})"
        )
        ws_changed = True
        abort = True

    for key in FAULT_SYSCTLS:
        v_pre = pre.faults.get(key)
        v_post = post.faults.get(key)
        if v_pre is None or v_post is None:
            fault_deltas[key] = None
            reasons.append(f"fault sysctl unreadable: {key} (pre={v_pre}, post={v_post})")
            abort = True
        else:
            delta = v_post - v_pre
            fault_deltas[key] = delta
            if delta > 0:
                reasons.append(f"fault counter incremented: {key} +{delta} ({v_pre} -> {v_post})")
                abort = True
            elif delta < 0:
                reasons.append(f"fault counter reset unexpectedly: {key} {delta} ({v_pre} -> {v_post})")
                abort = True

    def _diff(a: int | None, b: int | None) -> int | None:
        if a is None or b is None:
            return None
        return b - a

    return WatchdogVerdict(
        passed=len(reasons) == 0,
        abort_remaining=abort,
        reasons=tuple(reasons),
        fault_deltas=fault_deltas,
        vram_delta_bytes=_diff(pre.vram_used_bytes, post.vram_used_bytes),
        vcn_decodes_delta=_diff(pre.vcn_decodes, post.vcn_decodes),
        vcn_encodes_delta=_diff(pre.vcn_encodes, post.vcn_encodes),
        zc_flips_delta=_diff(pre.zc_flips, post.zc_flips),
        windowserver_pid_changed=ws_changed,
        vcn_gpuvm_bos_delta=_diff(pre.vcn_gpuvm_bos, post.vcn_gpuvm_bos),
    )


def evaluate_zc_flip_liveness(
    samples: Sequence[tuple[float, int | None]],
    *,
    min_delta: int | None = None,
    min_rate_hz: float | None = None,
    min_final_segment_delta: int | None = None,
) -> tuple[bool, list[str], dict[str, Any]]:
    """Evaluate zero-copy flip progression across one or more observation samples.

    ``samples`` is an ascending ``(elapsed_sec, zc_flips)`` series whose first
    element is the pre-window baseline. A rate threshold (``min_rate_hz``) is
    window-length adaptive, so the same idle/panel cadence passes for any
    ``--observe-sec`` value instead of assuming a fixed 5 s count. The optional
    final-segment guard catches a freeze after early activity, while a 0-flip
    regression or counter reset always fails.
    """
    failures: list[str] = []
    detail: dict[str, Any] = {
        "sample_count": len(samples),
        "elapsed_sec": None,
        "zc_flips_delta": None,
        "zc_flip_rate_hz": None,
        "final_segment_delta": None,
        "final_segment_sec": None,
    }
    if not samples:
        failures.append("zc_flips liveness: no samples captured")
        return False, failures, detail

    values: list[int | None] = [int(v) if v is not None else None for _t, v in samples]
    if any(v is None for v in values):
        failures.append("zc_flips liveness: debug.phxfb_zc_flips unreadable during observation")
        return False, failures, detail

    ints = [int(v) for v in values if v is not None]
    for idx in range(1, len(ints)):
        if ints[idx] < ints[idx - 1]:
            failures.append(
                f"zc_flips counter regressed: {ints[idx - 1]} -> {ints[idx]} "
                f"(sample {idx})"
            )

    elapsed = float(samples[-1][0]) - float(samples[0][0])
    delta = ints[-1] - ints[0]
    detail["elapsed_sec"] = round(elapsed, 4)
    detail["zc_flips_delta"] = delta

    if min_delta is not None and delta < int(min_delta):
        failures.append(f"zc_flips_delta={delta} < {min_delta}")

    if min_rate_hz is not None:
        if elapsed <= 0.0:
            failures.append(f"zc_flips liveness window invalid (elapsed_sec={elapsed:.3f})")
        else:
            rate = delta / elapsed
            detail["zc_flip_rate_hz"] = round(rate, 4)
            if rate < float(min_rate_hz):
                failures.append(
                    f"zc_flip_rate_hz={rate:.2f} < {float(min_rate_hz):.2f} "
                    f"(delta={delta} over {elapsed:.2f}s)"
                )

    if min_final_segment_delta is not None and len(samples) >= 2:
        final_delta = ints[-1] - ints[-2]
        final_sec = float(samples[-1][0]) - float(samples[-2][0])
        detail["final_segment_delta"] = final_delta
        detail["final_segment_sec"] = round(final_sec, 4)
        if final_delta < int(min_final_segment_delta):
            failures.append(
                f"zc_flips stalled in final segment: delta={final_delta} < "
                f"{min_final_segment_delta} over {final_sec:.2f}s"
            )

    return len(failures) == 0, failures, detail


def validate_wave32_env(env: dict[str, str], *, require_wave32: bool, allow_nn_expected: str | None = None) -> tuple[bool, tuple[str, ...]]:
    """Validate mandatory RDNA 3 Wave32 compute interlock and scoped NVMTL_ALLOW_NN rules."""
    errors: list[str] = []
    if require_wave32:
        if env.get("NVMTL_COMPUTE_WAVE_SIZE") != "32":
            errors.append("NVMTL_COMPUTE_WAVE_SIZE must be '32'")
        radv_pt = env.get("RADV_PERFTEST", "")
        tokens = {t.strip() for t in radv_pt.split(",") if t.strip()}
        if "cswave32" not in tokens and "cs_wave_size=32" not in tokens:
            errors.append("RADV_PERFTEST must contain 'cswave32'")

    allow_nn = env.get("NVMTL_ALLOW_NN")
    if allow_nn is not None:
        parts = [p.strip() for p in allow_nn.split(",") if p.strip()]
        if not parts:
            errors.append("NVMTL_ALLOW_NN must not be empty when set")
        for p in parts:
            if p.lower() in FORBIDDEN_ALLOW_NN_VALUES or "*" in p:
                errors.append(f"NVMTL_ALLOW_NN forbids wildcard/global value '{p}'")
    if allow_nn_expected is not None:
        parts = [p.strip() for p in (allow_nn or "").split(",") if p.strip()]
        if allow_nn_expected not in parts:
            errors.append(f"NVMTL_ALLOW_NN must explicitly include '{allow_nn_expected}'")

    return (len(errors) == 0, tuple(errors))


# --------------------------------------------------------------------------- #
# Workload Matrix Definitions
# --------------------------------------------------------------------------- #

# Browser observer zero-copy liveness thresholds (Wave 8A / W8-E1 / Item 220).
# The old fixed 60-flips/5 s gate (12 Hz) sat only ~15% above the observed
# idle/panel cadence (52 flips in 5 s = 10.4 Hz, 0 faults). A 5 Hz rate floor
# keeps ~2x headroom while still failing 0-flip regressions and freezes; the
# rate normalizes over --observe-sec, and a 3-segment final check catches a
# stall after early activity.
BROWSER_OBSERVER_MIN_ZC_FLIP_RATE_HZ = 5.0
BROWSER_OBSERVER_ZC_LIVENESS_SEGMENTS = 3
BROWSER_OBSERVER_MIN_ZC_FINAL_SEGMENT_DELTA = 1

@dataclasses.dataclass(frozen=True)
class WorkloadCase:
    case_id: str
    suite: str
    title: str
    kind: str  # "automated" | "observer" | "manual_checklist"
    command: tuple[str, ...]
    env: dict[str, str]
    requires_wave32: bool
    allow_nn_process: str | None
    required_app_ids: tuple[str, ...]
    required_cli_ids: tuple[str, ...]
    required_py_ids: tuple[str, ...]
    required_repo_paths: tuple[str, ...]
    build_hint: str | None
    timeout_sec: int
    thresholds: dict[str, Any]
    checklist: tuple[str, ...] = ()
    notes: str = ""

    def to_plan_dict(self, *, available: bool, missing: list[str], app_profile: str | None = None) -> dict[str, Any]:
        return {
            "case_id": self.case_id,
            "suite": self.suite,
            "title": self.title,
            "kind": self.kind,
            "available": available,
            "missing_prereqs": missing,
            "app_profile": app_profile,
            "command": list(self.command),
            "env": dict(self.env),
            "requires_wave32": self.requires_wave32,
            "allow_nn_process": self.allow_nn_process,
            "build_hint": self.build_hint,
            "timeout_sec": self.timeout_sec,
            "thresholds": dict(self.thresholds),
            "checklist": list(self.checklist),
            "notes": self.notes,
        }


def build_default_matrix() -> tuple[WorkloadCase, ...]:
    """Return the canonical NullArc compatibility & stability workload matrix."""
    w32 = dict(WAVE32_INTERLOCK_ENV)
    return (
        # ---------------- Suite 1: Metal Compute / Local LLM ---------------- #
        WorkloadCase(
            case_id="compute_metal_e2e_radv",
            suite="compute",
            title="Metal Compute E2E (RADV baseline, Wave32)",
            kind="automated",
            command=("nice", "-n", "15", "build/tools/native_compute_metal_e2e", "--iters", "20"),
            env={**w32, "NVMTL_COMPUTE_BACKEND": "radv"},
            requires_wave32=True,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/tools/native_compute_metal_e2e",),
            build_hint="nice -n 15 make native-compute-metal-e2e-build",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 60.0,
                "vram_leak_max_mib": 16.0,
            },
            notes="Baseline RADV Metal compute path: vecadd, scale_bias, matmul_128, 16-CB async FIFO, SharedEvent.",
        ),
        WorkloadCase(
            case_id="compute_metal_e2e_native",
            suite="compute",
            title="Metal Compute E2E (Native MEC backend, Wave32)",
            kind="automated",
            command=("nice", "-n", "15", "build/tools/native_compute_metal_e2e", "--iters", "20"),
            env={**w32, "NVMTL_COMPUTE_BACKEND": "native"},
            requires_wave32=True,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/tools/native_compute_metal_e2e",),
            build_hint="nice -n 15 make native-compute-metal-e2e-build",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 60.0,
                "vram_leak_max_mib": 16.0,
            },
            notes="Native MEC compute path vs RADV baseline; verifies native dispatch counters and indirect dispatch.",
        ),
        WorkloadCase(
            case_id="compute_metal_e2e_air_nir",
            suite="compute",
            title="Metal Compute E2E (Native + AIR->NIR compiler, Wave32)",
            kind="automated",
            command=("nice", "-n", "15", "build/tools/native_compute_metal_e2e", "--iters", "20"),
            env={**w32, "NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir"},
            requires_wave32=True,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/tools/native_compute_metal_e2e",),
            build_hint="nice -n 15 make native-compute-metal-e2e-build",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 60.0,
                "vram_leak_max_mib": 16.0,
            },
            notes="Direct AIR->NIR->ACO compute compilation path with Wave32 interlock.",
        ),
        WorkloadCase(
            case_id="compute_air_nir_tex_probe",
            suite="compute",
            title="AIR->NIR Phase 11+ 2D Texture Metal API Probe (NVMTL_AIR_COMPILER_TEX=1)",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "build/tools/metal_air_tex_probe",
                "--live",
                "--i-understand-live-gpu",
            ),
            env={
                **w32,
                "NVMTL_COMPUTE_BACKEND": "native",
                "NVMTL_AIR_COMPILER": "nir",
                "NVMTL_AIR_COMPILER_TEX": "1",
            },
            requires_wave32=True,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/tools/metal_air_tex_probe",),
            build_hint="nice -n 15 xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation tools/metal_air_tex_probe.m -o build/tools/metal_air_tex_probe",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 60.0,
                "vram_leak_max_mib": 16.0,
            },
            notes=(
                "Opt-in AIR->NIR 2D texture probe (tex_copy_f32 bit-exact 4096/4096 + "
                "tex_sample_f32 within 1e-3 over 64x64 RGBA32Float, Wave32 interlocked). "
                "Run RADV/default-OFF control first by unsetting NVMTL_AIR_COMPILER_TEX."
            ),
        ),
        WorkloadCase(
            case_id="compute_mps_wave32_microbench",
            suite="compute",
            title="MPS Wave32 Microbench (MatrixMul 128x128 + CNNConv 3x3)",
            kind="automated",
            command=("nice", "-n", "15", "build/tools/native_compute_mps_bench", "--iters", "20"),
            env={**w32, "NVMTL_ALLOW_NN": "native_compute_mps_bench"},
            requires_wave32=True,
            allow_nn_process="native_compute_mps_bench",
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/tools/native_compute_mps_bench",),
            build_hint="nice -n 15 make build/tools/native_compute_mps_bench",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 60.0,
                "vram_leak_max_mib": 16.0,
            },
            notes="Requires exact scoped NVMTL_ALLOW_NN=native_compute_mps_bench (never wildcard).",
        ),
        WorkloadCase(
            case_id="compute_llama_cpp_metal",
            suite="compute",
            title="llama.cpp Metal Inference Bench (Optional Local LLM)",
            kind="automated",
            command=("nice", "-n", "15", "llama-bench", "-m", "<MODEL_GGUF>", "-ngl", "99", "-p", "128", "-n", "64"),
            env={**w32, "NVMTL_ALLOW_NN": "llama-bench"},
            requires_wave32=True,
            allow_nn_process="llama-bench",
            required_app_ids=(),
            required_cli_ids=("llama_bench",),
            required_py_ids=(),
            required_repo_paths=(),
            build_hint="Install llama.cpp (llama-bench) and supply a local GGUF model via --model-path",
            timeout_sec=180,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "min_tokens_per_sec": 5.0,
                "vram_leak_max_mib": 64.0,
            },
            notes="Optional real-world LLM workload; skipped cleanly when llama-bench or GGUF model is absent.",
        ),
        WorkloadCase(
            case_id="compute_mlx_metal_smoke",
            suite="compute",
            title="MLX Metal Compute Smoke (Optional Python MLX)",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "python3",
                "-c",
                "import mlx.core as mx; a=mx.ones((256,256)); b=mx.matmul(a,a); mx.eval(b); print(float(b[0,0]))",
            ),
            env={**w32, "NVMTL_ALLOW_NN": "python3"},
            requires_wave32=True,
            allow_nn_process="python3",
            required_app_ids=(),
            required_cli_ids=("python3",),
            required_py_ids=("py_mlx",),
            required_repo_paths=(),
            build_hint="Optional: install mlx in a dedicated Python environment",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 30.0,
            },
            notes="Optional MLX Metal smoke; skipped cleanly when python3 mlx module is not installed.",
        ),
        # ---------------- Suite 2: Video & Remote Streaming (VCN 4.0.2) ---------------- #
        WorkloadCase(
            case_id="video_vcn_probe_1080p",
            suite="video",
            title="VCN 4.0.2 Probe: 1080p H.264/HEVC Encode+Decode (128 MiB pool)",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "tools/vcn/vcn_media_e2e.sh",
                "--live",
                "--expect-pool-mib",
                "128",
                "--width",
                "1920",
                "--height",
                "1080",
                "--frames",
                "30",
            ),
            env={"NVMTL_VCNVT": "1", "NVMTL_VCN_VT": "1"},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=("xcrun",),
            required_py_ids=(),
            required_repo_paths=("tools/vcn/vcn_media_e2e.sh", "tools/vcn/vcn_media_probe.mm"),
            build_hint="tools/vcn/vcn_media_e2e.sh --dry-run (builds build/vcn_media_probe offline)",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "min_vcn_decodes_delta": 1,
                "max_wall_sec": 60.0,
            },
            notes="Exercises VideoToolbox + libphxvcnvt.dylib HW decode/encode at 1920x1080.",
        ),
        WorkloadCase(
            case_id="video_vcn_probe_4k_hevc_main10",
            suite="video",
            title="VCN 4.0.2 Probe: 4K HEVC Main10 Hardware Encode+Decode (128 MiB pool)",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "tools/vcn/vcn_media_e2e.sh",
                "--live",
                "--expect-pool-mib",
                "128",
                "--width",
                "3840",
                "--height",
                "2160",
                "--frames",
                "15",
            ),
            env={"NVMTL_VCNVT": "1", "NVMTL_VCN_VT": "1"},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=("xcrun",),
            required_py_ids=(),
            required_repo_paths=("tools/vcn/vcn_media_e2e.sh", "tools/vcn/vcn_media_probe.mm"),
            build_hint="tools/vcn/vcn_media_e2e.sh --dry-run (builds build/vcn_media_probe offline); optional --media-file enables --skip-encode --input <clip>",
            timeout_sec=180,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "min_vcn_decodes_delta": 1,
                "vcn_resets_delta_max": 0,
                "vcn_bo_drain_max": 0,
                "post_settle_sec": 1.0,
                "max_wall_sec": 90.0,
            },
            notes=(
                "Self-contained 4K UHD (3840x2160) H.264/HEVC/HEVC Main10 P010 encode+decode "
                "with 128 MiB pool, post-run settle before BO drain check, zero VCN errors/resets, "
                "and zero UMA VRAM faults. Passes --skip-encode --input <clip> only when --media-file is supplied."
            ),
        ),
        WorkloadCase(
            case_id="video_ffmpeg_iina_vt_decode",
            suite="video",
            title="IINA / ffmpeg VideoToolbox Hardware Decode Verification",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "ffmpeg",
                "-v",
                "error",
                "-hwaccel",
                "videotoolbox",
                "-i",
                "<SAMPLE_MEDIA_FILE>",
                "-f",
                "null",
                "-",
            ),
            env={"NVMTL_VCNVT": "1", "NVMTL_VCN_VT": "1"},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=("ffmpeg",),
            required_py_ids=(),
            required_repo_paths=(),
            build_hint="Optional: install ffmpeg (and/or IINA) and pass --media-file <clip.mp4>",
            timeout_sec=180,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "min_vcn_decodes_delta": 1,
                "min_fps": 60.0,
            },
            checklist=(
                "If IINA is installed, open a 1080p/4K H.264 or HEVC clip and verify Inspector shows VideoToolbox HW decode.",
                "Confirm QuickTime Player (profile=strict_sync) plays smoothly with 0 dropped frames and vcn_decodes incrementing.",
            ),
            notes="Automated via ffmpeg -hwaccel videotoolbox when installed; QuickTime/IINA playback verified via telemetry delta.",
        ),
        WorkloadCase(
            case_id="video_uuremote_vcn_observer",
            suite="video",
            title="UURemote VCN Telemetry Observer (strict_sync profile)",
            kind="observer",
            command=(),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=("uuremote",),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=(),
            build_hint="Launch UURemote session and observe for --observe-sec seconds (read-only telemetry capture)",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "min_vcn_decodes_or_encodes_delta": 1,
                "vram_leak_max_mib": 64.0,
                "expected_profile": "strict_sync",
                "interactive_stream_required": True,
            },
            checklist=(
                "Confirm /Library/GPUBundles/nvmtl/app-profiles.conf maps UURemote, UURemoteServer, UURemoteHelper, UURemoteService -> strict_sync.",
                "Connect a 1080p/60 or 120Hz remote stream for 60s while observer polls sysctls.",
                "Verify debug.phx_vcn_decodes and/or debug.phx_vcn_encodes increment with 0 VCN errors/resets and stable VRAM.",
            ),
            notes=(
                "Read-only observer: captures pre/post telemetry across an active UURemote session "
                "without injecting input. Reports SKIPPED (interactive_stream_required) when no active "
                "remote stream produces VCN activity and 0 faults occurred, unless --require-interactive is set."
            ),
        ),
        # ---------------- Suite 3: Browser Graphics & Media ---------------- #
        WorkloadCase(
            case_id="browser_safari_webgl_vt_observer",
            suite="browser",
            title="Safari WebGL/WebGPU & VideoToolbox Telemetry Snapshotter",
            kind="observer",
            command=(),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=("safari",),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=(),
            build_hint="Open Safari WebGL/VideoToolbox pages while observer captures pre/post telemetry",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "min_zc_flip_rate_hz": BROWSER_OBSERVER_MIN_ZC_FLIP_RATE_HZ,
                "zc_flip_liveness_segments": BROWSER_OBSERVER_ZC_LIVENESS_SEGMENTS,
                "min_zc_flip_final_segment_delta": BROWSER_OBSERVER_MIN_ZC_FINAL_SEGMENT_DELTA,
                "vram_leak_max_mib": 96.0,
            },
            checklist=(
                "Open Safari -> WebGL Aquarium / WebGL2 conformance smoke: verify smooth rendering, no black frames, no GPU hang.",
                "Play 1080p60 & 4K60 H.264/HEVC HTML5 video: confirm debug.phx_vcn_decodes increments and VTDecoderXPCService uses strict_sync.",
                "Close video tab and wait 10s: confirm VRAM returns within vram_leak_max_mib of pre-run baseline.",
            ),
            notes=(
                "Automated pre/post telemetry snapshotter paired with interactive browser verification checklist. "
                "Zero-copy liveness uses a 5.0 Hz rate floor over the actual observation window with a 3-segment "
                "freeze guard (observed idle cadence ~10.4 Hz / 52 flips per 5 s; 0-flip regression still fails)."
            ),
        ),
        WorkloadCase(
            case_id="browser_chrome_webgl_webgpu_observer",
            suite="browser",
            title="Google Chrome WebGL/WebGPU/ANGLE & VideoToolbox Observer",
            kind="observer",
            command=(),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=("chrome",),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=(),
            build_hint="Optional: install Google Chrome; inspect chrome://gpu and run WebGL/WebGPU + VT playback",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "min_zc_flip_rate_hz": BROWSER_OBSERVER_MIN_ZC_FLIP_RATE_HZ,
                "zc_flip_liveness_segments": BROWSER_OBSERVER_ZC_LIVENESS_SEGMENTS,
                "min_zc_flip_final_segment_delta": BROWSER_OBSERVER_MIN_ZC_FINAL_SEGMENT_DELTA,
                "vram_leak_max_mib": 96.0,
            },
            checklist=(
                "Open chrome://gpu: verify Hardware accelerated Canvas, WebGL, WebGL2, Video Decode, and Metal ANGLE backend.",
                "Run WebGPU compute/render sample (verify Wave32 stability and 0 debug.phx_hang_kills).",
                "Play 4K60 HEVC/H.264 stream and confirm VCN decode activity with 0 VCN errors.",
            ),
            notes=(
                "Skipped cleanly if Google Chrome is not installed (host may use Safari / Zen Browser). "
                "Uses the same 5.0 Hz window-normalized zero-copy liveness floor and 3-segment freeze guard as Safari."
            ),
        ),
        # ---------------- Suite 4: Native Offscreen Render & Desktop Soak ---------------- #
        WorkloadCase(
            case_id="render_native_g0_probe",
            suite="render",
            title="Native Render G0 Offscreen Solid-Color PM4 Probe",
            kind="automated",
            command=("nice", "-n", "15", "build/native_render_g0_probe", "--live", "--i-understand-live-gpu"),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/native_render_g0_probe",),
            build_hint="nice -n 15 make native-render-g0-probe-build",
            timeout_sec=60,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 30.0,
                "vram_leak_max_mib": 4.0,
            },
            notes="GFX11 IP_GFX fullscreen-triangle solid-color PM4 render probe with pixel + 0xA5 padding readback.",
        ),
        WorkloadCase(
            case_id="render_native_g05_probe",
            suite="render",
            title="Native Render G0.5 Textured Quad Compositor Probe",
            kind="automated",
            command=("nice", "-n", "15", "build/native_render_g05_probe", "--live", "--i-understand-live-gpu"),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/native_render_g05_probe",),
            build_hint="nice -n 15 make native-render-g05-probe-build",
            timeout_sec=60,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 30.0,
                "vram_leak_max_mib": 4.0,
            },
            notes="4 compositor scenarios: nearest RGBA8, BGRA8 scissor, 2-layer premul alpha, linear scale + OOB guard.",
        ),
        WorkloadCase(
            case_id="render_native_g1_metal_probe",
            suite="render",
            title="Native Render G1 Metal API Opt-In Probe (solid/textured/rounded_rect)",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "build/tools/metal_native_render_g1_probe",
                "--live",
                "--i-understand-live-gpu",
            ),
            env={
                "NVMTL_RENDER_BACKEND": "native",
                "NVMTL_RENDER_ALLOW_PROC": "metal_native_render_g1_probe",
                "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            },
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/tools/metal_native_render_g1_probe",),
            build_hint="nice -n 15 xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation tools/metal_native_render_g1_probe.m -o build/tools/metal_native_render_g1_probe",
            timeout_sec=60,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 30.0,
                "vram_leak_max_mib": 8.0,
            },
            notes=(
                "PR #127 opt-in G1a offscreen Metal API probe (64x64 BGRA8: solid_quad, "
                "textured_quad on native G1a + rounded_rect_clip fail-closed to RADV). "
                "Always compare against RADV control (unset NVMTL_RENDER_*)."
            ),
        ),
        WorkloadCase(
            case_id="render_native_g2_probe",
            suite="render",
            title="Native Render G2 Standalone 3D IP_GFX Probe (indexed/depth/MRT2/fallback)",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "build/native_render_g2_probe",
                "--live",
                "--suite",
                "--i-understand-live-gpu",
            ),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/native_render_g2_probe",),
            build_hint="nice -n 15 make native-render-g2-probe-build",
            timeout_sec=60,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 30.0,
                "vram_leak_max_mib": 8.0,
            },
            notes=(
                "PR #124 standalone GFX11 3D probe: 3d-indexed-triangle-color, 3d-depth-occlusion "
                "(D32F SW_MODE=24 64KiB), 3d-mrt2-dual-target, and 3d-fallback-rejection."
            ),
        ),
        WorkloadCase(
            case_id="render_native_g2_metal_probe",
            suite="render",
            title="Native Render G2 Metal API 3D Opt-In Probe (VBO/IBO + D32F/S8 + MRT)",
            kind="automated",
            command=(
                "nice",
                "-n",
                "15",
                "build/tools/metal_native_render_g2_probe",
                "--live",
                "--i-understand-live-gpu",
            ),
            env={
                "NVMTL_RENDER_BACKEND": "native",
                "NVMTL_RENDER_ALLOW_PROC": "metal_native_render_g2_probe",
                "NVMTL_RENDER_G2": "1",
                "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            },
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("build/tools/metal_native_render_g2_probe",),
            build_hint="nice -n 15 xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation tools/metal_native_render_g2_probe.m -o build/tools/metal_native_render_g2_probe",
            timeout_sec=60,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "exit_code": 0,
                "max_wall_sec": 30.0,
                "vram_leak_max_mib": 8.0,
            },
            notes=(
                "PR #129 independently default-OFF G2 3D Metal API probe (5 scenes / 6 checks: "
                "vbo_triangle, indexed_quad_u16/u32, depth_d32f_overlap, stencil_mrt, failclosed_d16_depth)."
            ),
        ),
        WorkloadCase(
            case_id="render_tessellation_safety_gate",
            suite="render",
            title="Tessellation Safety Regression Gate (PR #128 offline synth/wiring + live checklist)",
            kind="observer",
            command=(),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=("tests/test_nmplugin_tess_wiring.py",),
            build_hint="nice -n 15 make -j2 test-nmplugin-tess-synth test-nmplugin-tess-wiring",
            timeout_sec=120,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "hang_kills_delta_max": 0,
                "vram_leak_max_mib": 32.0,
            },
            checklist=(
                "Confirm offline gates PASS before any live check: make test-nmplugin-tess-synth (84 checks + spirv-val) and make test-nmplugin-tess-wiring (5 tests).",
                "Confirm staged NVMTLDriver.bundle carrying PR #128 (nvmtl_tess_synth.h + nvmtl_tess_draw.h) is swapped atomically with 9-CDHash NMTrustList + AuxKC.",
                "Snapshot all 7 fault sysctls and WindowServer PID before/after controlled tessellation check; debug.phx_hang_kills MUST remain 0.",
                "If any killWaves or fault delta occurs, abort immediately and run rollback-wave6.sh --apply.",
            ),
            notes=(
                "Post-PR #128 tessellation regression gate: read-only telemetry observer paired with "
                "offline synth/wiring verification and controlled live readiness checklist."
            ),
        ),
        WorkloadCase(
            case_id="render_windowserver_120hz_soak",
            suite="render",
            title="WindowServer 120Hz Zero-Copy Stability & VRAM Leak Soak",
            kind="observer",
            command=(),
            env={},
            requires_wave32=False,
            allow_nn_process=None,
            required_app_ids=(),
            required_cli_ids=(),
            required_py_ids=(),
            required_repo_paths=(),
            build_hint="Read-only telemetry soak: samples WindowServer PID, ZC flips, VRAM, temp, and 7 fault sysctls",
            timeout_sec=300,
            thresholds={
                "fault_delta_max": 0,
                "windowserver_pid_stable": True,
                "zc_enabled_required": 1,
                "vram_leak_max_mib": 32.0,
                "max_gfx_temp_c": 90.0,
                "max_cpu_temp_c": 95.0,
            },
            checklist=(
                "Verify debug.phxfb_zerocopy == 1 and debug.phxfb_zc_faults == 0.",
                "Exercise normal 120Hz desktop scrolling, Mission Control, and window drag/resize during soak window.",
                "Verify VRAM delta stays within +/-32 MiB after windows return to idle.",
            ),
            notes="Read-only observer soak measuring WindowServer stability, ZC flip progression, thermals, and VRAM drift.",
        ),
    )


# --------------------------------------------------------------------------- #
# Read-Only Host Inventory
# --------------------------------------------------------------------------- #

def _read_app_bundle_meta(bundle_path: str) -> tuple[str, str]:
    """Return (version, executable_name) from an .app bundle's Info.plist."""
    plist_path = os.path.join(bundle_path, "Contents", "Info.plist")
    if not os.path.isfile(plist_path):
        return ("unknown", "")
    try:
        with open(plist_path, "rb") as fh:
            pl = plistlib.load(fh)
        ver = str(pl.get("CFBundleShortVersionString") or pl.get("CFBundleVersion") or "unknown")
        exe = str(pl.get("CFBundleExecutable") or "")
        return (ver, exe)
    except Exception:
        return ("unknown", "")


def _probe_cli_version(runner: CommandRunner, binary: str, args: Sequence[str]) -> str:
    res = runner.run([binary, *args], timeout=5)
    text = res.stdout or res.stderr
    if not text:
        return "present"
    first = text.splitlines()[0].strip()
    return first[:80] if first else "present"


def _probe_python_module(runner: CommandRunner, module_name: str) -> tuple[bool, str | None]:
    code = (
        f"import importlib; m = importlib.import_module({module_name!r}); "
        "print(getattr(m, '__version__', 'installed'))"
    )
    res = runner.run(["python3", "-c", code], timeout=5)
    if res.rc == 0:
        ver = (res.stdout.splitlines()[0].strip() if res.stdout else "installed")
        return True, ver
    return False, None


def read_os_summary(runner: CommandRunner) -> dict[str, str]:
    prod = runner.run(["/usr/bin/sw_vers", "-productVersion"], timeout=5).stdout or "unknown"
    build = runner.run(["/usr/bin/sw_vers", "-buildVersion"], timeout=5).stdout or "unknown"
    arch = runner.run(["/usr/bin/uname", "-m"], timeout=5).stdout or "unknown"
    kern = runner.run(["/usr/bin/uname", "-r"], timeout=5).stdout or "unknown"
    return {
        "macos_version": prod,
        "macos_build": build,
        "darwin_release": kern,
        "arch": arch,
    }


def collect_inventory(
    runner: CommandRunner,
    *,
    app_profiles_path: str = DEFAULT_APP_PROFILES_PATH,
    matrix: Sequence[WorkloadCase] | None = None,
) -> dict[str, Any]:
    """Collect a strictly read-only, PII-safe inventory of installed apps, CLIs,
    Python AI modules, repo probes, app-profiles.conf mappings, and live telemetry."""
    cases = tuple(matrix) if matrix is not None else build_default_matrix()
    profiles = load_app_profiles(runner, app_profiles_path)
    os_info = read_os_summary(runner)
    telemetry = capture_telemetry_snapshot(runner)

    gui_apps: dict[str, dict[str, Any]] = {}
    for spec in INVENTORY_GUI_APPS:
        found_path: str | None = None
        for p in spec["paths"]:
            mapped = runner.path(p)
            if os.path.isdir(mapped):
                found_path = mapped
                break
        if found_path:
            ver, exe = _read_app_bundle_meta(found_path)
            exe_name = exe or spec["default_exe"]
            installed = True
        else:
            ver = None
            exe_name = spec["default_exe"]
            installed = False
        gui_apps[spec["id"]] = {
            "id": spec["id"],
            "name": spec["name"],
            "category": spec["category"],
            "installed": installed,
            "version": ver,
            "executable": exe_name,
            "nvmtl_profile": profiles.resolve(exe_name),
        }

    cli_tools: dict[str, dict[str, Any]] = {}
    for spec in INVENTORY_CLI_TOOLS:
        found_bin = runner.which(spec["cmd"])
        if found_bin:
            ver = _probe_cli_version(runner, found_bin, spec["version_args"])
            installed = True
        else:
            ver = None
            installed = False
        cli_tools[spec["id"]] = {
            "id": spec["id"],
            "name": spec["name"],
            "category": spec["category"],
            "installed": installed,
            "version": ver,
            "nvmtl_profile": profiles.resolve(spec["cmd"]),
        }

    py_modules: dict[str, dict[str, Any]] = {}
    for spec in INVENTORY_PYTHON_MODULES:
        ok, ver = _probe_python_module(runner, spec["name"])
        py_modules[spec["id"]] = {
            "id": spec["id"],
            "name": spec["name"],
            "category": spec["category"],
            "installed": ok,
            "version": ver,
        }

    # Evaluate readiness for every workload case in the matrix.
    workload_readiness: list[dict[str, Any]] = []
    for case in cases:
        available, missing = check_case_availability(
            case,
            runner=runner,
            gui_apps=gui_apps,
            cli_tools=cli_tools,
            py_modules=py_modules,
        )
        app_prof: str | None = None
        if case.required_app_ids:
            app_prof = gui_apps[case.required_app_ids[0]]["nvmtl_profile"]
        elif case.case_id == "render_windowserver_120hz_soak":
            app_prof = profiles.resolve("WindowServer")
        workload_readiness.append(
            {
                "case_id": case.case_id,
                "suite": case.suite,
                "title": case.title,
                "kind": case.kind,
                "available": available,
                "missing_prereqs": missing,
                "app_profile": app_prof,
                "build_hint": case.build_hint,
            }
        )

    return {
        "schema": SCHEMA_VERSION,
        "mode": "inventory",
        "timestamp_utc": utc_now_iso(),
        "os": os_info,
        "telemetry_snapshot": telemetry.to_dict(),
        "app_profiles": profiles.to_dict(),
        "gui_apps": list(gui_apps.values()),
        "cli_tools": list(cli_tools.values()),
        "python_modules": list(py_modules.values()),
        "workloads": workload_readiness,
        "summary": {
            "gui_installed": sum(1 for a in gui_apps.values() if a["installed"]),
            "gui_total": len(gui_apps),
            "cli_installed": sum(1 for c in cli_tools.values() if c["installed"]),
            "cli_total": len(cli_tools),
            "py_installed": sum(1 for p in py_modules.values() if p["installed"]),
            "py_total": len(py_modules),
            "workloads_ready": sum(1 for w in workload_readiness if w["available"]),
            "workloads_total": len(workload_readiness),
        },
    }


def check_case_availability(
    case: WorkloadCase,
    *,
    runner: CommandRunner,
    gui_apps: dict[str, dict[str, Any]],
    cli_tools: dict[str, dict[str, Any]],
    py_modules: dict[str, dict[str, Any]],
) -> tuple[bool, list[str]]:
    missing: list[str] = []
    for aid in case.required_app_ids:
        entry = gui_apps.get(aid)
        if not entry or not entry.get("installed"):
            missing.append(f"app:{aid}")
    for cid in case.required_cli_ids:
        entry = cli_tools.get(cid)
        if not entry or not entry.get("installed"):
            missing.append(f"cli:{cid}")
    for pid in case.required_py_ids:
        entry = py_modules.get(pid)
        if not entry or not entry.get("installed"):
            missing.append(f"python:{pid}")
    for rel in case.required_repo_paths:
        if runner.resolve_probe_path(rel) is None:
            missing.append(f"repo:{rel}")
    return (len(missing) == 0, missing)


def discover_default_probe_dirs(repo_root: str) -> tuple[str, ...]:
    """Auto-discover optional staged probe build directories (Wave 5/4/staging layouts)."""
    repo = pathlib.Path(repo_root).resolve()
    candidates: list[pathlib.Path] = [
        repo / "build",
        repo / "build" / "tools",
    ]
    # Check sibling staged build dirs (e.g. build-wave5, build-wave4, build-staging)
    # inside repo_root and common /tmp/nullarc-wave* staging dirs if present.
    if repo.is_dir():
        try:
            for entry in sorted(repo.iterdir(), reverse=True):
                if entry.is_dir() and (
                    entry.name.startswith("build-wave")
                    or entry.name.startswith("build_wave")
                    or entry.name.startswith("build-stag")
                ):
                    candidates.append(entry)
                    tools_sub = entry / "tools"
                    if tools_sub.is_dir():
                        candidates.append(tools_sub)
        except OSError:
            pass

    discovered: list[str] = []
    seen: set[str] = set()
    for path in candidates:
        try:
            if path.is_dir():
                resolved = str(path.resolve())
                if resolved not in seen:
                    seen.add(resolved)
                    discovered.append(resolved)
        except OSError:
            continue
    return tuple(discovered)


def _resolve_case_command(
    case: WorkloadCase,
    *,
    runner: CommandRunner,
    model_path: str | None = None,
    media_file: str | None = None,
) -> tuple[list[str], list[str], dict[str, str]]:
    """Resolve placeholders, probe binary paths, and optional external clip flags."""
    cmd_resolved, missing_args = _substitute_placeholders(
        case.command, model_path=model_path, media_file=media_file
    )
    extra_env: dict[str, str] = {}

    # Rewrite relative build/... probe paths to the resolved staged/repo binary when present.
    rewritten: list[str] = []
    for arg in cmd_resolved:
        norm = arg.replace("\\", "/")
        if norm.startswith("build/"):
            found = runner.resolve_probe_path(norm)
            if found is not None:
                direct = runner.repo_path(norm)
                rewritten.append(arg if os.path.abspath(found) == os.path.abspath(direct) else found)
            else:
                rewritten.append(arg)
        else:
            rewritten.append(arg)

    # For VCN e2e cases: honor a prebuilt staged vcn_media_probe via VCN_MEDIA_PROBE_BIN
    # when present in probe_dirs, and for the 4K Main10 case attach --skip-encode --input
    # ONLY when an explicit --media-file clip was supplied.
    if case.case_id in ("video_vcn_probe_1080p", "video_vcn_probe_4k_hevc_main10"):
        prebuilt_vcn = runner.resolve_probe_path("build/vcn_media_probe")
        if prebuilt_vcn is not None and os.path.isfile(prebuilt_vcn):
            extra_env["VCN_MEDIA_PROBE_BIN"] = prebuilt_vcn
            if "--no-build" not in rewritten:
                rewritten.append("--no-build")
    if case.case_id == "video_vcn_probe_4k_hevc_main10":
        if media_file and os.path.isfile(media_file):
            rewritten.extend(["--skip-encode", "--input", media_file])

    return rewritten, missing_args, extra_env


# --------------------------------------------------------------------------- #
# Dry-Run Planner & Gated Live Suite Executor
# --------------------------------------------------------------------------- #

def select_cases(
    matrix: Sequence[WorkloadCase],
    *,
    suite: str = "all",
    case_ids: Sequence[str] = (),
) -> list[WorkloadCase]:
    selected: list[WorkloadCase] = []
    wanted_ids = set(case_ids)
    for case in matrix:
        if suite != "all" and case.suite != suite:
            continue
        if wanted_ids and case.case_id not in wanted_ids:
            continue
        selected.append(case)
    return selected


def build_dry_run_report(
    runner: CommandRunner,
    *,
    suite: str = "all",
    case_ids: Sequence[str] = (),
    model_path: str | None = None,
    media_file: str | None = None,
    app_profiles_path: str = DEFAULT_APP_PROFILES_PATH,
    matrix: Sequence[WorkloadCase] | None = None,
) -> dict[str, Any]:
    """Build a complete dry-run execution plan without running any GPU workload."""
    all_cases = tuple(matrix) if matrix is not None else build_default_matrix()
    inv = collect_inventory(runner, app_profiles_path=app_profiles_path, matrix=all_cases)
    gui_map = {a["id"]: a for a in inv["gui_apps"]}
    cli_map = {c["id"]: c for c in inv["cli_tools"]}
    py_map = {p["id"]: p for p in inv["python_modules"]}
    profiles = load_app_profiles(runner, app_profiles_path)

    selected = select_cases(all_cases, suite=suite, case_ids=case_ids)
    plan_cases: list[dict[str, Any]] = []
    wave32_violations: list[str] = []

    for case in selected:
        available, missing = check_case_availability(
            case, runner=runner, gui_apps=gui_map, cli_tools=cli_map, py_modules=py_map
        )
        ok_w32, errs = validate_wave32_env(
            case.env,
            require_wave32=case.requires_wave32,
            allow_nn_expected=case.allow_nn_process,
        )
        if not ok_w32:
            wave32_violations.extend(f"{case.case_id}: {e}" for e in errs)

        app_prof: str | None = None
        if case.required_app_ids:
            app_prof = gui_map[case.required_app_ids[0]]["nvmtl_profile"]
        elif case.case_id == "render_windowserver_120hz_soak":
            app_prof = profiles.resolve("WindowServer")

        plan_dict = case.to_plan_dict(available=available, missing=missing, app_profile=app_prof)
        cmd_resolved, _, extra_env = _resolve_case_command(
            case, runner=runner, model_path=model_path, media_file=media_file
        )
        plan_dict["command"] = cmd_resolved
        if extra_env:
            merged_env = dict(plan_dict["env"])
            merged_env.update(extra_env)
            plan_dict["env"] = merged_env
        plan_cases.append(plan_dict)

    return {
        "schema": SCHEMA_VERSION,
        "mode": "dry-run",
        "timestamp_utc": utc_now_iso(),
        "suite": suite,
        "live_gpu_submissions": 0,
        "os": inv["os"],
        "telemetry_baseline": inv["telemetry_snapshot"],
        "watchdog_contract": {
            "expected_kext_build": EXPECTED_KEXT_BUILD,
            "fault_sysctls": list(FAULT_SYSCTLS),
            "telemetry_sysctls": list(TELEMETRY_SYSCTLS),
            "abort_on_any_fault_increment": True,
            "abort_on_windowserver_pid_change": True,
            "mandatory_wave32_interlock": dict(WAVE32_INTERLOCK_ENV),
        },
        "wave32_interlock_valid": len(wave32_violations) == 0,
        "wave32_violations": wave32_violations,
        "cases": plan_cases,
        "counts": {
            "planned": len(plan_cases),
            "ready": sum(1 for c in plan_cases if c["available"]),
            "missing_prereqs": sum(1 for c in plan_cases if not c["available"]),
        },
    }


def _extract_metrics_from_output(stdout: str, stderr: str) -> dict[str, Any]:
    """Extract optional latency/FPS/tok-s metrics from probe stdout/stderr."""
    text = f"{stdout}\n{stderr}"
    metrics: dict[str, Any] = {}
    m_fps = re.search(r"(\d+(?:\.\d+)?)\s*fps\b", text, re.IGNORECASE)
    if m_fps:
        metrics["fps"] = float(m_fps.group(1))
    m_ms = re.search(r"(?:avg|mean|median|latency)[^\d]{0,12}(\d+(?:\.\d+)?)\s*ms\b", text, re.IGNORECASE)
    if m_ms:
        metrics["latency_ms"] = float(m_ms.group(1))
    m_tps = re.search(r"(\d+(?:\.\d+)?)\s*(?:t/s|tok/s|tokens/s)\b", text, re.IGNORECASE)
    if m_tps:
        metrics["tokens_per_sec"] = float(m_tps.group(1))
    return metrics


def _substitute_placeholders(
    cmd: Sequence[str],
    *,
    model_path: str | None = None,
    media_file: str | None = None,
) -> tuple[list[str], list[str]]:
    resolved: list[str] = []
    missing: list[str] = []
    for arg in cmd:
        if arg == "<MODEL_GGUF>":
            if model_path and os.path.isfile(model_path):
                resolved.append(model_path)
            else:
                missing.append("arg:--model-path")
                resolved.append(arg)
        elif arg == "<SAMPLE_MEDIA_FILE>":
            if media_file and os.path.isfile(media_file):
                resolved.append(media_file)
            else:
                missing.append("arg:--media-file")
                resolved.append(arg)
        else:
            resolved.append(arg)
    return resolved, missing


def run_live_suite(
    runner: CommandRunner,
    *,
    suite: str,
    i_understand_live_gpu: bool,
    case_ids: Sequence[str] = (),
    observe_sec: float = 5.0,
    model_path: str | None = None,
    media_file: str | None = None,
    require_interactive: bool = False,
    app_profiles_path: str = DEFAULT_APP_PROFILES_PATH,
    matrix: Sequence[WorkloadCase] | None = None,
    sleep_fn: Callable[[float], None] = time.sleep,
) -> dict[str, Any]:
    """Execute a live workload suite behind explicit hardware gate and fail-fast watchdog."""
    if not i_understand_live_gpu:
        return {
            "schema": SCHEMA_VERSION,
            "mode": "run",
            "timestamp_utc": utc_now_iso(),
            "suite": suite,
            "refused": True,
            "reason": "Live GPU execution requires explicit --i-understand-live-gpu flag.",
            "passed": False,
            "aborted": False,
            "cases": [],
        }

    all_cases = tuple(matrix) if matrix is not None else build_default_matrix()
    inv = collect_inventory(runner, app_profiles_path=app_profiles_path, matrix=all_cases)
    gui_map = {a["id"]: a for a in inv["gui_apps"]}
    cli_map = {c["id"]: c for c in inv["cli_tools"]}
    py_map = {p["id"]: p for p in inv["python_modules"]}
    selected = select_cases(all_cases, suite=suite, case_ids=case_ids)

    # Global pre-flight gate: require kext build 36 and reachable WindowServer PID.
    global_pre = capture_telemetry_snapshot(runner)
    preflight_errors: list[str] = []
    if global_pre.windowserver_pid is None:
        preflight_errors.append("WindowServer PID unavailable before run")
    if global_pre.phx_build is not None and global_pre.phx_build != EXPECTED_KEXT_BUILD:
        preflight_errors.append(
            f"phx-build={global_pre.phx_build} (expected {EXPECTED_KEXT_BUILD})"
        )
    for key in FAULT_SYSCTLS:
        if global_pre.faults.get(key) is None:
            preflight_errors.append(f"fault sysctl unreadable: {key}")

    if preflight_errors:
        return {
            "schema": SCHEMA_VERSION,
            "mode": "run",
            "timestamp_utc": utc_now_iso(),
            "suite": suite,
            "refused": True,
            "reason": "; ".join(preflight_errors),
            "passed": False,
            "aborted": True,
            "os": inv["os"],
            "preflight_snapshot": global_pre.to_dict(),
            "cases": [],
        }

    results: list[dict[str, Any]] = []
    aborted = False
    abort_reason: str | None = None

    for case in selected:
        if aborted:
            results.append(
                {
                    "case_id": case.case_id,
                    "suite": case.suite,
                    "title": case.title,
                    "status": "ABORTED",
                    "reason": f"Aborted after earlier watchdog trip: {abort_reason}",
                }
            )
            continue

        available, missing = check_case_availability(
            case, runner=runner, gui_apps=gui_map, cli_tools=cli_map, py_modules=py_map
        )
        cmd_resolved, missing_args, extra_env = _resolve_case_command(
            case, runner=runner, model_path=model_path, media_file=media_file
        )
        all_missing = missing + missing_args
        if all_missing:
            results.append(
                {
                    "case_id": case.case_id,
                    "suite": case.suite,
                    "title": case.title,
                    "status": "SKIPPED",
                    "reason": f"Missing prerequisites: {', '.join(all_missing)}",
                    "missing_prereqs": all_missing,
                }
            )
            continue

        ok_w32, w32_errs = validate_wave32_env(
            case.env,
            require_wave32=case.requires_wave32,
            allow_nn_expected=case.allow_nn_process,
        )
        if not ok_w32:
            results.append(
                {
                    "case_id": case.case_id,
                    "suite": case.suite,
                    "title": case.title,
                    "status": "FAIL",
                    "reason": "Wave32 interlock violation: " + "; ".join(w32_errs),
                }
            )
            continue

        pre = capture_telemetry_snapshot(runner)
        t0 = time.monotonic()
        cmd_rc = 0
        stdout = ""
        stderr = ""
        zc_has_threshold = (
            case.thresholds.get("min_zc_flips_delta") is not None
            or case.thresholds.get("min_zc_flip_rate_hz") is not None
        )
        zc_segments = max(1, int(case.thresholds.get("zc_flip_liveness_segments") or 1))
        zc_samples: list[tuple[float, int | None]] = [(0.0, pre.zc_flips)]
        if case.kind == "automated":
            run_env = dict(os.environ)
            run_env.update(case.env)
            run_env.update(extra_env)
            cmd_res = runner.run(cmd_resolved, env=run_env, timeout=float(case.timeout_sec), cwd=runner.repo_root)
            cmd_rc = cmd_res.rc
            stdout = cmd_res.stdout
            stderr = cmd_res.stderr
        else:
            # Observer / soak case: sleep bounded window without injecting GPU work.
            # Zero-copy liveness cases split the window into segments so a stall
            # after early activity cannot hide behind a single end snapshot.
            if observe_sec > 0:
                if case.kind == "observer" and zc_has_threshold and zc_segments > 1:
                    seg_sec = observe_sec / float(zc_segments)
                    for seg_idx in range(zc_segments):
                        sleep_fn(seg_sec)
                        seg_snap = capture_telemetry_snapshot(runner)
                        zc_samples.append(
                            (round((seg_idx + 1) * seg_sec, 6), seg_snap.zc_flips)
                        )
                else:
                    sleep_fn(observe_sec)

        wall_sec = round(time.monotonic() - t0, 4)

        # Optional post-run settle wait before reading final BO / VRAM / fault counters.
        post_settle = float(case.thresholds.get("post_settle_sec") or 0.0)
        if post_settle > 0.0:
            sleep_fn(post_settle)

        post = capture_telemetry_snapshot(runner)
        verdict = evaluate_watchdog(pre, post)
        metrics = _extract_metrics_from_output(stdout, stderr)
        metrics["wall_sec"] = wall_sec

        case_failures: list[str] = []
        skip_reason: str | None = None
        if not verdict.passed:
            case_failures.extend(verdict.reasons)
        if case.kind == "automated" and cmd_rc != case.thresholds.get("exit_code", 0):
            case_failures.append(f"command exited with rc={cmd_rc} (expected {case.thresholds.get('exit_code', 0)})")

        max_wall = case.thresholds.get("max_wall_sec")
        if max_wall is not None and wall_sec > float(max_wall):
            case_failures.append(f"wall_sec={wall_sec}s exceeded max_wall_sec={max_wall}s")

        min_vcn_dec = case.thresholds.get("min_vcn_decodes_delta")
        if min_vcn_dec is not None:
            if verdict.vcn_decodes_delta is None or verdict.vcn_decodes_delta < int(min_vcn_dec):
                case_failures.append(
                    f"vcn_decodes_delta={verdict.vcn_decodes_delta} < {min_vcn_dec}"
                )

        vcn_bo_drain_max = case.thresholds.get("vcn_bo_drain_max")
        if vcn_bo_drain_max is not None and verdict.vcn_gpuvm_bos_delta is not None:
            if verdict.vcn_gpuvm_bos_delta > int(vcn_bo_drain_max):
                case_failures.append(
                    f"vcn_gpuvm_bos_delta=+{verdict.vcn_gpuvm_bos_delta} > {vcn_bo_drain_max} (VCN BO drain leak)"
                )

        min_vcn_any = case.thresholds.get("min_vcn_decodes_or_encodes_delta")
        if min_vcn_any is not None:
            dec_d = verdict.vcn_decodes_delta or 0
            enc_d = verdict.vcn_encodes_delta or 0
            no_vcn_activity = (
                verdict.vcn_decodes_delta is None and verdict.vcn_encodes_delta is None
            ) or (dec_d + enc_d) < int(min_vcn_any)
            if no_vcn_activity:
                if (
                    case.thresholds.get("interactive_stream_required")
                    and not require_interactive
                    and verdict.passed
                ):
                    skip_reason = (
                        "interactive_stream_required: no active remote stream detected "
                        f"(vcn_decodes+encodes_delta={dec_d + enc_d}, 0 faults; "
                        "pass --require-interactive to enforce active stream)"
                    )
                else:
                    case_failures.append(
                        f"vcn_decodes+encodes_delta={dec_d + enc_d} < {min_vcn_any}"
                    )

        zc_liveness_detail: dict[str, Any] | None = None
        min_zc_flips = case.thresholds.get("min_zc_flips_delta")
        min_zc_rate = case.thresholds.get("min_zc_flip_rate_hz")
        min_zc_final = case.thresholds.get("min_zc_flip_final_segment_delta")
        if min_zc_flips is not None or min_zc_rate is not None:
            if len(zc_samples) == 1:
                # Single-window modes (automated workload or unsegmented observer)
                # compare the pre/post snapshots over the planned observation span.
                span = float(observe_sec) if case.kind != "automated" else wall_sec
                zc_samples.append((span, post.zc_flips))
            zc_ok, zc_errs, zc_liveness_detail = evaluate_zc_flip_liveness(
                zc_samples,
                min_delta=int(min_zc_flips) if min_zc_flips is not None else None,
                min_rate_hz=float(min_zc_rate) if min_zc_rate is not None else None,
                min_final_segment_delta=(
                    int(min_zc_final) if min_zc_final is not None else None
                ),
            )
            if not zc_ok:
                case_failures.extend(zc_errs)

        min_fps = case.thresholds.get("min_fps")
        if min_fps is not None and "fps" in metrics and float(metrics["fps"]) < float(min_fps):
            case_failures.append(f"fps={metrics['fps']} < {min_fps}")

        min_tps = case.thresholds.get("min_tokens_per_sec")
        if min_tps is not None and "tokens_per_sec" in metrics and float(metrics["tokens_per_sec"]) < float(min_tps):
            case_failures.append(f"tokens_per_sec={metrics['tokens_per_sec']} < {min_tps}")

        max_gfx_c = case.thresholds.get("max_gfx_temp_c")
        if max_gfx_c is not None and post.gfx_temp_c is not None and post.gfx_temp_c > float(max_gfx_c):
            case_failures.append(f"gfx_temp_c={post.gfx_temp_c} > {max_gfx_c}")

        max_cpu_c = case.thresholds.get("max_cpu_temp_c")
        if max_cpu_c is not None and post.cpu_temp_c is not None and post.cpu_temp_c > float(max_cpu_c):
            case_failures.append(f"cpu_temp_c={post.cpu_temp_c} > {max_cpu_c}")

        vram_leak_mib = case.thresholds.get("vram_leak_max_mib")
        if vram_leak_mib is not None and verdict.vram_delta_bytes is not None:
            delta_mib = verdict.vram_delta_bytes / (1024.0 * 1024.0)
            if delta_mib > float(vram_leak_mib):
                case_failures.append(
                    f"VRAM delta +{delta_mib:.1f} MiB exceeded max {vram_leak_mib} MiB"
                )

        zc_req = case.thresholds.get("zc_enabled_required")
        if zc_req is not None and post.zc_enabled != zc_req:
            case_failures.append(f"debug.phxfb_zerocopy={post.zc_enabled} (expected {zc_req})")

        if case_failures:
            status = "FAIL"
        elif skip_reason is not None:
            status = "SKIPPED"
        else:
            status = "PASS"
        result_entry: dict[str, Any] = {
            "case_id": case.case_id,
            "suite": case.suite,
            "title": case.title,
            "kind": case.kind,
            "status": status,
            "exit_code": cmd_rc,
            "metrics": metrics,
            "watchdog": verdict.to_dict(),
            "pre": pre.to_dict(),
            "post": post.to_dict(),
            "failures": case_failures,
            "stdout_tail": stdout[-500:] if stdout else "",
            "stderr_tail": stderr[-500:] if stderr else "",
        }
        if skip_reason is not None:
            result_entry["reason"] = skip_reason
            result_entry["skip_code"] = "interactive_stream_required"
        if zc_liveness_detail is not None:
            result_entry["zc_liveness"] = zc_liveness_detail
        results.append(result_entry)

        if verdict.abort_remaining:
            aborted = True
            abort_reason = "; ".join(verdict.reasons)

    counts = {
        "PASS": sum(1 for r in results if r["status"] == "PASS"),
        "FAIL": sum(1 for r in results if r["status"] == "FAIL"),
        "SKIPPED": sum(1 for r in results if r["status"] == "SKIPPED"),
        "ABORTED": sum(1 for r in results if r["status"] == "ABORTED"),
    }
    return {
        "schema": SCHEMA_VERSION,
        "mode": "run",
        "timestamp_utc": utc_now_iso(),
        "suite": suite,
        "refused": False,
        "passed": counts["FAIL"] == 0 and counts["ABORTED"] == 0,
        "aborted": aborted,
        "abort_reason": abort_reason,
        "os": inv["os"],
        "counts": counts,
        "cases": results,
    }


# --------------------------------------------------------------------------- #
# Sanitized Markdown & JSON Report Rendering
# --------------------------------------------------------------------------- #

def sanitize_report(
    report: dict[str, Any],
    *,
    runner: CommandRunner | None = None,
    extra_usernames: tuple[str, ...] = (),
    extra_hostnames: tuple[str, ...] = (),
    extra_serials: tuple[str, ...] = (),
) -> dict[str, Any]:
    det_u: tuple[str, ...] = ()
    det_h: tuple[str, ...] = ()
    det_s: tuple[str, ...] = ()
    if runner is not None:
        det_u, det_h, det_s = detect_local_pii_tokens(runner)
    users = tuple(sorted(set(det_u) | set(extra_usernames)))
    hosts = tuple(sorted(set(det_h) | set(extra_hostnames)))
    serials = tuple(sorted(set(det_s) | set(extra_serials)))
    return scrub_pii_obj(report, usernames=users, hostnames=hosts, serials=serials)


def _fmt_mib(nbytes: int | None) -> str:
    if nbytes is None:
        return "n/a"
    return f"{nbytes / (1024.0 * 1024.0):.1f} MiB"


def render_markdown(report: dict[str, Any]) -> str:
    mode = report.get("mode", "unknown")
    os_info = report.get("os") or {}
    lines = [
        f"# NullArc Compatibility Matrix Report (`{mode}`)",
        "",
        f"- **Schema:** `{report.get('schema', SCHEMA_VERSION)}`",
        f"- **Generated (UTC):** `{report.get('timestamp_utc', 'unknown')}`",
        f"- **macOS:** `{os_info.get('macos_version', '?')} ({os_info.get('macos_build', '?')}) / Darwin {os_info.get('darwin_release', '?')} ({os_info.get('arch', '?')})`",
    ]

    snap = report.get("telemetry_snapshot") or report.get("telemetry_baseline")
    if isinstance(snap, dict):
        lines.extend(
            [
                f"- **PhxBringup:** `build={snap.get('phx_build')} boot-state={snap.get('phx_boot_state')}`",
                f"- **WindowServer PID:** `{snap.get('windowserver_pid')}`",
                f"- **VRAM Used:** `{_fmt_mib(snap.get('vram_used_bytes'))}` (`{snap.get('vram_used_source')}`)",
                f"- **VCN Counters:** `decodes={snap.get('vcn_decodes')}, encodes={snap.get('vcn_encodes')}`",
                f"- **Power / Thermals:** `stapm_cur_raw={snap.get('stapm_cur_mw_raw')}, gfx={snap.get('gfx_temp_c')} C, soc={snap.get('soc_temp_c')} C, cpu_smc={snap.get('cpu_temp_c')} C ({snap.get('cpu_pkg_mw')} mW)`",
            ]
        )

    if mode == "inventory":
        s = report.get("summary") or {}
        lines.extend(
            [
                f"- **Inventory Summary:** GUI `{s.get('gui_installed')}/{s.get('gui_total')}`, CLI `{s.get('cli_installed')}/{s.get('cli_total')}`, Python ML `{s.get('py_installed')}/{s.get('py_total')}`, Workloads Ready `{s.get('workloads_ready')}/{s.get('workloads_total')}`",
                "",
                "## Installed GUI Applications & NVMTL Profiles",
                "",
                "| App | Category | Status | Version | NVMTL Profile |",
                "|---|---|---|---|---|",
            ]
        )
        for app in report.get("gui_apps", []):
            st = "Installed" if app["installed"] else "Not installed"
            ver = app.get("version") or "-"
            lines.append(f"| {app['name']} | `{app['category']}` | {st} | `{ver}` | `{app['nvmtl_profile']}` |")

        lines.extend(
            [
                "",
                "## CLI Tools & Python AI Modules",
                "",
                "| Tool / Module | Category | Status | Version |",
                "|---|---|---|---|",
            ]
        )
        for cli in report.get("cli_tools", []):
            st = "Installed" if cli["installed"] else "Not installed"
            lines.append(f"| `{cli['name']}` | `{cli['category']}` | {st} | `{cli.get('version') or '-'}` |")
        for py in report.get("python_modules", []):
            st = "Installed" if py["installed"] else "Not installed"
            lines.append(f"| `python:{py['name']}` | `{py['category']}` | {st} | `{py.get('version') or '-'}` |")

        lines.extend(
            [
                "",
                "## Matrix Workload Readiness",
                "",
                "| Case ID | Suite | Kind | Ready | Profile | Missing / Hint |",
                "|---|---|---|---|---|---|",
            ]
        )
        for w in report.get("workloads", []):
            ready = "YES" if w["available"] else "NO"
            miss = ", ".join(w.get("missing_prereqs") or []) or "-"
            lines.append(
                f"| `{w['case_id']}` | `{w['suite']}` | `{w['kind']}` | **{ready}** | `{w.get('app_profile') or '-'}` | `{miss}` |"
            )

    elif mode == "dry-run":
        wc = report.get("watchdog_contract") or {}
        c = report.get("counts") or {}
        lines.extend(
            [
                f"- **Suite:** `{report.get('suite')}` (`planned={c.get('planned')}, ready={c.get('ready')}, missing_prereqs={c.get('missing_prereqs')}`)",
                f"- **Live GPU Submissions:** `{report.get('live_gpu_submissions', 0)}`",
                f"- **Wave32 Interlock Valid:** `{report.get('wave32_interlock_valid')}`",
                "",
                "## Pre/Post Hardware Watchdog Gates",
                "",
                f"- Fault sysctls (must remain delta == 0): `{', '.join(wc.get('fault_sysctls', []))}`",
                f"- Abort on any fault increment: `{wc.get('abort_on_any_fault_increment')}`",
                f"- Abort on WindowServer PID change: `{wc.get('abort_on_windowserver_pid_change')}`",
                f"- Mandatory Wave32 env: `{json.dumps(wc.get('mandatory_wave32_interlock', {}), sort_keys=True)}`",
                "",
                "## Planned Cases",
                "",
                "| Case ID | Suite | Ready | Env | Command | Thresholds |",
                "|---|---|---|---|---|---|",
            ]
        )
        for case in report.get("cases", []):
            env_str = " ".join(f"{k}={v}" for k, v in sorted((case.get("env") or {}).items())) or "-"
            cmd_str = " ".join(case.get("command") or []) or "(telemetry observer)"
            thr_str = json.dumps(case.get("thresholds") or {}, sort_keys=True)
            ready = "YES" if case["available"] else f"NO ({', '.join(case.get('missing_prereqs', []))})"
            lines.append(
                f"| `{case['case_id']}` | `{case['suite']}` | {ready} | `{env_str}` | `{cmd_str}` | `{thr_str}` |"
            )

    elif mode == "run":
        c = report.get("counts") or {}
        lines.extend(
            [
                f"- **Suite:** `{report.get('suite')}`",
                f"- **Refused:** `{report.get('refused')}`",
                f"- **Overall Passed:** `{report.get('passed')}` (Aborted: `{report.get('aborted')}`)",
            ]
        )
        if report.get("reason"):
            lines.append(f"- **Reason:** {report['reason']}")
        if report.get("abort_reason"):
            lines.append(f"- **Abort Reason:** {report['abort_reason']}")
        if c:
            lines.append(
                f"- **Counts:** PASS=`{c.get('PASS', 0)}` FAIL=`{c.get('FAIL', 0)}` SKIPPED=`{c.get('SKIPPED', 0)}` ABORTED=`{c.get('ABORTED', 0)}`"
            )
        lines.extend(
            [
                "",
                "## Case Results",
                "",
                "| Case ID | Suite | Status | Wall (s) | VRAM Delta | VCN Dec Delta | Notes / Failures |",
                "|---|---|---|---|---|---|---|",
            ]
        )
        for r in report.get("cases", []):
            wd = r.get("watchdog") or {}
            wall = (r.get("metrics") or {}).get("wall_sec", "-")
            vram_d = _fmt_mib(wd.get("vram_delta_bytes")) if wd else "-"
            vcn_d = wd.get("vcn_decodes_delta") if wd else "-"
            note = "; ".join(r.get("failures") or []) or r.get("reason") or "OK"
            lines.append(
                f"| `{r['case_id']}` | `{r['suite']}` | **{r['status']}** | `{wall}` | `{vram_d}` | `{vcn_d}` | {note} |"
            )

    lines.append("")
    return "\n".join(lines)


def write_sanitized_outputs(
    report: dict[str, Any],
    *,
    runner: CommandRunner | None = None,
    json_out: str | None = None,
    md_out: str | None = None,
    extra_usernames: tuple[str, ...] = (),
    extra_hostnames: tuple[str, ...] = (),
    extra_serials: tuple[str, ...] = (),
) -> tuple[dict[str, Any], str, str]:
    det_u, det_h, det_s = detect_local_pii_tokens(runner) if runner is not None else ((), (), ())
    users = tuple(sorted(set(det_u) | set(extra_usernames)))
    hosts = tuple(sorted(set(det_h) | set(extra_hostnames)))
    serials = tuple(sorted(set(det_s) | set(extra_serials)))

    sanitized = scrub_pii_obj(report, usernames=users, hostnames=hosts, serials=serials)
    json_text = scrub_pii_text(
        json.dumps(sanitized, indent=2, sort_keys=True) + "\n",
        usernames=users,
        hostnames=hosts,
        serials=serials,
    )
    md_text = scrub_pii_text(
        render_markdown(sanitized),
        usernames=users,
        hostnames=hosts,
        serials=serials,
    )

    if json_out:
        p = pathlib.Path(json_out)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json_text, encoding="utf-8")
    if md_out:
        p = pathlib.Path(md_out)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(md_text, encoding="utf-8")
    return sanitized, json_text, md_text


# --------------------------------------------------------------------------- #
# CLI Entry Point
# --------------------------------------------------------------------------- #

def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="nullarc_compat_matrix.py",
        description="NullArc Real-World App Compatibility & Stability Matrix Harness (stdlib-only Python 3).",
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument(
        "--inventory",
        action="store_true",
        help="Read-only inventory of installed real-world apps, CLIs, NVMTL profiles, and telemetry snapshot.",
    )
    mode.add_argument(
        "--dry-run",
        action="store_true",
        help="Print exact commands, Wave32 env vars, watchdog fault gates, and thresholds (0 GPU submits).",
    )
    mode.add_argument(
        "--run",
        action="store_true",
        help="Run a live suite (requires BOTH --i-understand-live-gpu AND --suite).",
    )

    parser.add_argument(
        "--i-understand-live-gpu",
        action="store_true",
        help="Explicit safety acknowledgement required for --run live GPU/VCN execution.",
    )
    parser.add_argument(
        "--suite",
        choices=("all",) + SUITE_ORDER,
        default="all",
        help="Workload suite to plan or run (default: all).",
    )
    parser.add_argument(
        "--case",
        action="append",
        default=[],
        help="Filter to one or more specific case IDs (repeatable).",
    )
    parser.add_argument(
        "--observe-sec",
        type=float,
        default=5.0,
        help="Observation window in seconds for observer/soak cases during --run (default: 5.0).",
    )
    parser.add_argument("--model-path", default=None, help="Optional GGUF model path for llama-bench case.")
    parser.add_argument("--media-file", default=None, help="Optional media clip path for ffmpeg VT and 4K VCN decode cases.")
    parser.add_argument(
        "--probe-dir",
        action="append",
        default=[],
        help=(
            "Additional directory to search for prebuilt/staged probe binaries "
            "(repeatable; checked before auto-discovered staged build directories)."
        ),
    )
    parser.add_argument(
        "--require-interactive",
        action="store_true",
        help=(
            "Fail interactive stream observer cases (e.g. video_uuremote_vcn_observer) "
            "instead of reporting SKIPPED when no active remote stream activity is observed."
        ),
    )
    parser.add_argument(
        "--app-profiles",
        default=DEFAULT_APP_PROFILES_PATH,
        help=f"Path to app-profiles.conf (default: {DEFAULT_APP_PROFILES_PATH}).",
    )
    parser.add_argument("--root", default="/", help="Optional root prefix for offline fake-root testing.")
    parser.add_argument(
        "--format",
        choices=("markdown", "json"),
        default="markdown",
        help="Stdout format (default: markdown).",
    )
    parser.add_argument(
        "--json",
        dest="json_flag",
        action="store_true",
        help="Shorthand alias for --format json.",
    )
    parser.add_argument("--json-out", default=None, help="Write sanitized JSON report to path.")
    parser.add_argument("--md-out", default=None, help="Write sanitized Markdown report to path.")
    return parser


def main(argv: Sequence[str] | None = None, *, runner: CommandRunner | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    if args.json_flag:
        args.format = "json"
    if runner is not None:
        cmd_runner = runner
        if args.probe_dir:
            cmd_runner.probe_dirs = tuple(
                dict.fromkeys(
                    [os.path.realpath(p) for p in args.probe_dir if p]
                    + list(cmd_runner.probe_dirs)
                )
            )
    else:
        default_repo = str(pathlib.Path(__file__).resolve().parent.parent)
        probe_dirs = tuple(
            dict.fromkeys(
                [os.path.realpath(p) for p in args.probe_dir if p]
                + list(discover_default_probe_dirs(default_repo))
            )
        )
        cmd_runner = CommandRunner(root=args.root, repo_root=default_repo, probe_dirs=probe_dirs)

    if args.inventory:
        report = collect_inventory(cmd_runner, app_profiles_path=args.app_profiles)
        _, json_text, md_text = write_sanitized_outputs(
            report, runner=cmd_runner, json_out=args.json_out, md_out=args.md_out
        )
        sys.stdout.write(json_text if args.format == "json" else md_text)
        return 0

    if args.dry_run:
        report = build_dry_run_report(
            cmd_runner,
            suite=args.suite,
            case_ids=args.case,
            model_path=args.model_path,
            media_file=args.media_file,
            app_profiles_path=args.app_profiles,
        )
        _, json_text, md_text = write_sanitized_outputs(
            report, runner=cmd_runner, json_out=args.json_out, md_out=args.md_out
        )
        sys.stdout.write(json_text if args.format == "json" else md_text)
        return 0 if report["wave32_interlock_valid"] else 1

    if args.run:
        if not args.i_understand_live_gpu:
            report = run_live_suite(
                cmd_runner,
                suite=args.suite,
                i_understand_live_gpu=False,
                case_ids=args.case,
                app_profiles_path=args.app_profiles,
            )
            _, json_text, md_text = write_sanitized_outputs(
                report, runner=cmd_runner, json_out=args.json_out, md_out=args.md_out
            )
            sys.stderr.write(
                "REFUSED: --run requires explicit --i-understand-live-gpu acknowledgement.\n"
            )
            sys.stdout.write(json_text if args.format == "json" else md_text)
            return 2

        report = run_live_suite(
            cmd_runner,
            suite=args.suite,
            i_understand_live_gpu=True,
            case_ids=args.case,
            observe_sec=args.observe_sec,
            model_path=args.model_path,
            media_file=args.media_file,
            require_interactive=args.require_interactive,
            app_profiles_path=args.app_profiles,
        )
        _, json_text, md_text = write_sanitized_outputs(
            report, runner=cmd_runner, json_out=args.json_out, md_out=args.md_out
        )
        sys.stdout.write(json_text if args.format == "json" else md_text)
        if report.get("refused"):
            return 2
        return 0 if report.get("passed") else 1

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
