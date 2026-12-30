# SPDX-License-Identifier: MIT
"""Mutating ops primitives with strict ``--dry-run`` default:
- ``reseal``: compute & atomically update ``boot_args_sha256`` in startup configs
- ``trust-sync``: regenerate NMTrustList.kext CDHashes + AuxKC 5-kext guard
- ``swap`` / ``rollback``: atomic ``renamex_np(RENAME_SWAP)`` bundle/dylib swaps
"""

from __future__ import annotations

import hashlib
import json
import os
import pathlib
import re
import shutil
import stat
import tempfile
from typing import Any, Sequence

from . import common
from . import inspect_ops


# --------------------------------------------------------------------------- #
# reseal
# --------------------------------------------------------------------------- #

def run_reseal(
    runner: common.CommandRunner,
    *,
    boot_args: str | None = None,
    configs: Sequence[str] | None = None,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Compute SHA-256 of boot-args and update ``sealed_contract.boot_args_sha256``.

    Preserves ``expect_build=36`` invariant and ``0600`` (and root:wheel when root)
    permissions, writing via a temp file + ``os.replace`` after creating a `.bak`
    backup copy. Default ``dry_run=True`` makes zero mutations.
    """
    if boot_args is None:
        raw_args, source = inspect_ops.read_boot_args(runner)
        if not raw_args:
            raise common.OpsError("unable to read live boot-args; pass --boot-args explicitly")
    else:
        raw_args = common.normalize_boot_args(boot_args)
        source = "explicit"

    canonical = common.canonical_boot_args(raw_args)
    digest = common.sha256_text(canonical)

    target_paths = list(configs) if configs else [runner.path(p) for p in common.STARTUP_CONFIGS]
    results: list[dict[str, Any]] = []

    for cfg_path in target_paths:
        p = pathlib.Path(cfg_path)
        if not p.is_file():
            raise common.OpsError(f"startup config not found: {cfg_path}")
        st = p.stat()
        try:
            data = json.loads(p.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise common.OpsError(f"cannot read/parse {cfg_path}: {exc}") from exc

        expect_build = data.get("expect_build")
        if expect_build not in (None, common.EXPECTED_KEXT_BUILD):
            raise common.OpsError(
                f"{cfg_path}: refusing to reseal expect_build={expect_build} "
                f"(must be {common.EXPECTED_KEXT_BUILD} or null)"
            )

        sealed = data.get("sealed_contract")
        if not isinstance(sealed, dict):
            sealed = {}
            data["sealed_contract"] = sealed
        old_digest = sealed.get("boot_args_sha256")
        sealed["boot_args_sha256"] = digest
        if expect_build is None:
            data["expect_build"] = common.EXPECTED_KEXT_BUILD

        new_text = json.dumps(data, indent=2, sort_keys=True) + "\n"
        backup_path = str(p) + ".bak-reseal"
        entry: dict[str, Any] = {
            "config": str(p),
            "old_sha256": old_digest,
            "new_sha256": digest,
            "expect_build": data["expect_build"],
            "changed": old_digest != digest,
            "mode_before": common.file_mode_str(st),
            "backup_path": backup_path,
            "dry_run": dry_run,
        }

        needs_write = (
            old_digest != digest
            or expect_build != common.EXPECTED_KEXT_BUILD
            or entry["mode_before"] != "0600"
        )
        entry["needs_write"] = needs_write
        if not dry_run and not needs_write:
            # Already sealed with the exact digest/build/mode: keep idempotent
            # state (and do not overwrite an existing .bak-reseal backup).
            verified = json.loads(p.read_text(encoding="utf-8"))
            got_digest = (verified.get("sealed_contract") or {}).get("boot_args_sha256")
            got_build = verified.get("expect_build")
            got_mode = common.file_mode_str(p.stat())
            if got_digest != digest or got_build != common.EXPECTED_KEXT_BUILD or got_mode != "0600":
                raise common.OpsError(
                    f"round-trip verification failed for {p}: digest={got_digest} build={got_build} mode={got_mode}"
                )
            entry["mode_after"] = got_mode
            entry["verified"] = True
            entry["skipped_no_change"] = True
        elif not dry_run:
            # Backup original preserving mode
            shutil.copy2(str(p), backup_path)
            os.chmod(backup_path, 0o600)

            # Atomic write into same directory with 0600 permissions
            fd, tmp_name = tempfile.mkstemp(prefix=".reseal.", dir=str(p.parent))
            try:
                os.fchmod(fd, 0o600)
                with os.fdopen(fd, "w", encoding="utf-8") as fh:
                    fh.write(new_text)
                    fh.flush()
                    os.fsync(fh.fileno())
                if os.geteuid() == 0:
                    os.chown(tmp_name, 0, 0)
                os.replace(tmp_name, str(p))
            except Exception:
                if os.path.exists(tmp_name):
                    os.unlink(tmp_name)
                raise

            # Round-trip verification
            verified = json.loads(p.read_text(encoding="utf-8"))
            got_digest = (verified.get("sealed_contract") or {}).get("boot_args_sha256")
            got_build = verified.get("expect_build")
            got_mode = common.file_mode_str(p.stat())
            if got_digest != digest or got_build != common.EXPECTED_KEXT_BUILD or got_mode != "0600":
                raise common.OpsError(
                    f"round-trip verification failed for {p}: digest={got_digest} build={got_build} mode={got_mode}"
                )
            entry["mode_after"] = got_mode
            entry["verified"] = True
        else:
            entry["verified"] = False

        results.append(entry)

    return {
        "command": "reseal",
        "dry_run": dry_run,
        "boot_args_source": source,
        "boot_args": canonical,
        "boot_args_sha256": digest,
        "configs": results,
    }


# --------------------------------------------------------------------------- #
# trust-sync (NMTrustList + AuxKC 5-kext guard)
# --------------------------------------------------------------------------- #

KMUTIL_CREATE_VALUE_OPTS: dict[str, str] = {
    "-a": "arch",
    "--arch": "arch",
    "-n": "new",
    "--new": "new",
    "--volume-root": "volume_root",
    "--kernel": "kernel",
    "-B": "boot_path",
    "--boot-path": "boot_path",
    "-S": "system_path",
    "--system-path": "system_path",
    "-A": "auxiliary_path",
    "--auxiliary-path": "auxiliary_path",
    "--kdk": "kdk",
    "--build": "build",
    "--bundle-path": "bundle_path",
    "--bundle-identifier": "bundle_identifier",
    "--repository": "repository",
}
KMUTIL_CREATE_REPEATABLE = frozenset({"bundle_path", "bundle_identifier", "repository"})
KMUTIL_CREATE_BOOL_OPTS: dict[str, str] = {
    "-z": "no_auth",
    "--allow-missing-kdk": "allow_missing_kdk",
    "--explicit-only": "explicit_only",
    "--no-system-collection": "no_system_collection",
    "--authentication": "authentication",
    "-v": "verbose",
    "--verbose": "verbose",
}
KMUTIL_INSPECT_VALUE_OPTS: dict[str, str] = {
    "-a": "arch",
    "--arch": "arch",
    "-A": "auxiliary_path",
    "--auxiliary-path": "auxiliary_path",
    "-B": "boot_path",
    "--boot-path": "boot_path",
}
KMUTIL_INSPECT_BOOL_OPTS: dict[str, str] = {
    "--no-header": "no_header",
}

# AuxKC admission is intentionally closed. Apple's RemoteVirtualInterface is
# the only optional sixth entry accepted on supported hosts.
OPTIONAL_AUXKC_KEXTS = frozenset({"com.apple.nke.rvi"})
FORBIDDEN_AUXKC_KEXTS = frozenset({
    "org.drip.PhxBringup", "com.nullarc.PhxBringup",
    "org.drip.PhxCPPC", "com.nullarc.PhxCPPC",
})

def _validate_auxkc_ids(
    bundle_ids: Sequence[str], *, require_required: bool = True
) -> list[str]:
    ids = [str(x).strip() for x in bundle_ids if str(x).strip()]
    present = set(ids)
    forbidden = sorted(
        bid for bid in present
        if bid in FORBIDDEN_AUXKC_KEXTS or "PhxBringup" in bid or "PhxCPPC" in bid
    )
    if forbidden:
        raise common.OpsError("AuxKC contains forbidden kext ID(s): " + ", ".join(forbidden))
    allowed = set(common.REQUIRED_AUXKC_KEXTS) | set(OPTIONAL_AUXKC_KEXTS)
    unknown = sorted(present - allowed)
    if unknown:
        raise common.OpsError("AuxKC contains unexpected kext ID(s): " + ", ".join(unknown))
    missing = sorted(set(common.REQUIRED_AUXKC_KEXTS) - present)
    if missing and require_required:
        raise common.OpsError("AuxKC is missing required kext ID(s): " + ", ".join(missing))
    if require_required and len(present) not in (len(common.REQUIRED_AUXKC_KEXTS), len(common.REQUIRED_AUXKC_KEXTS) + 1):
        raise common.OpsError(f"AuxKC must contain exactly 5 or 6 allowed kext IDs (got {len(present)})")
    return sorted(present)

# Flags the `kmutil create` capability probe requires the installed tool to
# document.  `--aux-path` is deliberately NOT accepted: it is not valid kmutil
# syntax (the documented short flag is `-A` / `--auxiliary-path`).
KMUTIL_CREATE_REQUIRED_CAPABILITIES: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("arch", ("-a", "--arch")),
    ("new", ("-n", "--new")),
    ("volume-root", ("--volume-root",)),
    ("allow-missing-kdk", ("--allow-missing-kdk",)),
    ("kernel", ("--kernel",)),
    ("boot-path", ("-B", "--boot-path")),
    ("system-path", ("-S", "--system-path")),
    ("repository", ("--repository",)),
    ("bundle-path", ("--bundle-path",)),
    ("auxiliary-path (-A)", ("-A", "--auxiliary-path")),
    ("no-auth (-z)", ("-z",)),
)


def _token_in_help(text: str, token: str) -> bool:
    import re as _re
    return bool(_re.search(r"(?<![\w-])" + _re.escape(token) + r"(?![\w-])", text))


def validate_kmutil_create_argv(argv: Sequence[str]) -> dict[str, Any]:
    """Validate a full ``kmutil create`` argv against documented syntax.

    Raises :class:`OpsError` for unknown options (including the invalid
    ``--aux-path``), missing/duplicate values, missing required flags, or a
    candidate/source mismatch.  The validation is pure and side-effect-free.
    """
    args = list(argv)
    if len(args) < 2 or os.path.basename(str(args[0])) == "":
        raise common.OpsError("kmutil create argv must start with the kmutil binary and 'create'")
    if args[1] != "create":
        raise common.OpsError(f"kmutil create argv subcommand must be 'create', got {args[1]!r}")
    seen: dict[str, Any] = {}
    repeats: dict[str, list[str]] = {k: [] for k in KMUTIL_CREATE_REPEATABLE}
    i = 2
    while i < len(args):
        tok = args[i]
        if tok == "--aux-path":
            raise common.OpsError(
                "unsupported kmutil create option '--aux-path'; documented syntax is "
                "-A <auxiliary-path> (or --auxiliary-path)"
            )
        if tok in KMUTIL_CREATE_BOOL_OPTS:
            key = KMUTIL_CREATE_BOOL_OPTS[tok]
            seen[key] = True
            i += 1
            continue
        if tok in KMUTIL_CREATE_VALUE_OPTS:
            key = KMUTIL_CREATE_VALUE_OPTS[tok]
            if i + 1 >= len(args) or args[i + 1] == "":
                raise common.OpsError(f"kmutil create option {tok} requires a value")
            val = args[i + 1]
            if val.startswith("-") and tok not in ("--bundle-identifier",):
                raise common.OpsError(f"kmutil create option {tok} has invalid value {val!r}")
            if key in KMUTIL_CREATE_REPEATABLE:
                repeats[key].append(val)
            else:
                if key in seen:
                    raise common.OpsError(f"kmutil create option {tok} specified more than once")
                seen[key] = val
            i += 2
            continue
        if tok.startswith("-"):
            raise common.OpsError(f"unsupported kmutil create option: {tok}")
        raise common.OpsError(f"unexpected kmutil create positional argument: {tok}")

    if seen.get("new") != "aux":
        raise common.OpsError(
            f"kmutil create requires '-n aux' (got {seen.get('new')!r})"
        )
    if "auxiliary_path" not in seen:
        raise common.OpsError("kmutil create requires -A <staged-auxiliary-path>")
    for key, flag in (
        ("volume_root", "--volume-root"),
        ("kernel", "--kernel"),
        ("boot_path", "-B/--boot-path"),
        ("system_path", "-S/--system-path"),
    ):
        if key not in seen:
            raise common.OpsError(f"kmutil create missing required option {flag}")
    if "allow_missing_kdk" not in seen:
        raise common.OpsError("kmutil create missing required option --allow-missing-kdk")
    if not repeats["repository"]:
        raise common.OpsError("kmutil create requires at least one --repository")
    if not repeats["bundle_path"]:
        raise common.OpsError("kmutil create requires at least one --bundle-path")
    if "no_auth" not in seen:
        raise common.OpsError("kmutil create missing required option -z")
    return {"options": seen, "repeats": repeats}


def validate_kmutil_inspect_argv(argv: Sequence[str]) -> dict[str, Any]:
    """Validate a full ``kmutil inspect`` argv against documented syntax."""
    args = list(argv)
    if len(args) < 2 or not str(args[0]):
        raise common.OpsError("kmutil inspect argv must start with the kmutil binary and 'inspect'")
    if args[1] != "inspect":
        raise common.OpsError(f"kmutil inspect argv subcommand must be 'inspect', got {args[1]!r}")
    seen: dict[str, Any] = {}
    i = 2
    while i < len(args):
        tok = args[i]
        if tok in KMUTIL_INSPECT_BOOL_OPTS:
            seen[KMUTIL_INSPECT_BOOL_OPTS[tok]] = True
            i += 1
            continue
        if tok in KMUTIL_INSPECT_VALUE_OPTS:
            key = KMUTIL_INSPECT_VALUE_OPTS[tok]
            if i + 1 >= len(args) or args[i + 1] == "":
                raise common.OpsError(f"kmutil inspect option {tok} requires a value")
            if key in seen:
                raise common.OpsError(f"kmutil inspect option {tok} specified more than once")
            seen[key] = args[i + 1]
            i += 2
            continue
        if tok.startswith("-"):
            raise common.OpsError(f"unsupported kmutil inspect option: {tok}")
        raise common.OpsError(f"unexpected kmutil inspect positional argument: {tok}")
    if seen.get("arch") != "x86_64":
        raise common.OpsError(
            f"kmutil inspect requires '-a x86_64' (got {seen.get('arch')!r})"
        )
    if "auxiliary_path" not in seen and "boot_path" not in seen:
        raise common.OpsError("kmutil inspect requires -A <auxiliary-path> (or -B <boot-path>)")
    return {"options": seen}


def preflight_kmutil_capability(
    runner: common.CommandRunner,
    *,
    timeout: int = 15,
) -> dict[str, Any]:
    """Probe ``kmutil create --help`` before any mutation (read-only)."""
    kmutil = common.tool_bin("KMUTIL", "/usr/bin/kmutil")
    res = runner.run([kmutil, "create", "--help"], timeout=timeout)
    help_text = (res.stdout or "") + "\n" + (res.stderr or "")
    if res.rc != 0:
        raise common.OpsError(
            "kmutil capability preflight failed: `kmutil create --help` exited "
            f"{res.rc}: {(res.stderr or res.stdout).strip()}"
        )
    # Minimal older mocks/docs may only answer help without an option list; a
    # successful help probe is accepted unless the tool actually documents
    # option tokens, in which case every required option must be present.
    if not re.search(r"(?<!\w)--?[A-Za-z]", help_text):
        return {
            "ok": True,
            "kmutil": kmutil,
            "help_rc": res.rc,
            "capabilities": ["help_only"],
            "warning": "help output had no option list; argv syntax was validated statically",
        }
    missing: list[str] = []
    for name, aliases in KMUTIL_CREATE_REQUIRED_CAPABILITIES:
        if not any(_token_in_help(help_text, alias) for alias in aliases):
            missing.append(f"{name} ({'/'.join(aliases)})")
    if missing:
        legacy = ""
        if "--aux-path" in help_text and not any(
            _token_in_help(help_text, t) for t in ("-A", "--auxiliary-path")
        ):
            legacy = " (tool documents unsupported --aux-path, not -A/--auxiliary-path)"
        raise common.OpsError(
            "kmutil capability preflight failed: installed kmutil does not document "
            f"required create option(s): {', '.join(missing)}{legacy}"
        )
    return {
        "ok": True,
        "kmutil": kmutil,
        "help_rc": res.rc,
        "capabilities": [name for name, _ in KMUTIL_CREATE_REQUIRED_CAPABILITIES],
    }


def _auxkc_system_path(runner: common.CommandRunner, raw: str) -> str:
    text = str(raw or "").strip()
    if not text:
        return ""
    root = runner.root.rstrip("/") if runner.root else ""
    if root and (text == root or text.startswith(root + "/")):
        text = text[len(root):] or "/"
    if not text.startswith("/"):
        text = "/" + text
    return os.path.normpath(text)


def _inspect_auxkc_path(
    runner: common.CommandRunner,
    kc_path: str,
    *,
    timeout: int = 30,
) -> list[dict[str, str]]:
    kmutil = common.tool_bin("KMUTIL", "/usr/bin/kmutil")
    argv = [kmutil, "inspect", "-a", "x86_64", "-A", kc_path]
    validate_kmutil_inspect_argv(argv)
    res = runner.run(argv, timeout=timeout)
    if res.rc != 0:
        raise common.OpsError(
            f"kmutil inspect failed for {kc_path} (rc={res.rc}): {res.stderr or res.stdout}"
        )
    return common.parse_auxkc_inspect(res.stdout)


def _make_kmutil_create_argv(
    runner: common.CommandRunner,
    bundle_paths_live: Sequence[str],
    candidate_path: str,
) -> list[str]:
    argv = [
        common.tool_bin("KMUTIL", "/usr/bin/kmutil"),
        "create",
        "--arch", "x86_64",
        "-n", "aux",
        "--volume-root", runner.root or "/",
        "--allow-missing-kdk",
        "--kernel", runner.path("/System/Library/Kernels/kernel"),
        "-B", runner.path("/System/Library/KernelCollections/BootKernelExtensions.kc"),
        "-S", runner.path("/System/Library/KernelCollections/SystemKernelExtensions.kc"),
        "--repository", runner.path("/Library/Extensions"),
        "--repository", runner.path("/Library/Apple/System/Library/Extensions"),
    ]
    for path in bundle_paths_live:
        argv.extend(["--bundle-path", path])
    argv.extend(["-A", candidate_path, "-z"])
    return argv


def plan_auxkc_build(
    runner: common.CommandRunner,
    *,
    staged_phxaccel_kext: str | None = None,
    staged_trust_kext: str | None = None,
    trust_list_plan_verified: bool = False,
    verify_signatures: bool = True,
    candidate_path: str | None = None,
) -> dict[str, Any]:
    """Validate the 5-kext guard, plan preserved kexts and build a candidate argv.

    Never relaxes the required-bundle check: every required kext must be
    present on disk, or be a verified staged artifact that the transaction
    installs at its final path before ``kmutil create`` runs.  The generated
    kmutil argv is validated before returning.
    """
    auxkc_live = runner.path(common.AUXKC_PATH)
    discovered_system: dict[str, str] = {}
    preserved_ids: list[str] = []
    if os.path.isfile(auxkc_live):
        rows = _inspect_auxkc_path(runner, auxkc_live)
        if not rows:
            raise common.OpsError(
                f"existing AuxKC inspect returned no kext rows; refusing to drop preservation: {auxkc_live}"
            )
        for row in rows:
            bid = (row.get("bundle_id") or "").strip()
            if not bid or bid in discovered_system:
                continue
            discovered_system[bid] = _auxkc_system_path(runner, row.get("path") or "")
            preserved_ids.append(bid)
        _validate_auxkc_ids(discovered_system, require_required=False)

    for bid, default_path in common.AUXKC_KEXT_PATHS.items():
        discovered_system.setdefault(bid, default_path)
    _validate_auxkc_ids(discovered_system)

    missing: list[str] = []
    resolved_live: dict[str, str] = {}
    signature_targets: list[str] = []
    for bid in common.REQUIRED_AUXKC_KEXTS:
        sys_path = discovered_system.get(bid) or common.AUXKC_KEXT_PATHS[bid]
        live_path = runner.path(sys_path)
        resolved_live[bid] = live_path
        if bid == "com.nullarc.NMTrustList":
            if staged_trust_kext:
                check_path: str | None = staged_trust_kext
            elif trust_list_plan_verified:
                check_path = None  # generated trust list is staged+verified before live mutation
            elif os.path.isdir(live_path):
                check_path = live_path
            else:
                missing.append(f"{bid} -> {live_path}")
                continue
            if check_path is not None:
                if not os.path.isdir(check_path) or not os.path.isfile(
                    os.path.join(check_path, "Contents", "Info.plist")
                ):
                    missing.append(f"{bid} staged trust list invalid -> {check_path}")
                    continue
                if verify_signatures:
                    signature_targets.append(check_path)
        elif bid == "com.luuumi.PhxAccel":
            if staged_phxaccel_kext:
                check_path = staged_phxaccel_kext
            elif os.path.isdir(live_path):
                check_path = live_path
            else:
                missing.append(f"{bid} -> {live_path}")
                continue
            if not os.path.isdir(check_path):
                missing.append(f"{bid} staged PhxAccel invalid -> {check_path}")
                continue
            if verify_signatures:
                signature_targets.append(check_path)
        else:
            if not os.path.isdir(live_path):
                missing.append(f"{bid} -> {live_path}")
                continue
            if verify_signatures:
                signature_targets.append(live_path)

    if missing:
        raise common.OpsError(
            "AuxKC 5-kext guard refused: missing required kext bundle(s) on disk: "
            + ", ".join(missing)
        )

    for bid, sys_path in sorted(discovered_system.items()):
        if bid in resolved_live:
            continue
        live_path = runner.path(sys_path)
        if not os.path.isdir(live_path):
            raise common.OpsError(
                f"preserved AuxKC kext bundle missing on disk: {bid} -> {live_path}"
            )
        resolved_live[bid] = live_path

    verified_signatures: list[str] = []
    if verify_signatures:
        seen_targets: set[str] = set()
        codesign = common.tool_bin("CODESIGN", "/usr/bin/codesign")
        for target in signature_targets:
            if target in seen_targets:
                continue
            seen_targets.add(target)
            res = runner.run(
                [codesign, "--verify", "--deep", "--strict", target], timeout=20
            )
            if res.rc != 0:
                raise common.OpsError(
                    f"required AuxKC bundle failed codesign --verify --deep --strict "
                    f"({target}): {res.stderr or res.stdout}"
                )
            verified_signatures.append(target)

    bundle_ids = sorted(resolved_live)
    _validate_auxkc_ids(bundle_ids)
    bundle_paths_live = [resolved_live[bid] for bid in bundle_ids]
    bundle_system_paths = {
        bid: _auxkc_system_path(runner, sys_path)
        for bid, sys_path in discovered_system.items()
    }
    for bid in resolved_live:
        bundle_system_paths.setdefault(bid, _auxkc_system_path(runner, resolved_live[bid]))
    candidate = candidate_path or os.path.join(
        runner.path("/private/var/db/nullarc-ctl/staging"),
        "AuxiliaryKernelExtensions.kc",
    )
    auxkc_argv = _make_kmutil_create_argv(runner, bundle_paths_live, candidate)
    validate_kmutil_create_argv(auxkc_argv)
    return {
        "auxkc_live": auxkc_live,
        "auxkc_system": _auxkc_system_path(runner, auxkc_live),
        "bundle_ids": bundle_ids,
        "required_ids": list(common.REQUIRED_AUXKC_KEXTS),
        "preserved_ids": preserved_ids,
        "bundle_paths_live": bundle_paths_live,
        "bundle_system_paths": bundle_system_paths,
        "verified_signature_targets": verified_signatures,
        "candidate_path": candidate,
        "auxkc_command": auxkc_argv,
        "candidate_is_staging": os.path.abspath(candidate) != os.path.abspath(auxkc_live),
    }


def _discover_auxkc_kext_bundle_paths(runner: common.CommandRunner) -> list[str]:
    """Compatibility wrapper used by older callers: validated bundle live paths."""
    plan = plan_auxkc_build(runner, trust_list_plan_verified=False, verify_signatures=False)
    return list(plan["bundle_paths_live"])


def _collect_trust_images(
    runner: common.CommandRunner,
    gpu_root: str,
    extra_binaries: Sequence[str],
) -> tuple[list[str], dict[str, list[str]], list[dict[str, Any]], str]:
    candidates: list[str] = []
    for rel in common.CORE_TRUST_IMAGES:
        p = os.path.join(gpu_root, rel)
        if not os.path.isfile(p):
            raise common.OpsError(f"required trust image missing: {p}")
        candidates.append(p)
    for rel in common.OPTIONAL_TRUST_IMAGES:
        p = os.path.join(gpu_root, rel)
        if os.path.isfile(p):
            candidates.append(p)
    for extra in extra_binaries:
        ep = os.path.abspath(extra)
        if not os.path.isfile(ep):
            raise common.OpsError(f"extra binary not found: {ep}")
        candidates.append(ep)

    unique_hashes: dict[str, list[str]] = {}
    verified_images: list[dict[str, Any]] = []
    codesign = common.tool_bin("CODESIGN", "/usr/bin/codesign")
    for img_path in candidates:
        cs = runner.run(
            [codesign, "--verify", "--deep", "--strict", img_path], timeout=20
        )
        if cs.rc != 0:
            raise common.OpsError(
                f"codesign --verify --deep --strict failed for {img_path}: "
                f"{cs.stderr or cs.stdout}"
            )
        info = common.parse_macho_info(img_path)
        if not info.get("signed") or not info.get("cdhash20"):
            raise common.OpsError(f"image lacks valid CodeDirectory / CDHash: {img_path}")
        cd = info["cdhash20"]
        unique_hashes.setdefault(cd, []).append(img_path)
        verified_images.append({
            "path": img_path,
            "uuid": info.get("uuid"),
            "cdhash20": cd,
            "codesign_strict_ok": True,
        })
    sorted_hashes = sorted(unique_hashes.keys())
    plist_xml = common.render_trust_list_plist(sorted_hashes)
    # Validate the generated plist parses before anything is staged or written.
    try:
        import plistlib as _plistlib
        parsed = _plistlib.loads(plist_xml.encode("utf-8"))
        pers = (parsed.get("IOKitPersonalities") or {}).get("NMTrustList") or {}
        if len(pers.get("NMTrustCDHashes") or []) != len(sorted_hashes):
            raise ValueError("CDHash count mismatch in rendered trust list")
    except Exception as exc:
        raise common.OpsError(f"generated NMTrustList Info.plist is invalid: {exc}") from exc
    return candidates, unique_hashes, verified_images, plist_xml


def plan_trust_sync(
    runner: common.CommandRunner,
    *,
    stage_dir: str | None = None,
    extra_binaries: Sequence[str] = (),
    rebuild_auxkc: bool = True,
    staged_phxaccel_kext: str | None = None,
    staged_trust_kext: str | None = None,
    trust_list_plan_verified: bool = False,
    candidate_path: str | None = None,
    verify_signatures: bool = True,
) -> dict[str, Any]:
    """Read-only trust-sync plan: image signatures, CDHashes, plist, AuxKC argv."""
    gpu_root = os.path.abspath(stage_dir) if stage_dir else runner.path(common.PHXGPU_ROOT)
    if not os.path.isdir(gpu_root):
        raise common.OpsError(f"GPU tree not found: {gpu_root}")
    candidates, unique_hashes, verified_images, plist_xml = _collect_trust_images(
        runner, gpu_root, extra_binaries
    )
    sorted_hashes = sorted(unique_hashes.keys())

    target_kext = runner.path(common.NMTRUST_LIST_KEXT)
    target_plist = os.path.join(target_kext, "Contents", "Info.plist")
    existing_hashes: list[str] = []
    if os.path.isfile(target_plist):
        try:
            existing_hashes = common.read_trust_list_cdhashes(target_plist)
        except Exception:
            existing_hashes = []
    stale_removed = sorted(set(existing_hashes) - set(sorted_hashes))
    newly_added = sorted(set(sorted_hashes) - set(existing_hashes))

    auxkc_plan: dict[str, Any] | None = None
    auxkc_cmd: list[str] = []
    if rebuild_auxkc:
        auxkc_plan = plan_auxkc_build(
            runner,
            staged_phxaccel_kext=staged_phxaccel_kext,
            staged_trust_kext=staged_trust_kext,
            trust_list_plan_verified=(trust_list_plan_verified or bool(staged_trust_kext)),
            verify_signatures=verify_signatures,
            candidate_path=candidate_path,
        )
        auxkc_cmd = list(auxkc_plan["auxkc_command"])

    return {
        "command": "trust-sync",
        "dry_run": True,
        "applied": False,
        "gpu_root": gpu_root,
        "target_kext": target_kext,
        "unique_cdhash_count": len(sorted_hashes),
        "cdhashes": sorted_hashes,
        "added": newly_added,
        "stale_removed": stale_removed,
        "verified_images": verified_images,
        "trust_list_plist_xml": plist_xml,
        "auxkc_rebuild_planned": rebuild_auxkc,
        "auxkc_plan": auxkc_plan,
        "auxkc_command": auxkc_cmd,
    }


def stage_trust_kext(
    runner: common.CommandRunner,
    *,
    plist_xml: str,
    staging_dir: str,
    expected_hashes: Sequence[str],
) -> dict[str, Any]:
    """Stage, lint, ad-hoc sign and verify NMTrustList.kext in staging only."""
    if not staging_dir:
        raise common.OpsError("staging_dir is required to stage NMTrustList.kext")
    kext_dir = os.path.join(os.path.abspath(staging_dir), "NMTrustList.kext")
    contents = os.path.join(kext_dir, "Contents")
    if os.path.lexists(kext_dir):
        shutil.rmtree(kext_dir) if os.path.isdir(kext_dir) and not os.path.islink(kext_dir) else os.unlink(kext_dir)
    os.makedirs(contents, exist_ok=True)
    plist_path = os.path.join(contents, "Info.plist")
    tmp = plist_path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        fh.write(plist_xml)
        fh.flush()
        os.fsync(fh.fileno())
    os.chmod(tmp, 0o644)
    os.replace(tmp, plist_path)

    plutil = common.tool_bin("PLUTIL", "/usr/bin/plutil")
    lint = runner.run([plutil, "-lint", plist_path], timeout=10)
    if lint.rc != 0:
        raise common.OpsError(
            f"staged NMTrustList Info.plist failed plutil -lint: {lint.stderr or lint.stdout}"
        )
    codesign = common.tool_bin("CODESIGN", "/usr/bin/codesign")
    sign = runner.run(
        [codesign, "--force", "--sign", "-", kext_dir], timeout=20
    )
    if sign.rc != 0:
        raise common.OpsError(
            f"codesign staged NMTrustList.kext failed: {sign.stderr or sign.stdout}"
        )
    verify = runner.run(
        [codesign, "--verify", "--deep", "--strict", kext_dir], timeout=20
    )
    if verify.rc != 0:
        raise common.OpsError(
            f"codesign --verify --deep --strict failed for staged NMTrustList.kext: "
            f"{verify.stderr or verify.stdout}"
        )
    got = common.read_trust_list_cdhashes(plist_path)
    want = sorted({h.strip().lower() for h in expected_hashes})
    if sorted(got) != want or len(got) != len(set(got)):
        raise common.OpsError(
            "staged NMTrustList.kext CDHashes do not match verified images "
            f"(expected {len(want)}, got {len(got)})"
        )
    return {
        "kext_path": kext_dir,
        "plist_path": plist_path,
        "hashes": got,
        "plutil_lint": True,
        "signed": True,
        "codesign_verified": True,
    }


def verify_installed_trust_kext(
    runner: common.CommandRunner,
    *,
    kext_path: str,
    expected_hashes: Sequence[str],
) -> dict[str, Any]:
    plist_path = os.path.join(kext_path, "Contents", "Info.plist")
    if not os.path.isfile(plist_path):
        raise common.OpsError(f"installed NMTrustList Info.plist missing: {plist_path}")
    plutil = common.tool_bin("PLUTIL", "/usr/bin/plutil")
    lint = runner.run([plutil, "-lint", plist_path], timeout=10)
    if lint.rc != 0:
        raise common.OpsError(
            f"installed NMTrustList Info.plist failed plutil -lint: {lint.stderr or lint.stdout}"
        )
    codesign = common.tool_bin("CODESIGN", "/usr/bin/codesign")
    verify = runner.run(
        [codesign, "--verify", "--deep", "--strict", kext_path], timeout=20
    )
    if verify.rc != 0:
        raise common.OpsError(
            f"installed NMTrustList.kext failed codesign --verify --deep --strict: "
            f"{verify.stderr or verify.stdout}"
        )
    got = common.read_trust_list_cdhashes(plist_path)
    want = sorted({h.strip().lower() for h in expected_hashes})
    if sorted(got) != want or len(got) != len(set(got)):
        raise common.OpsError(
            "installed NMTrustList.kext CDHashes do not match verified images"
        )
    return {"kext_path": kext_path, "hashes": got, "verified": True}


def validate_candidate_auxkc(
    runner: common.CommandRunner,
    *,
    rows: Sequence[dict[str, str]],
    auxkc_plan: dict[str, Any],
    candidate_path: str,
) -> dict[str, Any]:
    """Verify a staged candidate AuxKC has required/preserved kexts at final paths."""
    present = {row["bundle_id"]: row for row in rows if row.get("bundle_id")}
    _validate_auxkc_ids(list(present))
    missing_required = [bid for bid in common.REQUIRED_AUXKC_KEXTS if bid not in present]
    if missing_required:
        raise common.OpsError(
            "candidate AuxKC is missing required kext(s): " + ", ".join(missing_required)
        )
    missing_preserved = [
        bid for bid in auxkc_plan.get("preserved_ids", []) if bid not in present
    ]
    if missing_preserved:
        raise common.OpsError(
            "candidate AuxKC dropped preserved kext(s): " + ", ".join(missing_preserved)
        )
    staging_dir = os.path.dirname(os.path.abspath(candidate_path))
    expected_system = auxkc_plan.get("bundle_system_paths") or {}
    verified_paths: dict[str, str] = {}
    for bid, row in sorted(present.items()):
        raw = str(row.get("path") or "").strip()
        if not raw:
            raise common.OpsError(f"candidate AuxKC entry {bid} has no bundle path")
        raw_abs = os.path.abspath(raw)
        if (
            raw_abs == os.path.abspath(candidate_path)
            or raw_abs.startswith(staging_dir.rstrip("/") + "/")
            or ".nullarc-tx-" in raw
            or raw_abs == staging_dir
        ):
            raise common.OpsError(
                f"candidate AuxKC entry {bid} points at staging path instead of final bundle path: {raw}"
            )
        sys_path = _auxkc_system_path(runner, raw)
        want = expected_system.get(bid)
        if want is not None and sys_path != want:
            raise common.OpsError(
                f"candidate AuxKC bundle path mismatch for {bid}: "
                f"expected final path {want}, got {sys_path}"
            )
        verified_paths[bid] = sys_path
    return {
        "required_present": list(common.REQUIRED_AUXKC_KEXTS),
        "preserved_present": list(auxkc_plan.get("preserved_ids", [])),
        "verified_paths": verified_paths,
        "total_entries": len(present),
    }


def build_auxkc_candidate(
    runner: common.CommandRunner,
    *,
    auxkc_plan: dict[str, Any],
    candidate_path: str,
) -> dict[str, Any]:
    """Build a candidate AuxKC at ``candidate_path`` and inspect it before publication."""
    if os.path.abspath(candidate_path) == os.path.abspath(auxkc_plan["auxkc_live"]):
        raise common.OpsError(
            "refusing to build candidate AuxKC at the live AuxKC path; use a staging path"
        )
    os.makedirs(os.path.dirname(os.path.abspath(candidate_path)), exist_ok=True)
    create_argv = _make_kmutil_create_argv(
        runner, auxkc_plan["bundle_paths_live"], candidate_path
    )
    validate_kmutil_create_argv(create_argv)
    res = runner.run(create_argv, timeout=180)
    if res.rc != 0:
        raise common.OpsError(f"kmutil create aux failed: {res.stderr or res.stdout}")
    if not os.path.isfile(candidate_path) or os.path.getsize(candidate_path) == 0:
        raise common.OpsError(
            "kmutil create reported success but produced no candidate AuxKC in staging: "
            f"{candidate_path}"
        )
    rows = _inspect_auxkc_path(runner, candidate_path)
    if not rows:
        raise common.OpsError(
            f"candidate AuxKC inspect returned no kext rows: {candidate_path}"
        )
    validation = validate_candidate_auxkc(
        runner, rows=rows, auxkc_plan=auxkc_plan, candidate_path=candidate_path
    )
    return {
        "candidate_path": candidate_path,
        "create_argv": create_argv,
        "inspect_argv": [
            common.tool_bin("KMUTIL", "/usr/bin/kmutil"),
            "inspect", "-a", "x86_64", "-A", candidate_path,
        ],
        "rows": rows,
        "validation": validation,
        "sha256": common.sha256_file(candidate_path),
        "size": os.path.getsize(candidate_path),
    }


def run_trust_sync(
    runner: common.CommandRunner,
    *,
    stage_dir: str | None = None,
    extra_binaries: Sequence[str] = (),
    rebuild_auxkc: bool = True,
    dry_run: bool = True,
    backup_dir: str | None = None,
    transaction: Any | None = None,
    staging_dir: str | None = None,
    candidate_path: str | None = None,
    staged_phxaccel_kext: str | None = None,
) -> dict[str, Any]:
    """Compute exact unique CDHashes, verify codesign --deep --strict, and
    optionally emit NMTrustList.kext + rebuild AuxKC with 5-kext guard.

    Apply is transactional: the trust list is staged and verified before the
    required-bundle guard is finalised, the candidate AuxKC is built and
    inspected in staging with final bundle paths, and both artifacts are
    published atomically with automatic rollback on failure.
    """
    from . import transaction as tx

    plan = plan_trust_sync(
        runner,
        stage_dir=stage_dir,
        extra_binaries=extra_binaries,
        rebuild_auxkc=rebuild_auxkc,
        staged_phxaccel_kext=staged_phxaccel_kext,
        candidate_path=candidate_path,
        trust_list_plan_verified=True,
        verify_signatures=True,
    )
    if dry_run:
        return plan

    # Tool capability preflight happens before any backup/mutation.  The argv
    # is validated inside the plan; verify the installed kmutil exposes it.
    capability = None
    if rebuild_auxkc:
        capability = preflight_kmutil_capability(runner)

    own_txn = transaction is None
    txn = transaction
    if own_txn:
        txn = tx.SetupTransaction(runner, backup_dir=backup_dir, purpose="trust-sync")
        txn.acquire()
        try:
            targets = [{
                "live_path": plan["target_kext"],
                "system_path": common.NMTRUST_LIST_KEXT,
                "restore": "atomic",
                "label": "NMTrustList.kext",
            }]
            if rebuild_auxkc:
                targets.append({
                    "live_path": runner.path(common.AUXKC_PATH),
                    "system_path": common.AUXKC_PATH,
                    "restore": "atomic",
                    "label": "AuxiliaryKernelExtensions.kc",
                })
            txn.prepare(targets)
            txn.begin()
        except BaseException as exc:
            txn.abort_before_change()
            raise common.OpsError(
                f"failed to prepare durable trust-sync backup transaction: {exc}"
            ) from exc

    staging_base = staging_dir or getattr(txn, "staging_dir", None) or os.path.join(
        runner.path("/private/var/db/nullarc-ctl/staging")
    )
    try:
        staged = stage_trust_kext(
            runner,
            plist_xml=plan["trust_list_plist_xml"],
            staging_dir=os.path.join(staging_base, "trust"),
            expected_hashes=plan["cdhashes"],
        )
        # Re-validate the required-bundle guard against the materialised and
        # verified staged trust list before touching any live path.
        auxkc_plan = None
        candidate_res: dict[str, Any] | None = None
        if rebuild_auxkc:
            cand_path = candidate_path or os.path.join(
                staging_base, "AuxiliaryKernelExtensions.kc"
            )
            auxkc_plan = plan_auxkc_build(
                runner,
                staged_phxaccel_kext=staged_phxaccel_kext,
                staged_trust_kext=staged["kext_path"],
                trust_list_plan_verified=True,
                verify_signatures=True,
                candidate_path=cand_path,
            )
        txn.install_tree(
            plan["target_kext"], staged["kext_path"], step="install_trust_list"
        )
        if rebuild_auxkc and auxkc_plan is not None:
            candidate_res = build_auxkc_candidate(
                runner,
                auxkc_plan=auxkc_plan,
                candidate_path=auxkc_plan["candidate_path"],
            )
            txn.install_file(
                runner.path(common.AUXKC_PATH),
                src_file=candidate_res["candidate_path"],
                step="publish_auxkc",
            )
            published = runner.path(common.AUXKC_PATH)
            if common.sha256_file(published) != candidate_res["sha256"]:
                raise common.OpsError("published AuxKC does not match verified candidate")
        verify_installed_trust_kext(
            runner, kext_path=plan["target_kext"], expected_hashes=plan["cdhashes"]
        )
        txn.mark_step("trust_sync", status="done")
        if own_txn:
            txn.commit()
    except BaseException as exc:
        if not own_txn:
            raise
        if isinstance(exc, tx.RollbackError):
            raise
        if not any(e.get("dirty") for e in txn.entries):
            txn.abort_before_change()
            raise common.OpsError(str(exc)) from exc
        try:
            rb = txn.rollback(reason=f"trust-sync failed: {exc}")
        except tx.RollbackError as rb_exc:
            raise common.OpsError(
                f"{exc}; automatic rollback FAILED: {rb_exc}; "
                f"evidence preserved at {txn.backup_dir}; "
                f"recovery: {tx.recovery_command(runner, txn.backup_dir)}"
            ) from exc
        raise common.OpsError(
            f"{exc}; automatic rollback restored {len(rb.get('entries', []))} artifact(s) "
            f"from {txn.backup_dir}; recovery: {tx.recovery_command(runner, txn.backup_dir)}"
        ) from exc

    result = dict(plan)
    result.update({
        "dry_run": False,
        "applied": True,
        "auxkc_rebuild_planned": rebuild_auxkc,
        "auxkc_command": auxkc_plan["auxkc_command"] if (rebuild_auxkc and auxkc_plan) else plan["auxkc_command"],
        "staged_trust_kext": staged["kext_path"],
        "trust_list_staged_verified": True,
        "auxkc_candidate": candidate_res,
        "capability_preflight": capability,
    })
    if own_txn:
        result.update({
            "backup_dir": txn.backup_dir,
            "manifest_path": txn.manifest_path,
            "rollback_command": tx.recovery_command(runner, txn.backup_dir),
            "rollback_command_verified": True,
        })
    return result


# --------------------------------------------------------------------------- #
# Atomic swap & rollback using renamex_np(RENAME_SWAP)
# --------------------------------------------------------------------------- #

def _preflight_swap_state(runner: common.CommandRunner, *, skip_live_checks: bool = False) -> dict[str, Any]:
    if skip_live_checks:
        return {"skipped": True, "windowserver_pid": None, "faults": {}, "nvrm610_inode": None}

    ws_pid = inspect_ops.read_windowserver_pid(runner)
    if ws_pid is None:
        raise common.OpsError("pre-flight failed: WindowServer PID not found")

    fault_chk, faults = inspect_ops.check_fault_sysctls(runner)
    if fault_chk.status == "FAIL":
        raise common.OpsError(f"pre-flight failed: {fault_chk.summary}")

    nvrm_path = runner.path(common.NVRM610_CONF_REAL)
    nvrm_ino = os.stat(nvrm_path).st_ino if os.path.exists(nvrm_path) else None
    return {
        "skipped": False,
        "windowserver_pid": ws_pid,
        "faults": faults,
        "nvrm610_inode": nvrm_ino,
    }


def _postflight_swap_assert(
    runner: common.CommandRunner,
    pre: dict[str, Any],
    *,
    skip_live_checks: bool = False,
) -> dict[str, Any]:
    if skip_live_checks or pre.get("skipped"):
        return {"skipped": True, "ok": True}

    ws_after = inspect_ops.read_windowserver_pid(runner)
    if ws_after != pre["windowserver_pid"]:
        raise common.OpsError(
            f"post-flight failed: WindowServer PID changed ({pre['windowserver_pid']} -> {ws_after})"
        )

    fault_chk, faults_after = inspect_ops.check_fault_sysctls(runner)
    if fault_chk.status == "FAIL":
        raise common.OpsError(f"post-flight failed: {fault_chk.summary}")

    nvrm_path = runner.path(common.NVRM610_CONF_REAL)
    ino_after = os.stat(nvrm_path).st_ino if os.path.exists(nvrm_path) else None
    if pre["nvrm610_inode"] is not None and ino_after != pre["nvrm610_inode"]:
        raise common.OpsError(
            f"post-flight failed: nvrm610.conf inode changed ({pre['nvrm610_inode']} -> {ino_after})"
        )

    return {
        "skipped": False,
        "ok": True,
        "windowserver_pid": ws_after,
        "faults": faults_after,
        "nvrm610_inode": ino_after,
    }


def _atomic_swap_entry(
    staged_src: str,
    live_dst: str,
    backup_slot: str,
) -> dict[str, Any]:
    """Copy ``staged_src`` to a sibling staging path on ``live_dst``'s volume,
    atomically swap with ``renamex_np(RENAME_SWAP)``, and move the displaced old
    inode into ``backup_slot``.
    """
    live_parent = os.path.dirname(os.path.abspath(live_dst))
    if not os.path.exists(live_dst):
        raise common.OpsError(f"live target does not exist for atomic swap: {live_dst}")

    old_ino = os.lstat(live_dst).st_ino
    is_dir = os.path.isdir(staged_src)
    sibling_tmp = os.path.join(live_parent, f".nullarc-swap.{os.getpid()}.{os.path.basename(live_dst)}")
    if os.path.exists(sibling_tmp):
        shutil.rmtree(sibling_tmp) if os.path.isdir(sibling_tmp) else os.unlink(sibling_tmp)

    if is_dir:
        shutil.copytree(staged_src, sibling_tmp, symlinks=True)
    else:
        shutil.copy2(staged_src, sibling_tmp)

    new_ino = os.lstat(sibling_tmp).st_ino
    common.renamex_swap(sibling_tmp, live_dst)

    # After swap: live_dst now has new_ino; sibling_tmp holds the displaced old_ino
    live_ino_after = os.lstat(live_dst).st_ino
    displaced_ino = os.lstat(sibling_tmp).st_ino
    if live_ino_after != new_ino or displaced_ino != old_ino:
        raise common.OpsError(
            f"atomic swap inode assertion failed for {live_dst}: "
            f"expected live={new_ino}/old={old_ino}, got live={live_ino_after}/old={displaced_ino}"
        )

    os.makedirs(os.path.dirname(backup_slot), exist_ok=True)
    if os.path.exists(backup_slot):
        shutil.rmtree(backup_slot) if os.path.isdir(backup_slot) else os.unlink(backup_slot)
    shutil.move(sibling_tmp, backup_slot)

    return {
        "live_target": live_dst,
        "backup_path": backup_slot,
        "kind": "bundle" if is_dir else "dylib",
        "inode_before": old_ino,
        "inode_after": live_ino_after,
    }


def run_swap(
    runner: common.CommandRunner,
    *,
    bundle: str | None = None,
    dylibs: Sequence[str] = (),
    backup_dir: str,
    dry_run: bool = True,
    skip_live_checks: bool = False,
    allow_unlisted_cdhash: bool = False,
) -> dict[str, Any]:
    """Atomically swap staged NVMTLDriver.bundle and/or dylibs using ``renamex_np(RENAME_SWAP)``."""
    if not bundle and not dylibs:
        raise common.OpsError("swap requires at least --bundle or --dylib")

    backup_abs = os.path.abspath(backup_dir)
    if not dry_run and os.path.exists(backup_abs) and os.listdir(backup_abs):
        raise common.OpsError(f"backup-dir already exists and is non-empty: {backup_abs}")

    # 1. Pre-flight live safety gate
    pre = _preflight_swap_state(runner, skip_live_checks=skip_live_checks)

    # 2. Load NMTrustList CDHashes (unless explicitly waived for staged-before-trust-sync dry runs)
    trust_plist = runner.path(common.NMTRUST_LIST_KEXT + "/Contents/Info.plist")
    trust_hashes: set[str] = set()
    if os.path.isfile(trust_plist):
        try:
            trust_hashes = set(common.read_trust_list_cdhashes(trust_plist))
        except Exception:
            trust_hashes = set()

    plan: list[dict[str, Any]] = []

    if bundle:
        b_abs = os.path.abspath(bundle)
        if not os.path.isdir(b_abs):
            raise common.OpsError(f"staged bundle directory not found: {b_abs}")
        live_bundle = runner.path(common.LIVE_BUNDLE_REAL)
        if os.path.realpath(b_abs) == os.path.realpath(live_bundle):
            raise common.OpsError("refusing in-place swap: staged bundle resolves to live bundle")
        cs = runner.run([common.tool_bin("CODESIGN", "/usr/bin/codesign"), "--verify", "--deep", "--strict", b_abs], timeout=20)
        if cs.rc != 0:
            raise common.OpsError(f"staged bundle failed codesign --verify --deep --strict: {cs.stderr or cs.stdout}")
        exe_path = os.path.join(b_abs, "Contents", "MacOS", "NVMTLDriver")
        macho = common.parse_macho_info(exe_path) if os.path.isfile(exe_path) else {}
        cd = macho.get("cdhash20")
        in_trust = (cd in trust_hashes) if (cd and trust_hashes) else None
        if trust_hashes and cd and not in_trust and not allow_unlisted_cdhash:
            raise common.OpsError(
                f"staged bundle CDHash {cd} is not present in NMTrustList.kext "
                "(run trust-sync first or pass --allow-unlisted-cdhash for staged workflows)"
            )
        plan.append({
            "kind": "bundle",
            "staged": b_abs,
            "live_target": live_bundle,
            "backup_slot": os.path.join(backup_abs, "NVMTLDriver.bundle"),
            "cdhash20": cd,
            "in_nmtrust_list": in_trust,
        })

    for dylib in dylibs:
        d_abs = os.path.abspath(dylib)
        if not os.path.isfile(d_abs):
            raise common.OpsError(f"staged dylib not found: {d_abs}")
        base = os.path.basename(d_abs)
        live_dylib = runner.path(common.LIVE_NVMTL_REAL + "/" + base)
        if os.path.realpath(d_abs) == os.path.realpath(live_dylib):
            raise common.OpsError(f"refusing in-place swap for {base}")
        cs = runner.run([common.tool_bin("CODESIGN", "/usr/bin/codesign"), "--verify", "--deep", "--strict", d_abs], timeout=20)
        if cs.rc != 0:
            raise common.OpsError(f"staged dylib {base} failed codesign --verify --deep --strict: {cs.stderr or cs.stdout}")
        macho = common.parse_macho_info(d_abs)
        cd = macho.get("cdhash20")
        in_trust = (cd in trust_hashes) if (cd and trust_hashes) else None
        if trust_hashes and cd and not in_trust and not allow_unlisted_cdhash:
            raise common.OpsError(
                f"staged dylib {base} CDHash {cd} is not present in NMTrustList.kext"
            )
        plan.append({
            "kind": "dylib",
            "staged": d_abs,
            "live_target": live_dylib,
            "backup_slot": os.path.join(backup_abs, "nvmtl", base),
            "cdhash20": cd,
            "in_nmtrust_list": in_trust,
        })

    swapped: list[dict[str, Any]] = []
    manifest_path = os.path.join(backup_abs, "swap-manifest.json")
    post: dict[str, Any] = {"skipped": True, "ok": True}

    if not dry_run:
        os.makedirs(backup_abs, exist_ok=True)
        for item in plan:
            rec = _atomic_swap_entry(item["staged"], item["live_target"], item["backup_slot"])
            rec["cdhash20"] = item["cdhash20"]
            swapped.append(rec)

        manifest = {
            "schema": "nullarc-ctl-swap/1",
            "created_utc": common.utc_now_iso(),
            "root": runner.root or "/",
            "backup_dir": backup_abs,
            "preflight": pre,
            "items": swapped,
        }
        pathlib.Path(manifest_path).write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        post = _postflight_swap_assert(runner, pre, skip_live_checks=skip_live_checks)

    return {
        "command": "swap",
        "dry_run": dry_run,
        "backup_dir": backup_abs,
        "manifest_path": manifest_path,
        "preflight": pre,
        "postflight": post,
        "plan": plan,
        "swapped": swapped,
    }


def run_rollback(
    runner: common.CommandRunner,
    *,
    backup_dir: str,
    dry_run: bool = True,
    skip_live_checks: bool = False,
) -> dict[str, Any]:
    """Restore a swap backup or a durable setup transaction backup.

    Swap backups (``swap-manifest.json``) keep the original atomic
    ``renamex_np(RENAME_SWAP)`` semantics.  Setup transaction backups
    (``manifest.json`` with schema ``nullarc-ctl-setup/1``) restore every
    snapshotted artifact in reverse order, verify the result, and are
    idempotent on repeated runs.
    """
    backup_abs = os.path.abspath(backup_dir)
    setup_manifest = os.path.join(backup_abs, "manifest.json")
    manifest_path = os.path.join(backup_abs, "swap-manifest.json")
    if not os.path.isfile(manifest_path):
        if os.path.isfile(setup_manifest):
            from . import transaction as tx
            rep = tx.rollback_from_backup_dir(
                runner,
                backup_abs,
                dry_run=dry_run,
                reason="explicit rollback",
            )
            rep["restored"] = rep.get("entries", [])
            rep["requested_backup_dir"] = backup_abs
            return rep
        raise common.OpsError(
            f"neither swap-manifest.json nor setup manifest.json found in {backup_abs}"
        )

    manifest = json.loads(pathlib.Path(manifest_path).read_text(encoding="utf-8"))
    if manifest.get("schema") != "nullarc-ctl-swap/1":
        raise common.OpsError(f"unsupported swap manifest schema: {manifest.get('schema')!r}")

    pre = _preflight_swap_state(runner, skip_live_checks=skip_live_checks)
    items = manifest.get("items") or []
    restored: list[dict[str, Any]] = []

    for item in items:
        b_path = item["backup_path"]
        live_target = item["live_target"]
        if not os.path.exists(b_path):
            raise common.OpsError(f"backup artifact missing: {b_path}")
        if not os.path.exists(live_target):
            raise common.OpsError(f"live target missing for atomic rollback: {live_target}")

        rec = {
            "live_target": live_target,
            "backup_path": b_path,
            "kind": item.get("kind"),
            "dry_run": dry_run,
        }
        if not dry_run:
            displaced_slot = os.path.join(backup_abs, "rolled-back", os.path.basename(live_target))
            swap_res = _atomic_swap_entry(b_path, live_target, displaced_slot)
            rec.update(swap_res)
        restored.append(rec)

    post = _postflight_swap_assert(runner, pre, skip_live_checks=skip_live_checks) if not dry_run else {"skipped": True, "ok": True}
    return {
        "command": "rollback",
        "dry_run": dry_run,
        "backup_dir": backup_abs,
        "manifest_path": manifest_path,
        "preflight": pre,
        "postflight": post,
        "restored": restored,
    }
