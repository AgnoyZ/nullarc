#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline device-fixture harness for nullarc-ctl onboarding tests (Item 451).

Runs the bundled release `nullarc_ctl` package from a standalone extracted
release directory with a deterministic, stub-backed `common.CommandRunner`.
It is an offline test entrypoint only; production `tools/nullarc_ctl` code is
unchanged.

Safety / isolation invariants:
  * A deterministic device fixture file is REQUIRED. It must be valid JSON with
    the exact schema and contain a non-empty `ioreg_iopci` string with at least
    one valid PCI vendor/device pair. Missing or malformed fixtures fail closed
    before the CLI is called; there is no fallback to the host `ioreg` or
    `system_profiler` (or any other host command).
  * Every system command executed by the CLI goes through the stub recorder.
    The harness additionally guards `subprocess.run/Popen/call/...` and
    `os.system/popen`, recording any attempted host execution; no host
    executable is ever spawned.
  * Only an explicitly dry-run `setup` invocation is authorized. `--apply` or a
    missing `--dry-run` is refused before any probe command is issued.
  * A JSON record is always written when `--record` is supplied, including
    refused runs (empty command list, empty host_exec_attempts).
"""

from __future__ import annotations

import hashlib
import json
import os
import pathlib
import re
import sys

SCHEMA = "nullarc.offline-device-fixture/v1"
RECORD_SCHEMA = "nullarc.offline-setup-record/v1"

EXIT_REFUSED_MISSING_FIXTURE = 90
EXIT_REFUSED_INVALID_FIXTURE = 91
EXIT_REFUSED_UNAUTHORIZED = 92
EXIT_REFUSED_RELEASE = 93

DEFAULT_BOOT_ARGS = "alcid=11 phx780m=1 phx_uma_vram=2 -btleadv"
DEFAULT_CSR_ACTIVE = "csr-active-config\t03080000"


def _parse_iopci_ids(text: str) -> list[str]:
    ids: list[str] = []
    for block in re.split(r"(?=\+-o )", text):
        mv = re.search(r'"vendor-id"\s*=\s*<([0-9a-fA-F]+)>', block)
        md = re.search(r'"device-id"\s*=\s*<([0-9a-fA-F]+)>', block)
        if not (mv and md):
            continue
        try:
            vb = bytes.fromhex(mv.group(1))[:4].ljust(4, b"\x00")
            db = bytes.fromhex(md.group(1))[:4].ljust(4, b"\x00")
        except ValueError:
            continue
        ids.append(f"{int.from_bytes(vb, 'little'):04x}:{int.from_bytes(db, 'little'):04x}")
    return sorted(set(ids))


def _load_fixture(path_text: str | None) -> tuple[dict | None, str | None, str | None, list[str]]:
    """Return (fixture, refused_reason, detail, device_ids)."""
    if not path_text:
        return None, "missing_device_fixture", "no --fixture path supplied", []
    path = pathlib.Path(path_text)
    if not path.exists():
        return None, "missing_device_fixture", f"fixture not found: {path}", []
    if not path.is_file():
        return None, "invalid_device_fixture", "fixture path is not a regular file", []
    try:
        raw = path.read_bytes()
        data = json.loads(raw.decode("utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        return None, "invalid_device_fixture", f"invalid fixture JSON: {exc}", []
    if not isinstance(data, dict):
        return None, "invalid_device_fixture", "fixture root must be a JSON object", []
    if data.get("schema") != SCHEMA:
        return None, "invalid_device_fixture", f"fixture schema must be {SCHEMA!r}", []
    ioreg = data.get("ioreg_iopci")
    if not isinstance(ioreg, str) or not ioreg.strip():
        return None, "invalid_device_fixture", "fixture lacks non-empty string ioreg_iopci", []
    ids = _parse_iopci_ids(ioreg)
    if not ids:
        return None, "invalid_device_fixture", "fixture ioreg_iopci has no valid PCI vendor/device pair", []
    return data, None, None, ids


def _fixture_sha256(path_text: str | None) -> str | None:
    if not path_text:
        return None
    p = pathlib.Path(path_text)
    try:
        if p.is_file():
            return hashlib.sha256(p.read_bytes()).hexdigest()
    except OSError:
        return None
    return None


def _write_record(path_text: str, record: dict) -> None:
    path = pathlib.Path(path_text)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def _arg_value(args: list[str], name: str) -> str:
    for i, arg in enumerate(args):
        if arg == name and i + 1 < len(args):
            return args[i + 1]
        if arg.startswith(name + "="):
            return arg.split("=", 1)[1]
    return ""


def _parse_harness_argv(argv: list[str]) -> tuple[dict[str, str], list[str]]:
    opts: dict[str, str] = {}
    cli_args: list[str] = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--":
            cli_args = argv[i + 1:]
            break
        if a in ("--release-root", "--fixture", "--record"):
            if i + 1 >= len(argv):
                raise SystemExit(f"missing value for {a}")
            opts[a] = argv[i + 1]
            i += 2
            continue
        raise SystemExit(f"unknown harness option: {a}")
    return opts, cli_args


def main(argv: list[str] | None = None) -> int:
    opts, cli_args = _parse_harness_argv(list(argv if argv is not None else sys.argv[1:]))
    record_path = opts.get("--record")
    if not record_path:
        print("offline fixture harness requires --record PATH", file=sys.stderr)
        return 2
    release_root_text = opts.get("--release-root")
    fixture_path = opts.get("--fixture")

    record: dict = {
        "schema": RECORD_SCHEMA,
        "release_root": str(pathlib.Path(release_root_text).resolve()) if release_root_text else None,
        "fixture_path": str(pathlib.Path(fixture_path).resolve()) if fixture_path else None,
        "fixture_sha256": _fixture_sha256(fixture_path),
        "device_ids": [],
        "refused_reason": None,
        "refusal_detail": None,
        "authorized_offline_dry_run": False,
        "cli_module_file": None,
        "cli_args": cli_args,
        "commands": [],
        "host_exec_attempts": [],
        "result_rc": None,
    }

    def refuse(reason: str, detail: str, code: int) -> int:
        record["refused_reason"] = reason
        record["refusal_detail"] = detail
        record["result_rc"] = code
        _write_record(record_path, record)
        print(f"OFFLINE_FIXTURE_REFUSED reason={reason} detail={detail}", file=sys.stderr)
        return code

    # 1) Deterministic device fixture is mandatory and fail-closed.
    fixture, reason, detail, device_ids = _load_fixture(fixture_path)
    if fixture is None:
        return refuse(reason or "invalid_device_fixture", detail or "invalid fixture",
                      EXIT_REFUSED_MISSING_FIXTURE if reason == "missing_device_fixture"
                      else EXIT_REFUSED_INVALID_FIXTURE)
    record["device_ids"] = device_ids

    # 2) Offline harness authorization boundary: dry-run setup only, never --apply.
    if not release_root_text:
        return refuse("missing_release_root", "no --release-root supplied", EXIT_REFUSED_RELEASE)
    release_root = pathlib.Path(release_root_text).resolve()
    if not cli_args or cli_args[0] != "setup":
        return refuse("unsupported_subcommand",
                      "offline fixture harness only permits setup", EXIT_REFUSED_UNAUTHORIZED)
    if "--apply" in cli_args:
        return refuse("unauthorized_apply",
                      "--apply is not authorized in the offline fixture harness",
                      EXIT_REFUSED_UNAUTHORIZED)
    if "--dry-run" not in cli_args:
        return refuse("missing_dry_run",
                      "offline fixture harness requires explicit --dry-run",
                      EXIT_REFUSED_UNAUTHORIZED)
    record["authorized_offline_dry_run"] = True

    tools_dir = release_root / "tools"
    if not (tools_dir / "nullarc_ctl" / "nullarc_ctl.py").is_file():
        return refuse("invalid_release_root",
                      f"release root lacks bundled tools/nullarc_ctl: {release_root}",
                      EXIT_REFUSED_RELEASE)

    # 3) Guard against any host execution attempt before importing CLI modules.
    host_attempts: list[str] = record["host_exec_attempts"]

    def _deny_host_exec(*args, **kwargs):
        cmd = args[0] if args else kwargs.get("args", "")
        host_attempts.append(repr(cmd))
        raise RuntimeError("host command execution is forbidden in the offline fixture harness")

    import subprocess
    subprocess.run = _deny_host_exec
    subprocess.Popen = _deny_host_exec
    subprocess.call = _deny_host_exec
    subprocess.check_call = _deny_host_exec
    subprocess.check_output = _deny_host_exec
    os.system = _deny_host_exec
    os.popen = _deny_host_exec

    sys.path.insert(0, str(tools_dir))
    from nullarc_ctl import common  # noqa: E402
    from nullarc_ctl import nullarc_ctl as cli  # noqa: E402

    cli_file = pathlib.Path(common.__file__).resolve()
    try:
        cli_file.relative_to(release_root)
    except ValueError:
        return refuse("invalid_release_root",
                      f"imported nullarc_ctl from outside release root: {cli_file}",
                      EXIT_REFUSED_RELEASE)
    record["cli_module_file"] = str(cli_file)

    commands = record["commands"]

    def fixture_exec(argv_, timeout):
        cmd = [str(x) for x in argv_]
        prog = os.path.basename(cmd[0]) if cmd else ""
        source = "stub"
        ioreg_bin = os.environ.get("NULLARC_IOREG_BIN", "/usr/sbin/ioreg")
        if cmd and cmd[0] in ("/usr/sbin/ioreg", ioreg_bin) and "IOPCIDevice" in cmd:
            rc, out, err = 0, fixture["ioreg_iopci"].strip(), ""
            source = "device_fixture"
        elif prog == "ioreg":
            rc, out, err = 1, "", "ioreg class not supplied by offline device fixture"
            source = "refused_ioreg_class"
        elif prog == "system_profiler":
            rc, out, err = 1, "", "system_profiler disabled by offline device fixture"
            source = "refused_host_fallback"
        elif prog == "sw_vers":
            if "-productVersion" in cmd:
                rc, out, err = 0, "26.7.2", ""
            else:
                rc, out, err = 0, "25G332", ""
        elif prog == "uname":
            if "-r" in cmd:
                rc, out, err = 0, "25.6.0", ""
            elif "-m" in cmd:
                rc, out, err = 0, "x86_64", ""
            else:
                rc, out, err = 0, "Darwin Kernel Version 25.6.0", ""
        elif prog == "pgrep":
            rc, out, err = 0, "204", ""
        elif prog == "nvram":
            if "csr-active-config" in cmd:
                rc, out, err = 0, DEFAULT_CSR_ACTIVE, ""
            else:
                rc, out, err = 0, "boot-args\t" + DEFAULT_BOOT_ARGS, ""
        elif prog == "sysctl":
            oid = cmd[-1] if cmd else ""
            if oid == "kern.bootargs":
                rc, out, err = 0, DEFAULT_BOOT_ARGS, ""
            elif oid.startswith("debug.phx"):
                rc, out, err = 0, "0", ""
            else:
                rc, out, err = 1, "", f"offline fixture has no sysctl {oid}"
        elif prog == "csrutil":
            rc, out, err = 0, "System Integrity Protection status: enabled.", ""
        elif "codesign" in prog or prog == "plutil":
            rc, out, err = 0, "", ""
        elif prog == "bash":
            rc, out, err = 0, "", ""
        elif prog == "kmutil":
            rc, out, err = (
                0,
                "Usage: kmutil create [options]\n  -a, --arch <arch>\n  --help\n",
                "",
            )
        else:
            rc, out, err = 127, "", f"offline fixture has no stub for {prog}"
            source = "unhandled_refused"
        commands.append({
            "argv": cmd,
            "program": prog,
            "timeout": timeout,
            "rc": rc,
            "source": source,
        })
        return common.CmdResult(rc, out, err)

    runner = common.CommandRunner(root=_arg_value(cli_args, "--root"), exec_fn=fixture_exec)
    # Match the bundled wrapper's argv[0] so release auto-discovery resolves
    # the extracted release root exactly like `./nullarc-ctl setup ...`.
    sys.argv = [str(release_root / "nullarc-ctl")] + cli_args
    rc = 1
    try:
        rc = int(cli.main(cli_args, runner=runner))
    finally:
        record["result_rc"] = rc
        _write_record(record_path, record)
    return rc


if __name__ == "__main__":
    sys.exit(main())
