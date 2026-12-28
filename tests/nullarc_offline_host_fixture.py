#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Item 457 hostfix: explicit fixed-input host fixture + counting stubs + subprocess guard.

The fixture intentionally replaces only the deterministic read-only host queries
(ioreg/system_profiler/kextstat/kmutil/csrutil/sw_vers/uname/nvram/sysctl/pgrep)
used by the offline CI onboarding and VCN-browser suites.  Real release signing,
codesign verification, and deployment code paths are left untouched.

Fail-closed environment contract (test-only; production tools keep real paths
when the NULLARC_*_BIN hooks are unset):
  NULLARC_<TOOL>_BIN               executable counting stub (per tool)
  NULLARC_OFFLINE_HOST_FIXTURE     explicit JSON fixture path
  NULLARC_OFFLINE_HOST_CALL_LOG    JSONL call record written by stubs
  NULLARC_OFFLINE_HOST_GUARD       "1" enables absolute-host-path interception
  NULLARC_OFFLINE_HOST_GUARD_MODE  "block" (tests) or "intercept" (repro)
  NULLARC_OFFLINE_HOST_GUARD_LOG   JSONL guard event record
  NULLARC_OFFLINE_HOST_STUB_DIR    allowed stub directory (never intercepted)
  NULLARC_OFFLINE_HOST_HELPER_DIR  directory containing this module (for children)
  PYTHONUSERBASE                   temporary user-site containing sitecustomize.py
"""
from __future__ import annotations

import contextlib
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import uuid

SCHEMA = "nullarc.offline-host-fixture/v1"
HOST_TOOLS = (
    "ioreg", "system_profiler", "kextstat", "kmutil", "csrutil",
    "sw_vers", "uname", "nvram", "sysctl", "pgrep",
)
ENV_TOOL_NAMES = {
    "ioreg": "IOREG",
    "system_profiler": "SYSTEM_PROFILER",
    "kextstat": "KEXTSTAT",
    "kmutil": "KMUTIL",
    "csrutil": "CSRUTIL",
    "sw_vers": "SW_VERS",
    "uname": "UNAME",
    "nvram": "NVRAM",
    "sysctl": "SYSCTL",
    "pgrep": "PGREP",
}
EXIT_MISSING = 90
EXIT_CORRUPT = 91
EXIT_UNAUTHORIZED = 92


class FixtureRefused(RuntimeError):
    def __init__(self, reason: str, code: int, detail: str = ""):
        super().__init__(f"{reason}: {detail}" if detail else reason)
        self.reason = reason
        self.code = code
        self.detail = detail


class HostViolationError(RuntimeError):
    """Raised when an un-stubbed real host query is attempted under block mode."""


def _iopci_output(gpu_id: str = "1002:1900") -> str:
    vendor_hex, device_hex = gpu_id.split(":")
    v = int(vendor_hex, 16).to_bytes(4, "little").hex()
    d = int(device_hex, 16).to_bytes(4, "little").hex()
    return (
        "+-o AMDGPU@0 <class IOPCIDevice>\n"
        "    {\n"
        f'      "vendor-id" = <{v}>\n'
        f'      "device-id" = <{d}>\n'
        "    }\n"
    )


def default_fixture() -> dict:
    """Explicit deterministic fixed inputs for the two affected CI suites."""
    boot_args = "alcid=11 phx780m=1 phx_uma_vram=2 -btleadv"
    return {
        "schema": SCHEMA,
        "commands": {
            "ioreg": [
                {"args": ["-l", "-w0", "-r", "-c", "IOPCIDevice"], "rc": 0,
                 "stdout": _iopci_output("1002:1900"), "stderr": ""},
            ],
            "system_profiler": [
                {"args": ["SPDisplaysDataType"], "rc": 1, "stdout": "",
                 "stderr": "system_profiler disabled by offline host fixture\n"},
            ],
            "kextstat": [
                {"args": [], "rc": 0,
                 "stdout": (
                     "Index Refs Address Size Wired Name (Version) UUID <Linked Against>\n"
                     "  120 0 0x0 0x0 0x0 0x0 com.apple.driver.AppleACPIPlatform (6.0) "
                     "11111111-1111-1111-1111-111111111111 <1>\n"
                 ),
                 "stderr": ""},
            ],
            "kmutil": [
                {"args": ["showloaded"], "rc": 0, "stdout": "", "stderr": ""},
                {"args": ["showloaded", "--list-only"], "rc": 0, "stdout": "", "stderr": ""},
            ],
            "csrutil": [
                {"args": ["status"], "rc": 0,
                 "stdout": "System Integrity Protection status: enabled.\n", "stderr": ""},
            ],
            "sw_vers": [
                {"args": ["-productVersion"], "rc": 0, "stdout": "26.7.2\n", "stderr": ""},
                {"args": ["-buildVersion"], "rc": 0, "stdout": "25G332\n", "stderr": ""},
            ],
            "uname": [
                {"args": ["-r"], "rc": 0, "stdout": "25.6.0\n", "stderr": ""},
                {"args": ["-v"], "rc": 0, "stdout": "Darwin Kernel Version 25.6.0\n", "stderr": ""},
                {"args": ["-m"], "rc": 0, "stdout": "x86_64\n", "stderr": ""},
            ],
            "nvram": [
                {"args": ["boot-args"], "rc": 0,
                 "stdout": "boot-args\t" + boot_args + "\n", "stderr": ""},
                {"args": ["csr-active-config"], "rc": 0,
                 "stdout": "csr-active-config\t03080000\n", "stderr": ""},
            ],
            "sysctl": [
                {"args": ["-n", "kern.bootargs"], "rc": 0,
                 "stdout": boot_args + "\n", "stderr": ""},
            ],
            "pgrep": [
                {"args": ["-x", "WindowServer"], "rc": 0, "stdout": "204\n", "stderr": ""},
            ],
        },
    }


def validate_fixture_data(data) -> dict:
    if not isinstance(data, dict):
        raise FixtureRefused("corrupt_host_fixture", EXIT_CORRUPT, "root is not an object")
    if data.get("schema") != SCHEMA:
        raise FixtureRefused("corrupt_host_fixture", EXIT_CORRUPT,
                             f"schema must be {SCHEMA!r}")
    commands = data.get("commands")
    if not isinstance(commands, dict):
        raise FixtureRefused("corrupt_host_fixture", EXIT_CORRUPT, "commands is not an object")
    for tool, rules in commands.items():
        if not isinstance(tool, str) or not isinstance(rules, list) or not rules:
            raise FixtureRefused("corrupt_host_fixture", EXIT_CORRUPT, f"bad tool entry {tool!r}")
        for rule in rules:
            if not isinstance(rule, dict):
                raise FixtureRefused("corrupt_host_fixture", EXIT_CORRUPT, "bad rule")
            args = rule.get("args")
            rc = rule.get("rc")
            out = rule.get("stdout", "")
            err = rule.get("stderr", "")
            if (not isinstance(args, list) or any(not isinstance(a, str) for a in args)
                    or not isinstance(rc, int) or not isinstance(out, str)
                    or not isinstance(err, str)):
                raise FixtureRefused("corrupt_host_fixture", EXIT_CORRUPT,
                                     f"bad rule fields for {tool}")
    return data


def load_fixture(path_text: str | None) -> dict:
    if not path_text:
        raise FixtureRefused("missing_host_fixture", EXIT_MISSING, "no fixture path supplied")
    path = pathlib.Path(path_text)
    if not path.is_file() or not path.resolve().is_file():
        raise FixtureRefused("missing_host_fixture", EXIT_MISSING, f"fixture not found: {path}")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except Exception as exc:
        raise FixtureRefused("corrupt_host_fixture", EXIT_CORRUPT,
                             f"invalid JSON: {exc}") from exc
    return validate_fixture_data(data)


def resolve_response(fixture: dict, tool: str, args: list[str]) -> dict:
    if tool not in HOST_TOOLS:
        raise FixtureRefused("unauthorized_host_command", EXIT_UNAUTHORIZED,
                             f"tool not authorized by fixture: {tool}")
    rules = fixture["commands"].get(tool)
    if not rules:
        raise FixtureRefused("unauthorized_host_command", EXIT_UNAUTHORIZED,
                             f"tool not present in fixture: {tool}")
    for rule in rules:
        if rule["args"] == list(args):
            return rule
    raise FixtureRefused("unauthorized_host_command", EXIT_UNAUTHORIZED,
                         f"arguments not authorized for {tool}: {args!r}")


def _append_jsonl(path_text: str | None, event: dict) -> None:
    if not path_text:
        return
    path = pathlib.Path(path_text)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a", encoding="utf-8") as fh:
        fh.write(json.dumps(event, sort_keys=True) + "\n")


def read_events(path: pathlib.Path) -> list[dict]:
    if not path.is_file():
        return []
    out = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line:
            out.append(json.loads(line))
    return out


def summarize_calls(path: pathlib.Path) -> dict:
    events = read_events(path)
    by_tool: dict[str, int] = {}
    by_decision: dict[str, int] = {}
    for ev in events:
        by_tool[ev.get("tool", "?")] = by_tool.get(ev.get("tool", "?"), 0) + 1
        dec = ev.get("decision", "?")
        by_decision[dec] = by_decision.get(dec, 0) + 1
    return {"total": len(events), "by_tool": by_tool, "by_decision": by_decision}


_STUB_SOURCE = r'''#!/usr/bin/env python3
import json, os, pathlib, sys

SCHEMA = "nullarc.offline-host-fixture/v1"
EXIT_MISSING, EXIT_CORRUPT, EXIT_UNAUTHORIZED = 90, 91, 92


def append(logpath, event):
    if logpath:
        p = pathlib.Path(logpath)
        p.parent.mkdir(parents=True, exist_ok=True)
        with p.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(event, sort_keys=True) + "\n")


def main():
    tool = os.path.basename(sys.argv[0])
    argv = [tool] + sys.argv[1:]
    fixture_path = os.environ.get("NULLARC_OFFLINE_HOST_FIXTURE")
    log_path = os.environ.get("NULLARC_OFFLINE_HOST_CALL_LOG")
    base = {"tool": tool, "argv": argv, "pid": os.getpid(), "ppid": os.getppid(),
            "cwd": os.getcwd(), "source": "counting_stub"}
    if not log_path:
        sys.stderr.write("offline host stub: missing NULLARC_OFFLINE_HOST_CALL_LOG\n")
        return EXIT_MISSING
    if not fixture_path:
        append(log_path, {**base, "decision": "refused", "refused_reason": "missing_host_fixture",
                          "rc": EXIT_MISSING})
        sys.stderr.write("offline host stub: missing host fixture\n")
        return EXIT_MISSING
    p = pathlib.Path(fixture_path)
    if not p.is_file():
        append(log_path, {**base, "decision": "refused", "refused_reason": "missing_host_fixture",
                          "rc": EXIT_MISSING})
        sys.stderr.write(f"offline host stub: fixture not found: {fixture_path}\n")
        return EXIT_MISSING
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
        if not isinstance(data, dict) or data.get("schema") != SCHEMA or not isinstance(data.get("commands"), dict):
            raise ValueError("schema/commands invalid")
        commands = data["commands"]
        for t, rules in commands.items():
            if not isinstance(t, str) or not isinstance(rules, list) or not rules:
                raise ValueError(f"bad tool entry {t!r}")
            for rule in rules:
                if (not isinstance(rule, dict) or not isinstance(rule.get("args"), list)
                        or not isinstance(rule.get("rc"), int)
                        or not isinstance(rule.get("stdout", ""), str)
                        or not isinstance(rule.get("stderr", ""), str)):
                    raise ValueError("bad rule")
    except Exception as exc:
        append(log_path, {**base, "decision": "refused", "refused_reason": "corrupt_host_fixture",
                          "rc": EXIT_CORRUPT, "detail": str(exc)})
        sys.stderr.write(f"offline host stub: corrupt host fixture: {exc}\n")
        return EXIT_CORRUPT
    rules = commands.get(tool)
    rule = None
    if isinstance(rules, list):
        for cand in rules:
            if cand.get("args") == sys.argv[1:]:
                rule = cand
                break
    if rule is None:
        append(log_path, {**base, "decision": "refused", "refused_reason": "unauthorized_host_command",
                          "rc": EXIT_UNAUTHORIZED})
        sys.stderr.write(f"offline host stub: unauthorized command {argv!r}\n")
        return EXIT_UNAUTHORIZED
    append(log_path, {**base, "decision": "stub_served", "rc": rule["rc"]})
    sys.stdout.write(rule.get("stdout", ""))
    sys.stderr.write(rule.get("stderr", ""))
    return int(rule["rc"])


if __name__ == "__main__":
    raise SystemExit(main())
'''

_SITECUSTOMIZE_SOURCE = r'''# Item 457 hostfix test-only subprocess guard (PYTHONUSERBASE user-site).
import os, sys
if os.environ.get("NULLARC_OFFLINE_HOST_GUARD") == "1":
    _helper_dir = os.environ.get("NULLARC_OFFLINE_HOST_HELPER_DIR")
    if _helper_dir and _helper_dir not in sys.path:
        sys.path.insert(0, _helper_dir)
    try:
        import nullarc_offline_host_fixture as _hostfix
        _hostfix.install_process_guard()
    except Exception as _exc:
        sys.stderr.write(f"offline host guard failed to load: {_exc}\n")
        os._exit(91)
'''


def create_stub_environment(
    workdir: pathlib.Path,
    *,
    fixture_path: pathlib.Path | None = None,
    mode: str = "block",
    guard: bool = True,
) -> dict[str, str]:
    """Create counting stubs + user-site guard and return the env mapping."""
    workdir = pathlib.Path(workdir)
    bin_dir = workdir / "bin"
    userbase = workdir / "userbase"
    site_dir = userbase / "lib" / "python" / "site-packages"
    bin_dir.mkdir(parents=True, exist_ok=True)
    site_dir.mkdir(parents=True, exist_ok=True)
    if fixture_path is None:
        fixture_path = workdir / "host_fixture.json"
        fixture_path.write_text(json.dumps(default_fixture(), indent=2, sort_keys=True) + "\n",
                                encoding="utf-8")
    fixture_path = pathlib.Path(fixture_path)
    for tool in HOST_TOOLS:
        stub = bin_dir / tool
        stub.write_text(_STUB_SOURCE, encoding="utf-8")
        stub.chmod(0o755)
    (site_dir / "sitecustomize.py").write_text(_SITECUSTOMIZE_SOURCE, encoding="utf-8")
    env = {
        "NULLARC_OFFLINE_HOST_FIXTURE": str(fixture_path),
        "NULLARC_OFFLINE_HOST_CALL_LOG": str(workdir / "host_calls.jsonl"),
        "NULLARC_OFFLINE_HOST_GUARD": "1" if guard else "0",
        "NULLARC_OFFLINE_HOST_GUARD_MODE": mode,
        "NULLARC_OFFLINE_HOST_GUARD_LOG": str(workdir / "guard_events.jsonl"),
        "NULLARC_OFFLINE_HOST_STUB_DIR": str(bin_dir),
        "NULLARC_OFFLINE_HOST_HELPER_DIR": str(pathlib.Path(__file__).resolve().parent),
        "PYTHONUSERBASE": str(userbase),
        "PYTHONDONTWRITEBYTECODE": "1",
    }
    for tool, name in ENV_TOOL_NAMES.items():
        env[f"NULLARC_{name}_BIN"] = str(bin_dir / tool)
    return env


def install_test_environment() -> dict[str, str]:
    """Install explicit fixture + counting stubs + process guard for a test run."""
    wd_env = os.environ.get("NULLARC_OFFLINE_HOST_WORKDIR")
    if wd_env:
        workdir = pathlib.Path(wd_env)
        workdir.mkdir(parents=True, exist_ok=True)
    else:
        workdir = pathlib.Path(tempfile.mkdtemp(prefix="nullarc-offline-host-fixture-"))
    env = create_stub_environment(workdir)
    os.environ.update(env)
    install_process_guard()
    return env


_GUARD_INSTALLED = False
_ORIG = {}


def _load_guard_fixture(path_text: str | None) -> dict:
    return load_fixture(path_text)


def _classify_host_command(argv) -> tuple[str, list[str]] | None:
    if isinstance(argv, (str, bytes)):
        try:
            if isinstance(argv, bytes):
                argv = argv.decode("utf-8", "replace")
            parts = argv.split()
        except Exception:
            return None
    else:
        parts = [str(x) for x in argv]
    if not parts:
        return None
    exe = parts[0]
    base = os.path.basename(exe)
    if base not in HOST_TOOLS:
        return None
    if os.sep not in exe:
        # Bare command names may resolve to real host tools through PATH: intercept.
        return base, parts
    try:
        real = os.path.realpath(os.path.abspath(exe))
    except OSError:
        return base, parts
    allowed_roots = [os.path.realpath("/tmp"), "/private/tmp", "/var/folders", "/private/var/folders"]
    stub_dir = os.environ.get("NULLARC_OFFLINE_HOST_STUB_DIR")
    if stub_dir:
        allowed_roots.append(os.path.realpath(stub_dir))
    try:
        allowed_roots.append(os.path.realpath(tempfile.gettempdir()))
    except OSError:
        pass
    for root in allowed_roots:
        r = root.rstrip("/")
        if real == r or real.startswith(r + "/"):
            return None
    return base, parts


def _guard_event(event: dict) -> None:
    log_path = os.environ.get("NULLARC_OFFLINE_HOST_GUARD_LOG")
    if not log_path:
        return
    event = dict(event)
    event.setdefault("source", "guard")
    event.setdefault("pid", os.getpid())
    event.setdefault("ppid", os.getppid())
    event.setdefault("cwd", os.getcwd())
    _append_jsonl(log_path, event)


def _intercept_response(tool: str, argv: list[str]) -> tuple[int, str, str]:
    try:
        fixture = _load_guard_fixture(os.environ.get("NULLARC_OFFLINE_HOST_FIXTURE"))
        rule = resolve_response(fixture, tool, argv[1:])
        return int(rule["rc"]), rule.get("stdout", ""), rule.get("stderr", "")
    except FixtureRefused as exc:
        return exc.code, "", f"offline host guard refused {tool}: {exc.reason}\n"


class _FakePopen:
    def __init__(self, args, rc, stdout, stderr):
        self.args = args
        self.returncode = rc
        self.pid = 0
        self._out = stdout
        self._err = stderr

    def communicate(self, input=None, timeout=None):
        return self._out, self._err

    def wait(self, timeout=None):
        return self.returncode

    def poll(self):
        return self.returncode

    def kill(self):
        return None

    def terminate(self):
        return None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


def install_process_guard() -> None:
    """Patch subprocess/os execution in this process to intercept absolute host paths."""
    global _GUARD_INSTALLED
    if os.environ.get("NULLARC_OFFLINE_HOST_GUARD") != "1":
        return
    if _GUARD_INSTALLED:
        return
    if not os.environ.get("NULLARC_OFFLINE_HOST_GUARD_LOG"):
        raise RuntimeError("offline host guard requires NULLARC_OFFLINE_HOST_GUARD_LOG")
    mode = os.environ.get("NULLARC_OFFLINE_HOST_GUARD_MODE", "block")
    orig_run = subprocess.run
    orig_popen = subprocess.Popen
    orig_system = os.system
    orig_popen_os = os.popen
    _ORIG.update(run=orig_run, Popen=orig_popen, system=orig_system, popen=orig_popen_os)

    def handle(argv):
        hit = _classify_host_command(argv)
        if hit is None:
            return None
        tool, parts = hit
        if mode == "block":
            _guard_event({"tool": tool, "argv": parts, "decision": "blocked_violation",
                          "mode": mode, "rc": None})
            raise HostViolationError(f"blocked real host command under offline guard: {parts!r}")
        rc, out, err = _intercept_response(tool, parts)
        _guard_event({"tool": tool, "argv": parts,
                      "decision": "intercepted" if rc != 92 else "refused_unauthorized",
                      "mode": mode, "rc": rc})
        return rc, out, err

    def run_wrapper(args, *a, **kw):
        hit = handle(args)
        if hit is None:
            return orig_run(args, *a, **kw)
        rc, out, err = hit
        if kw.get("text") or kw.get("universal_newlines") or kw.get("encoding"):
            return subprocess.CompletedProcess(args, rc, out, err)
        return subprocess.CompletedProcess(args, rc, out.encode(), err.encode())

    def popen_wrapper(args, *a, **kw):
        hit = handle(args)
        if hit is None:
            return orig_popen(args, *a, **kw)
        rc, out, err = hit
        return _FakePopen(args, rc, out, err)

    def system_wrapper(command):
        hit = handle(command)
        if hit is None:
            return orig_system(command)
        return hit[0] << 8 if hit[0] >= 0 else hit[0]

    def popen_os_wrapper(cmd, mode_="r", buffering=-1):
        hit = handle(cmd)
        if hit is None:
            return orig_popen_os(cmd, mode_, buffering)
        return io.StringIO(hit[1])

    subprocess.run = run_wrapper
    subprocess.Popen = popen_wrapper
    os.system = system_wrapper
    os.popen = popen_os_wrapper
    _GUARD_INSTALLED = True


def reset_process_guard_for_test() -> None:
    """Restore original subprocess hooks (used only by the fixture self-tests)."""
    global _GUARD_INSTALLED
    if _GUARD_INSTALLED and _ORIG:
        subprocess.run = _ORIG["run"]
        subprocess.Popen = _ORIG["Popen"]
        os.system = _ORIG["system"]
        os.popen = _ORIG["popen"]
    _GUARD_INSTALLED = False
