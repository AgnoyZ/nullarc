#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Item 310: offline regression suite for the transactional installer fix.

Hermetic fake root + strict mock tools only.  Covers:
- fresh install (no NMTrustList.kext / no AuxKC yet)
- upgrade and idempotent second run
- unsupported kmutil option / capability preflight (before mutations)
- missing required kext bundles (before mutations)
- fault injection at every setup step -> automatic reverse rollback
- rollback success, idempotence and explicit recovery command
- rollback failure -> evidence preserved + usable recovery
- interrupted previous setup recovery and dry-run zero writes

Zero live system access: no real kmutil/codesign/plutil execution, no GPU,
sudo, mounts, EFI, NVRAM, trust or system mutations.
"""

from __future__ import annotations

import contextlib
import errno
import io
import json
import os
import pathlib
import plistlib
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
TESTS_DIR = REPO_ROOT / "tests"
for _p in (str(TOOLS_DIR), str(TESTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import test_nullarc_ctl as base_test  # noqa: E402
import test_onboarding_setup_oc_patch as onb_test  # noqa: E402
from nullarc_ctl import common  # noqa: E402
from nullarc_ctl import lifecycle_ops  # noqa: E402
from nullarc_ctl import mutate_ops  # noqa: E402
from nullarc_ctl import nullarc_ctl as cli  # noqa: E402
from nullarc_ctl import onboarding_ops  # noqa: E402
from nullarc_ctl import transaction as tx  # noqa: E402

BOOT_ARGS = "alcid=11 phx780m=1 phx_uma_vram=2 -btleadv"
KMUTIL_HELP = (
    "Usage: kmutil create [options]\n"
    "  -a, --arch <arch>\n"
    "  -n, --new <variant>\n"
    "  --volume-root <path>\n"
    "  --allow-missing-kdk\n"
    "  --kernel <path>\n"
    "  -B, --boot-path <path>\n"
    "  -S, --system-path <path>\n"
    "  --repository <path>\n"
    "  --bundle-path <path>\n"
    "  -A, --auxiliary-path <path>\n"
    "  -z\n"
)
KMUTIL_LEGACY_HELP = (
    "Usage: kmutil create [options]\n"
    "  -n, --new <variant>\n"
    "  --batch <path>\n"
    "  --aux-path <path>\n"
    "  --bundle-path <path>\n"
)


def tree_snapshot(root: pathlib.Path, *, include_inode: bool = True) -> dict[str, tuple]:
    """Capture kind/content/mode/inode/symlink target for every path under root."""
    out: dict[str, tuple] = {}

    def walk(path: pathlib.Path, rel: str) -> None:
        st = os.lstat(path)
        mode = stat.S_IMODE(st.st_mode)
        if stat.S_ISLNK(st.st_mode):
            out[rel] = ("symlink", os.readlink(path))
            return
        if stat.S_ISDIR(st.st_mode):
            out[rel] = ("dir", mode, st.st_ino if include_inode else None)
            for child in sorted(os.scandir(path), key=lambda e: e.name):
                child_rel = f"{rel}/{child.name}" if rel else child.name
                walk(pathlib.Path(child.path), child_rel)
            return
        sha = common.sha256_file(str(path))
        out[rel] = (
            "file",
            sha,
            mode,
            st.st_ino if include_inode else None,
            st.st_nlink,
        )

    walk(root, ".")
    return out


def strip_root_to_fresh(root: pathlib.Path) -> None:
    """Strip fresh-install-only artifacts from an already-built fixture root."""
    gpu_root = root / common.PHXGPU_ROOT.lstrip("/")
    if gpu_root.exists():
        shutil.rmtree(gpu_root)
    for p in (
        root / common.NMTRUST_LIST_KEXT.lstrip("/"),
        root / common.PHXACCEL_KEXT.lstrip("/"),
    ):
        if p.exists():
            shutil.rmtree(p)
    auxkc = root / common.AUXKC_PATH.lstrip("/")
    if auxkc.exists():
        auxkc.unlink()
    for name in ("NVMTLDriver.bundle", "nvmtl"):
        link = root / common.GPUBUNDLES_DIR.lstrip("/") / name
        if os.path.lexists(link):
            os.unlink(link)


def release_expected_trust_hashes(release_dir: pathlib.Path) -> list[str]:
    hashes: set[str] = set()
    gpu_root = release_dir / "PhxGPU"
    for rel in list(common.CORE_TRUST_IMAGES) + list(common.OPTIONAL_TRUST_IMAGES):
        candidate = gpu_root / rel
        if candidate.is_file():
            info = common.parse_macho_info(str(candidate))
            if info.get("cdhash20"):
                hashes.add(info["cdhash20"])
    return sorted(hashes)


def make_strict_runner(
    root: pathlib.Path,
    *,
    boot_args: str = BOOT_ARGS,
    cmds: list[list[str]] | None = None,
    help_mode: str = "supported",
    kmutil_create_mode: str = "ok",
    kmutil_inspect_mode: str = "ok",
    fail_tokens: list[str] | None = None,
    fail_predicate=None,
    auxkc_rows_override: list[tuple[str, str, str]] | None = None,
    events: list[dict] | None = None,
    on_create=None,
) -> tuple[common.CommandRunner, dict]:
    """Strict mock toolchain that rejects undocumented kmutil/codesign syntax."""
    inner = onb_test.make_runner(root, boot_args=boot_args)
    inner_exec = inner._exec_fn
    state = {
        "cmds": cmds if cmds is not None else [],
        "help_cmds": [],
        "create_cmds": [],
        "inspect_cmds": [],
        "signed_paths": [],
        "verify_targets": [],
        "plutil_targets": [],
        "launchctl_cmds": [],
        "events": events if events is not None else [],
    }
    auxkc_rows = auxkc_rows_override or [
        ("com.luuumi.PhxAccel", "0.3", "/Library/Extensions/PhxAccel.kext"),
        ("com.nullarc.NMTrustList", "1.0.0", "/Library/Extensions/NMTrustList.kext"),
        ("com.apple.driver.AppleMobileDevice", "4.0", "/Library/Apple/System/Library/Extensions/AppleMobileDevice.kext"),
        ("com.highpoint-tech.kext.HighPointIOP", "4.4.5", "/Library/Extensions/HighPointIOP.kext"),
        ("com.highpoint-tech.kext.HighPointRR", "4.22.1", "/Library/Extensions/HighPointRR.kext"),
    ]
    id_by_name = {
        "AppleMobileDevice.kext": "com.apple.driver.AppleMobileDevice",
        "HighPointIOP.kext": "com.highpoint-tech.kext.HighPointIOP",
        "HighPointRR.kext": "com.highpoint-tech.kext.HighPointRR",
        "PhxAccel.kext": "com.luuumi.PhxAccel",
        "NMTrustList.kext": "com.nullarc.NMTrustList",
    }

    def exec_fn(argv, timeout):
        cmd = list(argv)
        state["cmds"].append(cmd)
        joined = " ".join(cmd)
        prog = os.path.basename(cmd[0])
        if fail_tokens and any(tok in joined for tok in fail_tokens):
            if prog == "kmutil" and "create" in cmd and "--help" not in cmd:
                state["create_cmds"].append(cmd)
            if prog == "kmutil" and "inspect" in cmd:
                state["inspect_cmds"].append(cmd)
            if prog == "codesign" and "--force" in cmd and "--sign" in cmd:
                state["signed_paths"].append(cmd[-1])
            return common.CmdResult(1, "", f"simulated failure for token in {joined}")
        if fail_predicate is not None:
            res = fail_predicate(cmd)
            if res is not None:
                return res

        if prog == "kmutil":
            if "--help" in cmd:
                state["help_cmds"].append(cmd)
                if cmd[1:3] == ["create", "--help"]:
                    if help_mode == "legacy":
                        return common.CmdResult(0, KMUTIL_LEGACY_HELP, "")
                    if help_mode == "fail":
                        return common.CmdResult(1, "", "kmutil: unknown option")
                    return common.CmdResult(0, KMUTIL_HELP, "")
                return common.CmdResult(0, KMUTIL_HELP, "")
            if "inspect" in cmd:
                state["inspect_cmds"].append(cmd)
                if "--no-header" in cmd or "-B" in cmd:
                    return common.CmdResult(2, "", "kmutil: unsupported inspect option")
                if not (len(cmd) >= 6 and cmd[1] == "inspect" and cmd[2] == "-a"
                        and cmd[3] == "x86_64" and cmd[4] == "-A"):
                    return common.CmdResult(2, "", "kmutil: invalid inspect syntax")
                path = cmd[5]
                state["events"].append({"kind": "inspect", "path": path})
                if kmutil_inspect_mode == "fail":
                    return common.CmdResult(1, "", "kmutil inspect failed")
                if os.path.isfile(path):
                    try:
                        content = pathlib.Path(path).read_text(encoding="utf-8")
                    except Exception:
                        content = ""
                    if content.startswith("#NULLARC-CANDIDATE"):
                        lines = content.splitlines()[1:]
                        if kmutil_inspect_mode == "drop_required":
                            lines = [
                                l for l in lines
                                if not l.startswith("com.highpoint-tech.kext.HighPointIOP\t")
                            ]
                        elif kmutil_inspect_mode == "staging_path":
                            lines = [
                                l.replace(path, os.path.dirname(path) + "/staged-bundle.kext")
                                for l in lines
                            ]
                        return common.CmdResult(0, "\n".join(lines), "")
                return common.CmdResult(
                    0,
                    "\n".join(["Extension Information:"] + [f"{b}\t{v}\t{p}" for b, v, p in auxkc_rows]),
                    "",
                )
            if "create" in cmd:
                state["create_cmds"].append(cmd)
                if "--aux-path" in cmd:
                    return common.CmdResult(2, "", "kmutil: unknown option --aux-path")
                allowed_value = {
                    "-a", "--arch", "-n", "--new", "--volume-root", "--kernel",
                    "-B", "--boot-path", "-S", "--system-path", "-A",
                    "--auxiliary-path", "--repository", "--bundle-path",
                }
                allowed_bool = {"-z", "--allow-missing-kdk"}
                i = 2
                while i < len(cmd):
                    tok = cmd[i]
                    if tok in allowed_bool:
                        i += 1
                    elif tok in allowed_value:
                        if i + 1 >= len(cmd):
                            return common.CmdResult(2, "", f"kmutil: {tok} requires a value")
                        i += 2
                    else:
                        return common.CmdResult(2, "", f"kmutil: unsupported option {tok}")
                try:
                    cand = cmd[cmd.index("-A") + 1]
                    bundle_paths = [
                        cmd[i + 1] for i, tok in enumerate(cmd)
                        if tok == "--bundle-path" and i + 1 < len(cmd)
                    ]
                except (ValueError, IndexError):
                    return common.CmdResult(2, "", "kmutil: missing -A or --bundle-path")
                if os.path.abspath(cand) == os.path.abspath(root / common.AUXKC_PATH.lstrip("/")):
                    return common.CmdResult(2, "", "kmutil: refusing to write live AuxKC path")
                state["events"].append({
                    "kind": "create",
                    "candidate": cand,
                    "bundle_paths": list(bundle_paths),
                })
                if on_create is not None:
                    probe = on_create(cmd, cand, list(bundle_paths))
                    if isinstance(probe, common.CmdResult):
                        return probe
                if kmutil_create_mode == "fail":
                    return common.CmdResult(1, "", "kmutil: simulated create failure")
                rows_out = []
                for bp in bundle_paths:
                    bid = None
                    info = os.path.join(bp, "Contents", "Info.plist")
                    if os.path.isfile(info):
                        try:
                            with open(info, "rb") as fh:
                                bid = plistlib.load(fh).get("CFBundleIdentifier")
                        except Exception:
                            bid = None
                    if not bid:
                        bid = id_by_name.get(os.path.basename(bp), os.path.basename(bp))
                    if kmutil_create_mode == "drop_required" and bid == "com.highpoint-tech.kext.HighPointIOP":
                        continue
                    shown = bp
                    if kmutil_create_mode == "staging_path":
                        shown = os.path.dirname(cand) + "/staging/" + os.path.basename(bp)
                    rows_out.append(f"{bid}\t1.0.0\t{shown}")
                if kmutil_create_mode == "no_output":
                    return common.CmdResult(0, "kmutil create ok", "")
                os.makedirs(os.path.dirname(cand) or ".", exist_ok=True)
                with open(cand, "w", encoding="utf-8") as fh:
                    fh.write("#NULLARC-CANDIDATE\n" + "\n".join(rows_out) + "\n")
                return common.CmdResult(0, "kmutil create ok", "")
            return common.CmdResult(0, "", "")

        if prog == "codesign":
            if "--force" in cmd and "--sign" in cmd:
                target = cmd[-1]
                state["signed_paths"].append(target)
                live_driver = str(root / common.LIVE_BUNDLE_REAL.lstrip("/"))
                live_trust = str(root / common.NMTRUST_LIST_KEXT.lstrip("/"))
                if target == live_driver or target.startswith(live_driver + "/") or target == live_trust:
                    return common.CmdResult(1, "", f"refusing to sign live artifact in place: {target}")
                return common.CmdResult(0, "", "")
            if "--verify" in cmd:
                target = cmd[-1]
                state["verify_targets"].append(target)
                return common.CmdResult(0, "", "")
            return common.CmdResult(0, "", "")

        if prog == "plutil" and "-lint" in cmd:
            target = cmd[-1]
            state["plutil_targets"].append(target)
            try:
                with open(target, "rb") as fh:
                    plistlib.load(fh)
            except Exception as exc:
                return common.CmdResult(1, "", str(exc))
            return common.CmdResult(0, f"{target}: OK", "")

        if prog == "launchctl":
            state["launchctl_cmds"].append(cmd)
            return common.CmdResult(0, "", "")

        return inner_exec(argv, timeout)

    return common.CommandRunner(root=str(root), exec_fn=exec_fn), state


class InstallerTransactionCase(onb_test.OnboardingReleaseCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="test-installer-tx-")
        self.tmp = pathlib.Path(self._tmp.name)
        self.root = self.tmp / "fakeroot"
        self.root.mkdir()
        self.fixture = base_test.build_fake_root(self.root)

    def make_prepared_root(self, *, fresh: bool = False, efi: bool = False,
                           caches: bool = False) -> dict:
        if fresh:
            strip_root_to_fresh(self.root)
        else:
            # mismatch existing symlinks so the transaction replaces them
            gpubundles = self.root / common.GPUBUNDLES_DIR.lstrip("/")
            for name in ("NVMTLDriver.bundle", "nvmtl"):
                p = gpubundles / name
                if os.path.islink(p):
                    os.unlink(p)
                    os.symlink(p.parent / "wrong-target", p)
        if caches:
            nvmtl = self.root / common.LIVE_NVMTL_REAL.lstrip("/")
            for cname in ("aircache", "spvcache"):
                cdir = nvmtl / cname
                cdir.mkdir(parents=True, exist_ok=True)
                (cdir / "entry.bin").write_bytes(f"cache-{cname}".encode())
        efi_root = str(onb_test.build_efi(self.tmp / "efi") if efi else "")
        return {"efi": efi_root}

    def run_setup_apply(self, runner, **kwargs):
        params = dict(
            release_dir=str(self.release_dir),
            dry_run=False,
            rebuild_auxkc=True,
            backup_dir=str(self.tmp / "backup"),
        )
        params.update(kwargs)
        return onboarding_ops.run_setup(runner, **params)


    def _assert_clean_after_fault(self, root_before, backup_dir, exc_ctx, *, expect_rollback=True):
        # Root restored exactly (content, modes, symlinks and original inodes).
        self.assertEqual(tree_snapshot(self.root), root_before)
        msg = str(exc_ctx.exception)
        self.assertNotIn("<", msg)
        if not expect_rollback:
            self.assertFalse(pathlib.Path(backup_dir).exists())
            return
        self.assertIn("automatic reverse rollback restored", msg)
        self.assertIn(str(backup_dir), msg)
        manifest = json.loads((pathlib.Path(backup_dir) / "manifest.json").read_text())
        self.assertEqual(manifest["status"], "rolled_back")
        self.assertTrue(manifest["rollback"]["verified"])
        self.assertTrue(manifest["recovery_command"])

    def _run_fault(self, *, fresh=False, efi=False, caches=False, patch_swap=None,
                   runner_kwargs=None, setup_kwargs=None, expect_rollback=True):
        info = self.make_prepared_root(fresh=fresh, efi=efi, caches=caches)
        root_before = tree_snapshot(self.root)
        efi_before = tree_snapshot(pathlib.Path(info["efi"])) if efi else None
        backup = self.tmp / "fault-backup"
        runner, state = make_strict_runner(self.root, **(runner_kwargs or {}))
        kwargs = {
            "release_dir": str(self.release_dir),
            "dry_run": False,
            "backup_dir": str(backup),
        }
        if efi:
            kwargs["efi_root"] = info["efi"]
        kwargs.update(setup_kwargs or {})

        real_swap = common.renamex_swap
        if patch_swap is not None:
            def fail_swap(a, b):
                if patch_swap in b:
                    raise common.OpsError(f"injected atomic swap failure for {b}")
                return real_swap(a, b)
            ctx = mock.patch.object(common, "renamex_swap", side_effect=fail_swap)
        else:
            ctx = contextlib.nullcontext()
        with ctx:
            with self.assertRaises(common.OpsError) as exc_ctx:
                onboarding_ops.run_setup(runner, **kwargs)
        self._assert_clean_after_fault(
            root_before, backup, exc_ctx, expect_rollback=expect_rollback
        )
        if efi_before is not None:
            self.assertEqual(tree_snapshot(pathlib.Path(info["efi"])), efi_before)
        return state, backup, exc_ctx


class TestFreshAndUpgrade(InstallerTransactionCase):
    def test_fresh_install_stages_trust_before_bundle_guard_and_builds_candidate_in_staging(self):
        self.make_prepared_root(fresh=True)
        cmds: list[list[str]] = []
        runner, state = make_strict_runner(self.root, cmds=cmds)
        rep = self.run_setup_apply(runner)

        self.assertTrue(rep["applied"])
        self.assertEqual(rep["transaction"]["status"], "committed")
        backup_dir = pathlib.Path(rep["backup_dir"])
        manifest = json.loads((backup_dir / "manifest.json").read_text())
        self.assertEqual(manifest["schema"], tx.SETUP_MANIFEST_SCHEMA)
        self.assertEqual(manifest["status"], "committed")

        # 1. Fresh install succeeds although NMTrustList.kext/AuxKC were absent.
        self.assertTrue((self.root / common.NMTRUST_LIST_KEXT.lstrip("/") / "Contents/Info.plist").is_file())
        self.assertTrue((self.root / common.AUXKC_PATH.lstrip("/")).is_file())
        self.assertTrue((self.root / common.LIVE_BUNDLE_REAL.lstrip("/")).is_dir())
        self.assertTrue((self.root / common.PHXACCEL_KEXT.lstrip("/")).is_dir())
        # 2. kmutil create uses validated documented syntax with -A (not --aux-path).
        self.assertEqual(len(state["create_cmds"]), 1)
        create = state["create_cmds"][0]
        self.assertNotIn("--aux-path", create)
        self.assertIn("-A", create)
        self.assertIn("--bundle-path", create)
        candidate_path = create[create.index("-A") + 1]
        self.assertNotEqual(pathlib.Path(candidate_path), self.root / common.AUXKC_PATH.lstrip("/"))
        self.assertIn("staging", pathlib.Path(candidate_path).parts)
        # bundle paths are final paths, never staging paths
        bundle_args = [create[i + 1] for i, t in enumerate(create) if t == "--bundle-path"]
        for bp in bundle_args:
            self.assertNotIn(backup_dir.as_posix(), bp)
            self.assertIn("Library/Extensions", bp)
        for short in common.REQUIRED_AUXKC_SHORT_NAMES:
            self.assertTrue(any(short in bp for bp in bundle_args), short)
        # 3. Candidate is inspected in staging before publication.
        inspect_paths = [c[c.index("-A") + 1] for c in state["inspect_cmds"] if "-A" in c]
        self.assertIn(candidate_path, inspect_paths)
        self.assertTrue(candidate_path in inspect_paths)
        # 4. Trust list staged, linted, signed in staging, never live.
        self.assertTrue(any("staging/trust/NMTrustList.kext" in p for p in state["plutil_targets"]))
        self.assertTrue(any("staging/trust/NMTrustList.kext" in p for p in state["signed_paths"]))
        for signed in state["signed_paths"]:
            self.assertNotIn(str(self.root / common.NMTRUST_LIST_KEXT.lstrip("/")), signed)
            self.assertNotIn(str(self.root / common.LIVE_BUNDLE_REAL.lstrip("/")), signed)
        # 5. Absent originals recorded explicitly in the manifest.
        kinds = {e["system_path"]: e for e in manifest["entries"]}
        self.assertEqual(kinds[common.NMTRUST_LIST_KEXT]["kind"], "missing")
        self.assertEqual(kinds[common.AUXKC_PATH]["kind"], "missing")
        self.assertEqual(kinds[common.LIVE_BUNDLE_REAL]["kind"], "missing")
        self.assertEqual(kinds[common.LIVE_NVMTL_SYMLINK]["kind"], "missing")
        # 6. Backup manifest written before first change and recovery command usable.
        self.assertNotIn("<", rep["rollback_command"])
        self.assertIn(rep["backup_dir"], rep["rollback_command"])
        self.assertTrue(rep["rollback_command_verified"])

    def test_upgrade_preserves_inodes_configs_caches_and_is_idempotent(self):
        self.make_prepared_root(caches=True)
        nvrm = self.root / (common.LIVE_NVMTL_REAL + "/nvrm610.conf").lstrip("/")
        app_profiles = self.root / (common.LIVE_NVMTL_REAL + "/app-profiles.conf").lstrip("/")
        nvrm_ino = nvrm.stat().st_ino
        nvrm_bytes = nvrm.read_bytes()
        app_bytes = app_profiles.read_bytes()
        cache_bytes = (self.root / (common.LIVE_NVMTL_REAL + "/aircache/entry.bin").lstrip("/")).read_bytes()
        bundle_ino = (self.root / common.LIVE_BUNDLE_REAL.lstrip("/")).stat().st_ino

        runner, state = make_strict_runner(self.root)
        rep1 = self.run_setup_apply(runner, backup_dir=str(self.tmp / "backup-upgrade"))
        self.assertTrue(rep1["applied"])
        self.assertEqual(nvrm.stat().st_ino, nvrm_ino)
        self.assertEqual(nvrm.read_bytes(), nvrm_bytes)
        self.assertEqual(app_profiles.read_bytes(), app_bytes)
        self.assertEqual(
            (self.root / (common.LIVE_NVMTL_REAL + "/aircache/entry.bin").lstrip("/")).read_bytes(),
            cache_bytes,
        )
        self.assertNotEqual((self.root / common.LIVE_BUNDLE_REAL.lstrip("/")).stat().st_ino, bundle_ino)
        manifest = json.loads((pathlib.Path(rep1["backup_dir"]) / "manifest.json").read_text())
        by_sys = {e["system_path"]: e for e in manifest["entries"]}
        for required_path in (
            common.LIVE_BUNDLE_REAL,
            common.LIVE_NVMTL_REAL + "/nvrm610.conf",
            common.LIVE_NVMTL_REAL + "/app-profiles.conf",
            common.LIVE_NVMTL_REAL + "/aircache",
            common.NMTRUST_LIST_KEXT,
            common.AUXKC_PATH,
        ):
            self.assertIn(required_path, by_sys)
            if by_sys[required_path]["kind"] in ("file", "dir"):
                self.assertTrue(by_sys[required_path]["backup_rel"])
                self.assertIsNotNone(by_sys[required_path]["inode"])
                self.assertTrue(by_sys[required_path]["backup_verified"])

        # Idempotent second apply uses a new unique backup dir and keeps same state.
        snap1 = tree_snapshot(self.root, include_inode=True)
        runner2, state2 = make_strict_runner(self.root)
        rep2 = self.run_setup_apply(runner2, backup_dir=str(self.tmp / "backup-upgrade"))
        self.assertTrue(rep2["applied"])
        self.assertNotEqual(rep1["backup_dir"], rep2["backup_dir"])
        self.assertTrue(pathlib.Path(rep1["backup_dir"]).is_dir())
        self.assertEqual(tree_snapshot(self.root, include_inode=True), snap1)
        self.assertEqual(rep2["transaction"]["dirty_entries"], 0)

    def test_kmutil_create_reads_final_kext_contents_fresh_and_candidate_checked_before_publish(self):
        self.make_prepared_root(fresh=True)
        expected_hashes = release_expected_trust_hashes(self.release_dir)
        release_phxaccel = self.release_dir / common.PHXACCEL_KEXT.lstrip("/")
        self.assertTrue(release_phxaccel.is_dir())
        required_live = {
            bid: self.root / sys_path.lstrip("/")
            for bid, sys_path in common.AUXKC_KEXT_PATHS.items()
        }
        preserved_ids = (
            "com.apple.driver.AppleMobileDevice",
            "com.highpoint-tech.kext.HighPointIOP",
            "com.highpoint-tech.kext.HighPointRR",
        )
        preserved_before = {
            bid: tree_snapshot(required_live[bid], include_inode=False)
            for bid in preserved_ids
        }
        auxkc_path = self.root / common.AUXKC_PATH.lstrip("/")
        observed: dict = {}
        events: list[dict] = []

        def on_create(cmd, candidate, bundle_paths):
            self.assertFalse(
                os.path.lexists(candidate),
                "candidate staging file must not exist before kmutil create",
            )
            self.assertEqual(
                {os.path.abspath(bp) for bp in bundle_paths},
                {os.path.abspath(str(p)) for p in required_live.values()},
            )
            trust_plist = required_live["com.nullarc.NMTrustList"] / "Contents" / "Info.plist"
            observed["trust_hashes"] = sorted(
                common.read_trust_list_cdhashes(str(trust_plist))
            )
            observed["trust_info_sha"] = common.sha256_file(str(trust_plist))
            observed["phxaccel_tree"] = tree_snapshot(
                required_live["com.luuumi.PhxAccel"], include_inode=False
            )
            observed["preserved"] = {
                bid: tree_snapshot(required_live[bid], include_inode=False)
                for bid in preserved_ids
            }
            observed["auxkc_at_create"] = (
                auxkc_path.read_bytes() if auxkc_path.exists() else None
            )

        runner, state = make_strict_runner(
            self.root, events=events, on_create=on_create
        )
        orig_install_file = tx.SetupTransaction.install_file

        def recording_install_file(txn_self, live_path, **kwargs):
            if os.path.abspath(live_path) == os.path.abspath(str(auxkc_path)):
                candidate = next(
                    e["candidate"] for e in state["events"] if e["kind"] == "create"
                )
                self.assertTrue(os.path.isfile(candidate))
                observed["auxkc_before_publish"] = (
                    auxkc_path.read_bytes() if auxkc_path.exists() else None
                )
                observed["candidate_at_publish"] = pathlib.Path(candidate).read_bytes()
                state["events"].append({
                    "kind": "publish_auxkc",
                    "candidate": candidate,
                    "final_existed": os.path.lexists(str(auxkc_path)),
                })
            return orig_install_file(txn_self, live_path, **kwargs)

        with mock.patch.object(
            tx.SetupTransaction, "install_file", new=recording_install_file
        ):
            rep = self.run_setup_apply(
                runner, backup_dir=str(self.tmp / "content-fresh-backup")
            )
        self.assertTrue(rep["applied"])
        create_event = next(e for e in state["events"] if e["kind"] == "create")
        candidate = create_event["candidate"]
        inspect_index = next(
            i for i, e in enumerate(state["events"])
            if e["kind"] == "inspect"
            and os.path.abspath(e["path"]) == os.path.abspath(candidate)
        )
        create_index = state["events"].index(create_event)
        publish_index = next(
            i for i, e in enumerate(state["events"]) if e["kind"] == "publish_auxkc"
        )
        self.assertLess(create_index, inspect_index)
        self.assertLess(inspect_index, publish_index)

        self.assertEqual(observed["trust_hashes"], expected_hashes)
        self.assertEqual(
            observed["phxaccel_tree"],
            tree_snapshot(release_phxaccel, include_inode=False),
        )
        self.assertEqual(observed["preserved"], preserved_before)
        self.assertIsNone(observed["auxkc_at_create"])
        self.assertIsNone(observed["auxkc_before_publish"])
        self.assertEqual(observed["candidate_at_publish"], pathlib.Path(candidate).read_bytes())
        self.assertEqual(auxkc_path.read_bytes(), pathlib.Path(candidate).read_bytes())
        self.assertEqual(
            common.sha256_file(str(auxkc_path)), common.sha256_file(candidate)
        )

    def test_kmutil_create_reads_final_kext_contents_upgrade_and_candidate_checked_before_publish(self):
        self.make_prepared_root(fresh=False, caches=True)
        expected_hashes = release_expected_trust_hashes(self.release_dir)
        release_phxaccel = self.release_dir / common.PHXACCEL_KEXT.lstrip("/")
        required_live = {
            bid: self.root / sys_path.lstrip("/")
            for bid, sys_path in common.AUXKC_KEXT_PATHS.items()
        }
        preserved_ids = (
            "com.apple.driver.AppleMobileDevice",
            "com.highpoint-tech.kext.HighPointIOP",
            "com.highpoint-tech.kext.HighPointRR",
        )
        # Make upgrade state clearly stale so create must read the newly
        # installed final contents, not pre-existing root contents.
        (required_live["com.luuumi.PhxAccel"] / "STALE_MARKER").write_text(
            "stale-phxaccel\n", encoding="utf-8"
        )
        trust_plist = required_live["com.nullarc.NMTrustList"] / "Contents" / "Info.plist"
        trust_plist.write_text(
            common.render_trust_list_plist(["22" * 20]), encoding="utf-8"
        )
        preserved_before = {
            bid: tree_snapshot(required_live[bid], include_inode=False)
            for bid in preserved_ids
        }
        auxkc_path = self.root / common.AUXKC_PATH.lstrip("/")
        auxkc_before = auxkc_path.read_bytes()
        observed: dict = {}
        events: list[dict] = []

        def on_create(cmd, candidate, bundle_paths):
            self.assertFalse(os.path.lexists(candidate))
            self.assertEqual(
                {os.path.abspath(bp) for bp in bundle_paths},
                {os.path.abspath(str(p)) for p in required_live.values()},
            )
            observed["trust_hashes"] = sorted(
                common.read_trust_list_cdhashes(str(trust_plist))
            )
            observed["phxaccel_tree"] = tree_snapshot(
                required_live["com.luuumi.PhxAccel"], include_inode=False
            )
            observed["preserved"] = {
                bid: tree_snapshot(required_live[bid], include_inode=False)
                for bid in preserved_ids
            }
            observed["auxkc_at_create"] = auxkc_path.read_bytes()

        runner, state = make_strict_runner(
            self.root, events=events, on_create=on_create
        )
        orig_install_file = tx.SetupTransaction.install_file

        def recording_install_file(txn_self, live_path, **kwargs):
            if os.path.abspath(live_path) == os.path.abspath(str(auxkc_path)):
                candidate = next(
                    e["candidate"] for e in state["events"] if e["kind"] == "create"
                )
                self.assertTrue(os.path.isfile(candidate))
                observed["auxkc_before_publish"] = auxkc_path.read_bytes()
                observed["candidate_at_publish"] = pathlib.Path(candidate).read_bytes()
                state["events"].append({
                    "kind": "publish_auxkc",
                    "candidate": candidate,
                    "final_existed": True,
                })
            return orig_install_file(txn_self, live_path, **kwargs)

        with mock.patch.object(
            tx.SetupTransaction, "install_file", new=recording_install_file
        ):
            rep = self.run_setup_apply(
                runner, backup_dir=str(self.tmp / "content-upgrade-backup")
            )
        self.assertTrue(rep["applied"])
        create_event = next(e for e in state["events"] if e["kind"] == "create")
        candidate = create_event["candidate"]
        inspect_index = next(
            i for i, e in enumerate(state["events"])
            if e["kind"] == "inspect"
            and os.path.abspath(e["path"]) == os.path.abspath(candidate)
        )
        create_index = state["events"].index(create_event)
        publish_index = next(
            i for i, e in enumerate(state["events"]) if e["kind"] == "publish_auxkc"
        )
        self.assertLess(create_index, inspect_index)
        self.assertLess(inspect_index, publish_index)

        self.assertEqual(observed["trust_hashes"], expected_hashes)
        self.assertEqual(
            observed["phxaccel_tree"],
            tree_snapshot(release_phxaccel, include_inode=False),
        )
        self.assertFalse((required_live["com.luuumi.PhxAccel"] / "STALE_MARKER").exists())
        self.assertEqual(observed["preserved"], preserved_before)
        self.assertEqual(observed["auxkc_at_create"], auxkc_before)
        self.assertEqual(observed["auxkc_before_publish"], auxkc_before)
        self.assertEqual(observed["candidate_at_publish"], pathlib.Path(candidate).read_bytes())
        self.assertEqual(auxkc_path.read_bytes(), pathlib.Path(candidate).read_bytes())

    def test_dry_run_zero_writes_and_plans_full_backup_rollback(self):
        self.make_prepared_root(fresh=True, efi=True)
        efi = str(self.tmp / "efi" / "EFI_MOUNT")
        before = tree_snapshot(self.root)
        backup = self.tmp / "dry-backup"
        runner, state = make_strict_runner(self.root)
        rep = onboarding_ops.run_setup(
            runner,
            release_dir=str(self.release_dir),
            efi_root=efi,
            backup_dir=str(backup),
            dry_run=True,
            consolidate_daemons=True,
        )
        self.assertTrue(rep["dry_run"])
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertFalse(backup.exists())
        self.assertFalse((self.root / "private/var/db/nullarc-ctl").exists())
        self.assertNotIn("<", rep["rollback_command"])
        self.assertIn(str(backup), rep["rollback_command"])
        plan = rep["transaction_plan"]
        absent = plan["absent_originals"]
        self.assertIn(common.NMTRUST_LIST_KEXT, absent)
        self.assertIn(common.AUXKC_PATH, absent)
        self.assertIn(common.UNIFIED_CONF_PATH, absent)
        self.assertFalse(any(c for c in state["create_cmds"]))
        self.assertFalse(any("--force --sign" in c for c in state["cmds"]))

    def test_tui_menu_shares_same_setup_entry(self):
        self.make_prepared_root(fresh=True)
        runner, _ = make_strict_runner(self.root)
        out: list[str] = []
        answers = iter(["3", "", "", "n", "8"])
        rc = onb_test.tui_ops.run_menu(
            runner,
            input_fn=lambda _p="": next(answers),
            output_fn=out.append,
            color=False,
            release_dir=str(self.release_dir),
            rebuild_auxkc=False,
        )
        self.assertEqual(rc, 0)
        joined = "\n".join(out)
        self.assertIn("nullarc-ctl setup [DRY-RUN (no mutations)]", joined)
        self.assertIn("Guided Install / Upgrade (setup)", joined)


class TestPreflightFailures(InstallerTransactionCase):
    def test_unsupported_kmutil_capability_fails_before_any_mutation(self):
        self.make_prepared_root(fresh=True)
        before = tree_snapshot(self.root)
        backup = self.tmp / "never-backup"
        runner, state = make_strict_runner(self.root, help_mode="legacy")
        with self.assertRaises(common.OpsError) as ctx:
            self.run_setup_apply(runner, backup_dir=str(backup))
        msg = str(ctx.exception)
        self.assertIn("capability preflight failed", msg)
        self.assertIn("auxiliary-path", msg)
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertFalse(backup.exists())
        self.assertEqual(state["create_cmds"], [])
        self.assertEqual(state["signed_paths"], [])
        # no blind retry of the capability probe
        self.assertEqual(len(state["help_cmds"]), 1)

    def test_kmutil_help_failure_and_unknown_flag_fail_before_mutation(self):
        self.make_prepared_root(fresh=True)
        before = tree_snapshot(self.root)
        runner, state = make_strict_runner(self.root, help_mode="fail")
        with self.assertRaises(common.OpsError):
            self.run_setup_apply(runner, backup_dir=str(self.tmp / "never2"))
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertEqual(state["create_cmds"], [])

        # Direct argv validator rejects --aux-path and unknown options.
        bad = [
            "/usr/bin/kmutil", "create", "-n", "aux", "--volume-root", "/",
            "--allow-missing-kdk", "--kernel", "/k", "-B", "/b", "-S", "/s",
            "--repository", "/Library/Extensions", "--bundle-path", "/bundle",
            "--aux-path", "/tmp/a", "-z",
        ]
        with self.assertRaises(common.OpsError) as ctx:
            mutate_ops.validate_kmutil_create_argv(bad)
        self.assertIn("-A", str(ctx.exception))

    def test_missing_required_kext_bundle_fails_before_mutation(self):
        self.make_prepared_root(fresh=True)
        runner, state = make_strict_runner(self.root)
        shutil.rmtree(self.root / common.AUXKC_KEXT_PATHS["com.highpoint-tech.kext.HighPointIOP"].lstrip("/"))
        before = tree_snapshot(self.root)
        backup = self.tmp / "never3"
        with self.assertRaises(common.OpsError) as ctx:
            self.run_setup_apply(runner, backup_dir=str(backup))
        self.assertIn("5-kext guard refused", str(ctx.exception))
        self.assertIn("HighPointIOP", str(ctx.exception))
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertFalse(backup.exists())
        self.assertEqual(state["create_cmds"], [])
        self.assertEqual(state["signed_paths"], [])

    def test_missing_optional_efi_prerequisite_fails_before_mutation(self):
        # EFI missing Lilu.kext: optional oc-patch phase must preflight before mutations.
        efi = onb_test.build_efi(self.tmp / "bad-efi", with_lilu=False)
        self.make_prepared_root(fresh=True)
        before = tree_snapshot(self.root)
        efi_before = tree_snapshot(efi)
        runner, state = make_strict_runner(self.root)
        with self.assertRaises(common.OpsError) as ctx:
            self.run_setup_apply(
                runner, efi_root=str(efi), backup_dir=str(self.tmp / "never4"),
                force_preflight=True,
            )
        self.assertIn("Lilu.kext", str(ctx.exception))
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertEqual(tree_snapshot(efi), efi_before)
        self.assertEqual(state["create_cmds"], [])
        self.assertEqual(state["signed_paths"], [])


class TestFaultInjectionAndRollback(InstallerTransactionCase):
    def test_fault_trust_staging_sign_and_lint_before_mutation(self):
        state, backup, _ = self._run_fault(
            fresh=True, runner_kwargs={"fail_tokens": ["--force --sign"]},
            expect_rollback=False,
        )
        self.assertEqual(state["create_cmds"], [])
        # failure before any live change leaves no backup evidence behind
        self.assertFalse(backup.exists())

        state2, backup2, _ = self._run_fault(
            fresh=True, runner_kwargs={"fail_tokens": ["staging/trust/NMTrustList.kext"]},
            expect_rollback=False,
        )
        self.assertEqual(state2["create_cmds"], [])
        self.assertFalse(backup2.exists())

    def test_pre_mutation_failure_with_default_backup_leaves_no_state_dirs(self):
        self.make_prepared_root(fresh=True)
        before = tree_snapshot(self.root)
        runner, state = make_strict_runner(
            self.root, fail_tokens=["--force --sign"]
        )
        with self.assertRaises(common.OpsError):
            onboarding_ops.run_setup(
                runner, release_dir=str(self.release_dir), dry_run=False,
                rebuild_auxkc=True,
            )
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertFalse((self.root / "private").exists())
        self.assertEqual(state["create_cmds"], [])

    def test_fault_kmutil_create_and_inspect_candidate(self):
        state, _, _ = self._run_fault(
            fresh=True, runner_kwargs={"fail_tokens": ["kmutil create --arch x86_64"]}
        )
        self.assertEqual(len(state["create_cmds"]), 1)
        # no blind retry on failure
        self.assertEqual(len([c for c in state["create_cmds"] if "--help" not in c]), 1)
        self.assertTrue(state["signed_paths"])

        state2, _, _ = self._run_fault(
            fresh=True, runner_kwargs={"kmutil_create_mode": "no_output"}
        )
        self.assertEqual(len(state2["create_cmds"]), 1)

        state3, _, _ = self._run_fault(
            fresh=True, runner_kwargs={"kmutil_create_mode": "drop_required"}
        )
        self.assertTrue(any("HighPointIOP" not in " ".join(c) for c in state3["inspect_cmds"]))

        state4, _, _ = self._run_fault(
            fresh=True, runner_kwargs={"kmutil_create_mode": "staging_path"}
        )
        self.assertEqual(len(state4["create_cmds"]), 1)

        state5, _, _ = self._run_fault(
            fresh=True, runner_kwargs={"kmutil_inspect_mode": "fail"}
        )
        self.assertEqual(len(state5["create_cmds"]), 1)

    def test_fault_at_each_atomic_install_step_rolls_back(self):
        cases = [
            ("phxaccel", {"fresh": False, "patch_swap": "PhxAccel.kext"}),
            ("trust_list", {"fresh": False, "patch_swap": "NMTrustList.kext"}),
            ("bundle", {"fresh": False, "caches": True, "patch_swap": "NVMTLDriver.bundle"}),
            ("nvmtl_dylib", {"fresh": False, "caches": True, "patch_swap": ".dylib"}),
            ("auxkc_publish", {"fresh": False, "patch_swap": "AuxiliaryKernelExtensions.kc"}),
        ]
        for label, kwargs in cases:
            with self.subTest(step=label):
                # Use a unique backup directory per subtest via tempdir re-init.
                self.tearDown()
                self.setUp()
                self._run_fault(**kwargs)

    def test_fault_at_symlink_reseal_and_optional_steps(self):
        # Symlink phase failure.
        self.tearDown(); self.setUp()
        with mock.patch.object(
            tx.SetupTransaction, "ensure_symlink",
            side_effect=RuntimeError("injected symlink failure"),
        ):
            self._run_fault(fresh=True)

        # Reseal failure (only on the apply call, after all install steps).
        self.tearDown(); self.setUp()
        orig_reseal = mutate_ops.run_reseal

        def fail_reseal(*args, **kwargs):
            if not kwargs.get("dry_run", True):
                raise RuntimeError("injected reseal failure")
            return orig_reseal(*args, **kwargs)

        with mock.patch.object(mutate_ops, "run_reseal", side_effect=fail_reseal):
            self._run_fault(fresh=False)

        # daemon-consolidate failure.
        self.tearDown(); self.setUp()
        orig_dc = lifecycle_ops.run_daemon_consolidate

        def fail_dc(*args, **kwargs):
            if not kwargs.get("dry_run", True):
                raise RuntimeError("injected daemon consolidate failure")
            return orig_dc(*args, **kwargs)

        with mock.patch.object(lifecycle_ops, "run_daemon_consolidate", side_effect=fail_dc):
            self._run_fault(fresh=False, setup_kwargs={"consolidate_daemons": True})

        # OpenCore oc-patch validation failure after system install.
        self.tearDown(); self.setUp()
        self._run_fault(
            fresh=False, efi=True,
            runner_kwargs={"fail_tokens": [".config.plist.nullarc."]},
        )


class TestDurabilityAndCleanup(InstallerTransactionCase):
    def test_fsync_helpers_fail_closed_and_only_unsupported_dir_sync_ignored(self):
        with tempfile.TemporaryDirectory(prefix="tx-fsync-") as td:
            base = pathlib.Path(td)
            target_file = base / "file.bin"
            target_file.write_bytes(b"payload")
            target_dir = base / "dir"
            target_dir.mkdir()
            for err in (errno.EIO, errno.ENOSPC):
                with mock.patch.object(
                    tx.os, "fsync", side_effect=OSError(err, f"injected {errno.errorcode[err]}")
                ):
                    with self.assertRaises(OSError) as file_ctx:
                        tx._fsync_file(str(target_file))
                    self.assertEqual(file_ctx.exception.errno, err)
                    self.assertIn(str(target_file), str(file_ctx.exception))
                    with self.assertRaises(OSError) as dir_ctx:
                        tx._fsync_dir(str(target_dir))
                    self.assertEqual(dir_ctx.exception.errno, err)
            for err in (errno.EINVAL, errno.ENOTSUP, errno.EOPNOTSUPP):
                with mock.patch.object(tx.os, "fsync", side_effect=OSError(err, "unsupported")):
                    with self.assertRaises(OSError) as file_ctx:
                        tx._fsync_file(str(target_file))
                    self.assertEqual(file_ctx.exception.errno, err)
                    self.assertFalse(tx._fsync_dir(str(target_dir)))
            with mock.patch.object(
                tx.os, "open", side_effect=OSError(errno.EACCES, "denied")
            ):
                with self.assertRaises(OSError):
                    tx._fsync_file(str(target_file))
                with self.assertRaises(OSError):
                    tx._fsync_dir(str(target_dir))
        self.assertEqual(
            tx._DIR_SYNC_UNSUPPORTED_ERRNOS,
            frozenset({errno.EINVAL, errno.ENOTSUP, errno.EOPNOTSUPP}),
        )

    def test_backup_and_manifest_fsync_eio_enospc_fail_before_live_changes(self):
        cases = [
            ("backup-file-eio-explicit", errno.EIO, "backup_file", True),
            ("backup-file-enospc-default", errno.ENOSPC, "backup_file", False),
            ("manifest-eio-default", errno.EIO, "manifest_json", False),
            ("manifest-enospc-explicit", errno.ENOSPC, "manifest_json", True),
        ]
        for label, err, target, explicit in cases:
            with self.subTest(case=label):
                self.tearDown()
                self.setUp()
                self.make_prepared_root(fresh=True)
                before = tree_snapshot(self.root)
                backup = self.tmp / "sync-backup" if explicit else None
                runner, state = make_strict_runner(self.root)
                real_file = tx._fsync_file
                real_fd = tx._fsync_fd

                def fail_file(path):
                    if target == "backup_file" and f"{os.sep}files{os.sep}" in path:
                        raise OSError(err, os.strerror(err), path)
                    return real_file(path)

                def fail_fd(fd, path, **kwargs):
                    if (
                        target == "manifest_json"
                        and kwargs.get("kind") == "json"
                        and path.endswith("manifest.json")
                    ):
                        raise OSError(err, os.strerror(err), path)
                    return real_fd(fd, path, **kwargs)

                ctx = (
                    mock.patch.object(tx, "_fsync_file", side_effect=fail_file)
                    if target == "backup_file"
                    else mock.patch.object(tx, "_fsync_fd", side_effect=fail_fd)
                )
                kwargs = {
                    "release_dir": str(self.release_dir),
                    "dry_run": False,
                    "rebuild_auxkc": True,
                }
                if explicit:
                    kwargs["backup_dir"] = str(backup)
                with ctx:
                    with self.assertRaises(common.OpsError) as exc_ctx:
                        onboarding_ops.run_setup(runner, **kwargs)
                msg = str(exc_ctx.exception)
                self.assertIn("failed to prepare durable backup transaction", msg)
                self.assertTrue(errno.errorcode[err] in msg or os.strerror(err) in msg, msg)
                self.assertEqual(tree_snapshot(self.root), before)
                self.assertFalse((self.root / "private").exists())
                if explicit:
                    self.assertFalse(backup.exists())
                self.assertEqual(state["signed_paths"], [])
                self.assertEqual(state["create_cmds"], [])
                self.assertIsNone(tx.detect_interrupted_setup(runner))
                # Once I/O works again, a fresh transaction succeeds cleanly.
                runner2, _ = make_strict_runner(self.root)
                rep = self.run_setup_apply(
                    runner2, backup_dir=str(self.tmp / "after-sync-failure")
                )
                self.assertTrue(rep["applied"])

    def test_explicit_preexisting_empty_backup_dir_keeps_mode_and_is_reused(self):
        self.make_prepared_root(fresh=True)
        backup = self.tmp / "explicit-empty-backup"
        backup.mkdir(mode=0o750)
        backup.chmod(0o750)
        before = tree_snapshot(self.root)
        runner, state = make_strict_runner(self.root, fail_tokens=["--force --sign"])
        with self.assertRaises(common.OpsError):
            onboarding_ops.run_setup(
                runner,
                release_dir=str(self.release_dir),
                dry_run=False,
                rebuild_auxkc=True,
                backup_dir=str(backup),
            )
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertTrue(backup.is_dir())
        self.assertEqual(stat.S_IMODE(backup.stat().st_mode), 0o750)
        self.assertEqual(list(backup.iterdir()), [])
        self.assertIsNone(tx.detect_interrupted_setup(runner))
        self.assertEqual(state["create_cmds"], [])

        # A successful setup reuses the same explicit empty directory and
        # still preserves its original mode.
        runner2, _ = make_strict_runner(self.root)
        rep = self.run_setup_apply(runner2, backup_dir=str(backup))
        self.assertTrue(rep["applied"])
        self.assertEqual(os.path.abspath(rep["backup_dir"]), os.path.abspath(str(backup)))
        self.assertEqual(stat.S_IMODE(backup.stat().st_mode), 0o750)
        self.assertTrue((backup / "manifest.json").is_file())

    def test_default_backup_preserves_preexisting_parent_modes_and_prior_evidence(self):
        self.make_prepared_root(fresh=True)
        private = self.root / "private"
        private.mkdir()
        private.chmod(0o711)
        var = private / "var"
        var.mkdir()
        var.chmod(0o751)
        db = var / "db"
        db.mkdir()
        db.chmod(0o755)
        state_root = db / "nullarc-ctl"
        state_root.mkdir()
        state_root.chmod(0o753)
        prior_backups = state_root / "setup-backups"
        prior_backups.mkdir()
        prior_backups.chmod(0o750)
        prior_backup = prior_backups / "prior-backup"
        prior_backup.mkdir()
        prior_backup.chmod(0o700)
        (prior_backup / "manifest.json").write_text("{}\n", encoding="utf-8")
        prior_evidence = state_root / "prior-evidence.txt"
        prior_evidence.write_text("prior evidence\n", encoding="utf-8")
        before = tree_snapshot(self.root)

        runner, state = make_strict_runner(self.root, fail_tokens=["--force --sign"])
        with self.assertRaises(common.OpsError):
            onboarding_ops.run_setup(
                runner,
                release_dir=str(self.release_dir),
                dry_run=False,
                rebuild_auxkc=True,
            )
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertEqual(stat.S_IMODE(private.stat().st_mode), 0o711)
        self.assertEqual(stat.S_IMODE(var.stat().st_mode), 0o751)
        self.assertEqual(stat.S_IMODE(db.stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE(state_root.stat().st_mode), 0o753)
        self.assertEqual(stat.S_IMODE(prior_backups.stat().st_mode), 0o750)
        self.assertEqual(prior_evidence.read_text(encoding="utf-8"), "prior evidence\n")
        self.assertTrue((prior_backup / "manifest.json").is_file())
        self.assertIsNone(tx.detect_interrupted_setup(runner))
        self.assertEqual(state["create_cmds"], [])

    def test_explicit_nonempty_backup_dir_preserves_prior_evidence(self):
        self.make_prepared_root(fresh=True)
        existing = self.tmp / "existing-backup"
        existing.mkdir(mode=0o750)
        existing.chmod(0o750)
        (existing / "prior-evidence.txt").write_text("keep me\n", encoding="utf-8")
        existing_before = tree_snapshot(existing)

        runner, _ = make_strict_runner(self.root, fail_tokens=["--force --sign"])
        with self.assertRaises(common.OpsError):
            onboarding_ops.run_setup(
                runner,
                release_dir=str(self.release_dir),
                dry_run=False,
                backup_dir=str(existing),
            )
        self.assertEqual(tree_snapshot(existing), existing_before)
        siblings = [
            p for p in self.tmp.iterdir()
            if p.name.startswith("existing-backup-")
        ]
        self.assertEqual(siblings, [])

        # Successful apply uses a unique sibling and leaves prior evidence intact.
        runner2, _ = make_strict_runner(self.root)
        rep = self.run_setup_apply(runner2, backup_dir=str(existing))
        self.assertTrue(rep["applied"])
        self.assertNotEqual(os.path.abspath(rep["backup_dir"]), os.path.abspath(str(existing)))
        self.assertEqual(tree_snapshot(existing), existing_before)
        self.assertTrue(pathlib.Path(rep["backup_dir"]).is_dir())

    def test_prune_created_dirs_never_climbs_or_removes_parents(self):
        parent = self.tmp / "preexisting-parent"
        parent.mkdir(mode=0o751)
        parent.chmod(0o751)
        child = parent / "created-child"
        child.mkdir()
        removed = tx._prune_created_dirs([str(child)])
        self.assertEqual(removed, [str(child)])
        self.assertFalse(child.exists())
        self.assertTrue(parent.is_dir())
        self.assertEqual(stat.S_IMODE(parent.stat().st_mode), 0o751)

    def test_cleanup_failure_preserves_marker_evidence_and_next_setup_recovers(self):
        self.make_prepared_root(fresh=True)
        before = tree_snapshot(self.root)
        backup = self.tmp / "cleanup-failure-backup"
        runner, _ = make_strict_runner(self.root, fail_tokens=["--force --sign"])
        real_rmtree = shutil.rmtree

        def fail_rmtree(path, *args, **kwargs):
            if os.path.abspath(str(path)) == os.path.abspath(str(backup)):
                raise OSError(errno.EIO, "injected cleanup EIO", str(path))
            return real_rmtree(path, *args, **kwargs)

        with mock.patch.object(tx.shutil, "rmtree", side_effect=fail_rmtree):
            with self.assertRaises(common.OpsError) as exc_ctx:
                onboarding_ops.run_setup(
                    runner,
                    release_dir=str(self.release_dir),
                    dry_run=False,
                    backup_dir=str(backup),
                )
        self.assertIn("codesign staged NMTrustList.kext failed", str(exc_ctx.exception))
        # Live artifacts/metadata are unchanged; only the preserved active
        # marker under the private state directory remains as evidence.
        after = tree_snapshot(self.root)
        live_after = {
            k: v for k, v in after.items() if not k.startswith("./private")
        }
        live_before = {
            k: v for k, v in before.items() if not k.startswith("./private")
        }
        self.assertEqual(live_after, live_before)
        self.assertTrue((backup / "manifest.json").is_file())
        interrupted = tx.detect_interrupted_setup(runner)
        self.assertIsNotNone(interrupted)
        self.assertEqual(os.path.abspath(interrupted["backup_dir"]), os.path.abspath(str(backup)))
        self.assertEqual(interrupted["manifest"]["status"], "in_progress")

        # Once cleanup works, the next apply recovers the interrupted
        # transaction, keeps old evidence, and completes a new transaction.
        runner2, _ = make_strict_runner(self.root)
        rep = onboarding_ops.run_setup(
            runner2,
            release_dir=str(self.release_dir),
            dry_run=False,
            backup_dir=str(backup),
        )
        self.assertTrue(rep["applied"])
        self.assertIsNotNone(rep["recovered_interrupted"])
        self.assertEqual(
            rep["recovered_interrupted"]["action"], "rolled_back_interrupted_setup"
        )
        old_manifest = json.loads((backup / "manifest.json").read_text())
        self.assertEqual(old_manifest["status"], "rolled_back")
        self.assertNotEqual(os.path.abspath(rep["backup_dir"]), os.path.abspath(str(backup)))
        self.assertTrue(backup.is_dir())

    def test_marker_fsync_failure_fails_closed_and_cleans_partial_marker(self):
        self.make_prepared_root(fresh=True)
        before = tree_snapshot(self.root)
        backup = self.tmp / "marker-sync-failure-backup"
        runner, state = make_strict_runner(self.root)
        real_fd = tx._fsync_fd

        def fail_marker_fd(fd, path, **kwargs):
            if kwargs.get("kind") == "active-marker":
                raise OSError(errno.EIO, "injected marker fsync EIO", path)
            return real_fd(fd, path, **kwargs)

        with mock.patch.object(tx, "_fsync_fd", side_effect=fail_marker_fd):
            with self.assertRaises(common.OpsError) as exc_ctx:
                onboarding_ops.run_setup(
                    runner,
                    release_dir=str(self.release_dir),
                    dry_run=False,
                    backup_dir=str(backup),
                )
        msg = str(exc_ctx.exception)
        self.assertIn("marker", msg.lower())
        self.assertIn("EIO", msg)
        self.assertEqual(tree_snapshot(self.root), before)
        self.assertFalse(backup.exists())
        self.assertFalse((self.root / "private").exists())
        self.assertIsNone(tx.detect_interrupted_setup(runner))
        self.assertEqual(state["signed_paths"], [])
        self.assertEqual(state["create_cmds"], [])

        runner2, _ = make_strict_runner(self.root)
        rep = self.run_setup_apply(
            runner2, backup_dir=str(self.tmp / "after-marker-fsync-failure")
        )
        self.assertTrue(rep["applied"])

    def test_rollback_marker_cleanup_failure_leaves_evidence_for_next_recovery(self):
        self.make_prepared_root(fresh=False)
        backup = self.tmp / "rollback-marker-cleanup-backup"
        runner, _ = make_strict_runner(self.root)
        real_swap = common.renamex_swap

        def fail_bundle_swap(path_a, path_b):
            if os.path.abspath(path_b) == os.path.abspath(
                str(self.root / common.LIVE_BUNDLE_REAL.lstrip("/"))
            ):
                raise common.OpsError(f"injected swap failure for {path_b}")
            return real_swap(path_a, path_b)

        with mock.patch.object(common, "renamex_swap", side_effect=fail_bundle_swap):
            with mock.patch.object(
                tx, "clear_active_marker",
                side_effect=OSError(errno.EIO, "injected marker cleanup EIO"),
            ):
                with self.assertRaises(common.OpsError) as exc_ctx:
                    onboarding_ops.run_setup(
                        runner,
                        release_dir=str(self.release_dir),
                        dry_run=False,
                        backup_dir=str(backup),
                    )
        self.assertIn("automatic reverse rollback restored", str(exc_ctx.exception))
        manifest = json.loads((backup / "manifest.json").read_text())
        self.assertEqual(manifest["status"], "rolled_back")
        self.assertTrue(manifest["rollback"]["verified"])
        self.assertTrue(manifest["rollback"].get("warnings"))
        interrupted = tx.detect_interrupted_setup(runner)
        self.assertIsNotNone(interrupted)
        self.assertEqual(interrupted["manifest"]["status"], "rolled_back")

        runner2, _ = make_strict_runner(self.root)
        rep = onboarding_ops.run_setup(
            runner2,
            release_dir=str(self.release_dir),
            dry_run=False,
            backup_dir=str(self.tmp / "after-rollback-marker-failure"),
        )
        self.assertTrue(rep["applied"])
        self.assertIsNotNone(rep["recovered_interrupted"])
        self.assertEqual(
            rep["recovered_interrupted"]["action"], "cleared_rolled_back_marker"
        )
        self.assertIsNone(tx.detect_interrupted_setup(runner2))

    def test_marker_cleanup_failure_after_commit_is_recovered_by_next_setup(self):
        self.make_prepared_root(fresh=True)
        backup = self.tmp / "commit-marker-cleanup-backup"
        runner, _ = make_strict_runner(self.root)
        with mock.patch.object(
            tx, "clear_active_marker",
            side_effect=OSError(errno.EIO, "injected marker cleanup EIO"),
        ):
            rep = self.run_setup_apply(runner, backup_dir=str(backup))
        self.assertTrue(rep["applied"])
        interrupted = tx.detect_interrupted_setup(runner)
        self.assertIsNotNone(interrupted)
        self.assertEqual(interrupted["manifest"]["status"], "committed")
        self.assertEqual(
            os.path.abspath(interrupted["backup_dir"]),
            os.path.abspath(rep["backup_dir"]),
        )

        runner2, _ = make_strict_runner(self.root)
        rep2 = self.run_setup_apply(
            runner2, backup_dir=str(self.tmp / "after-commit-marker-failure")
        )
        self.assertTrue(rep2["applied"])
        self.assertIsNotNone(rep2["recovered_interrupted"])
        self.assertEqual(rep2["recovered_interrupted"]["action"], "cleared_committed_marker")
        self.assertIsNone(tx.detect_interrupted_setup(runner2))


class TestRollbackRecoveryLimits(InstallerTransactionCase):
    def test_explicit_recovery_command_restores_everything_and_is_idempotent(self):
        self.make_prepared_root(fresh=True, efi=True, caches=True)
        efi = str(self.tmp / "efi" / "EFI_MOUNT")
        root_before = tree_snapshot(self.root)
        efi_before = tree_snapshot(pathlib.Path(efi))
        runner, _ = make_strict_runner(self.root)
        rep = self.run_setup_apply(runner, efi_root=efi)
        self.assertTrue(rep["applied"])
        self.assertNotEqual(tree_snapshot(self.root), root_before)

        cmd = rep["rollback_command"]
        self.assertNotIn("<", cmd)
        self.assertIn(rep["backup_dir"], cmd)
        # Execute the equivalent CLI command in the isolated fake root.
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = cli.main(
                ["rollback", "--backup-dir", rep["backup_dir"], "--root", str(self.root), "--apply", "--json"],
                runner=runner,
            )
        self.assertEqual(rc, 0, buf.getvalue())
        rb = json.loads(buf.getvalue())
        self.assertEqual(rb["status"], "rolled_back")
        self.assertTrue(rb["verified"])
        self.assertEqual(tree_snapshot(self.root), root_before)
        self.assertEqual(tree_snapshot(pathlib.Path(efi)), efi_before)

        # Second explicit rollback is an idempotent verified no-op.
        rb2 = mutate_ops.run_rollback(runner, backup_dir=rep["backup_dir"], dry_run=False)
        self.assertEqual(rb2["status"], "rolled_back")
        self.assertTrue(rb2["verified"])
        self.assertTrue(all(e["status"] == "already_restored" for e in rb2["entries"]))
        self.assertEqual(tree_snapshot(self.root), root_before)

    def test_rollback_failure_preserves_evidence_and_real_recovery_command(self):
        self.make_prepared_root(fresh=False)
        root_before = tree_snapshot(self.root)
        backup = self.tmp / "rb-fail"
        runner, state = make_strict_runner(self.root)

        # Fail an nvmtl swap during installation (after the driver bundle was
        # replaced), then fail the rollback swap that would restore the bundle.
        real_swap = common.renamex_swap
        backup_abs = str(backup)

        def swap(path_a, path_b, *args, **kwargs):
            if path_a.startswith(backup_abs) and path_b.endswith("NVMTLDriver.bundle"):
                raise common.OpsError(f"injected rollback swap failure for {path_b}")
            if path_b.endswith(".dylib"):
                raise common.OpsError(f"injected install swap failure for {path_b}")
            return real_swap(path_a, path_b)

        with mock.patch.object(common, "renamex_swap", side_effect=swap):
            with self.assertRaises(common.OpsError) as exc_ctx:
                onboarding_ops.run_setup(
                    runner, release_dir=str(self.release_dir),
                    dry_run=False, backup_dir=str(backup),
                )
        msg = str(exc_ctx.exception)
        self.assertIn("automatic reverse rollback FAILED", msg)
        self.assertIn(str(backup), msg)
        self.assertNotIn("<", msg)
        self.assertTrue(backup.is_dir())
        manifest = json.loads((backup / "manifest.json").read_text())
        self.assertEqual(manifest["status"], "rollback_failed")
        self.assertFalse(manifest["rollback"]["verified"])
        self.assertTrue((backup / "rollback-failed.json").is_file())
        self.assertTrue(manifest["rollback"]["errors"])
        # Evidence and active marker survive a rollback failure.
        self.assertTrue(any((backup / "files").iterdir()))
        self.assertIsNotNone(tx.detect_interrupted_setup(runner))
        recovery = manifest["rollback"]["recovery_command"]
        self.assertIn(str(backup), recovery)
        self.assertNotIn("<", recovery)

        # While the fault is still active, a following setup attempts safe
        # recovery and fails closed without starting a new transaction.
        with mock.patch.object(common, "renamex_swap", side_effect=swap):
            with self.assertRaises(common.OpsError) as next_ctx:
                onboarding_ops.run_setup(
                    runner, release_dir=str(self.release_dir),
                    dry_run=False, backup_dir=str(self.tmp / "after-fail"),
                )
        self.assertIn("rollback incomplete", str(next_ctx.exception))
        self.assertFalse((self.tmp / "after-fail").exists())

        # Once the fault is removed the explicit recovery command restores state.
        rb = mutate_ops.run_rollback(runner, backup_dir=str(backup), dry_run=False)
        self.assertEqual(rb["status"], "rolled_back")
        self.assertTrue(rb["verified"])
        self.assertEqual(tree_snapshot(self.root), root_before)
        self.assertIsNone(tx.detect_interrupted_setup(runner))

    def test_interrupted_previous_setup_is_recovered_safely(self):
        # Simulate a crash mid-transaction by leaving an in-progress manifest,
        # marker and one partially mutated path.
        self.make_prepared_root(fresh=False)
        root_before = tree_snapshot(self.root)
        backup = self.tmp / "interrupted"
        # Use the strict runner so snapshot itself exercises real backup paths.
        runner, _ = make_strict_runner(self.root)
        txn = tx.SetupTransaction(runner, backup_dir=str(backup), purpose="setup")
        txn.acquire()
        staged = self.tmp / "staged-bundle"
        shutil.copytree(self.root / common.LIVE_BUNDLE_REAL.lstrip("/"), staged, symlinks=True)
        (staged / "MARKER").write_text("partial-new\n", encoding="utf-8")
        txn.prepare([{
            "live_path": str(self.root / common.LIVE_BUNDLE_REAL.lstrip("/")),
            "system_path": common.LIVE_BUNDLE_REAL,
            "restore": "atomic",
            "label": "NVMTLDriver.bundle",
        }])
        txn.begin()
        txn.install_tree(
            str(self.root / common.LIVE_BUNDLE_REAL.lstrip("/")),
            str(staged),
            step="install_bundle",
        )
        # Do NOT commit/rollback: simulate abrupt interruption.
        self.assertIsNotNone(tx.detect_interrupted_setup(runner))

        # Dry-run must fail closed without writes and give the recovery command.
        before_dry = tree_snapshot(self.root)
        with self.assertRaises(common.OpsError) as dry_ctx:
            onboarding_ops.run_setup(
                runner, release_dir=str(self.release_dir),
                dry_run=True, backup_dir=str(self.tmp / "dry-ignored"),
            )
        self.assertIn("interrupted previous setup", str(dry_ctx.exception))
        self.assertIn(str(backup), str(dry_ctx.exception))
        self.assertEqual(tree_snapshot(self.root), before_dry)

        # Apply auto-recovers the interrupted transaction, then succeeds cleanly.
        rep = onboarding_ops.run_setup(
            runner, release_dir=str(self.release_dir),
            dry_run=False, backup_dir=str(self.tmp / "fresh-backup"),
            rebuild_auxkc=False,
        )
        self.assertTrue(rep["applied"])
        self.assertIsNotNone(rep["recovered_interrupted"])
        self.assertEqual(rep["recovered_interrupted"]["action"], "rolled_back_interrupted_setup")
        old_manifest = json.loads((backup / "manifest.json").read_text())
        self.assertEqual(old_manifest["status"], "rolled_back")
        self.assertNotIn("MARKER", [p.name for p in (self.root / common.LIVE_BUNDLE_REAL.lstrip("/")).rglob("*")])


    def test_standalone_trust_sync_first_install_and_rollback(self):
        # Fresh trust-sync case: NMTrustList.kext and AuxKC absent, other four
        # required bundles present.  Must stage/verify the trust list first.
        root = self.root
        shutil.rmtree(root / common.NMTRUST_LIST_KEXT.lstrip("/"))
        auxkc = root / common.AUXKC_PATH.lstrip("/")
        auxkc.unlink()
        before = tree_snapshot(root)
        backup = self.tmp / "trust-backup"
        runner, state = make_strict_runner(root)
        rep = mutate_ops.run_trust_sync(
            runner, dry_run=False, backup_dir=str(backup)
        )
        self.assertTrue(rep["applied"])
        self.assertTrue((root / common.NMTRUST_LIST_KEXT.lstrip("/") / "Contents/Info.plist").is_file())
        self.assertTrue(auxkc.is_file())
        self.assertEqual(len(state["create_cmds"]), 1)
        create = state["create_cmds"][0]
        self.assertIn("-A", create)
        self.assertNotIn("--aux-path", create)
        self.assertIn("staging", pathlib.Path(create[create.index("-A") + 1]).parts)
        rb = mutate_ops.run_rollback(runner, backup_dir=str(backup), dry_run=False)
        self.assertTrue(rb["verified"])
        self.assertEqual(tree_snapshot(root), before)

    def test_optional_daemon_changes_rollback_after_later_oc_failure(self):
        # Existing optional daemon artifacts must be captured and restored
        # (content, metadata and inode) when a later optional phase fails.
        for sys_path, data, mode in (
            (common.UNIFIED_CONF_PATH, b"# existing conf\n", 0o640),
            (common.UNIFIED_DAEMON_PLIST, b"<plist>existing</plist>\n", 0o644),
            (common.UNIFIED_DAEMON_SCRIPT, b"#!/bin/bash\nexit 0\n", 0o750),
        ):
            p = self.root / sys_path.lstrip("/")
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
            p.chmod(mode)
        self._run_fault(
            fresh=False, efi=True,
            runner_kwargs={"fail_tokens": [".config.plist.nullarc."]},
            setup_kwargs={"consolidate_daemons": True},
        )

    def test_packaged_release_includes_transaction_and_emitted_rollback_command_works(self):
        packaged_tx = self.release_dir / "tools" / "nullarc_ctl" / "transaction.py"
        self.assertTrue(packaged_tx.is_file(), "release archive must bundle transaction.py")
        self.assertEqual(
            packaged_tx.read_bytes(),
            (REPO_ROOT / "tools" / "nullarc_ctl" / "transaction.py").read_bytes(),
        )
        self.make_prepared_root(fresh=True)
        root_before = tree_snapshot(self.root)
        backup = self.tmp / "packaged-backup"
        runner, _ = make_strict_runner(self.root)
        rep = self.run_setup_apply(runner, backup_dir=str(backup))
        self.assertTrue(rep["applied"])

        command = shlex.split(rep["rollback_command"])
        self.assertEqual(command[:2], ["sudo", "./nullarc-ctl"])
        rollback_args = command[2:]
        self.assertIn("--backup-dir", rollback_args)
        self.assertIn("--apply", rollback_args)

        packaged_cli = self.release_dir / "nullarc-ctl"
        self.assertTrue(packaged_cli.is_file())
        mock_dir = self.tmp / "isolated-mocks"
        mock_dir.mkdir()
        tool_log = mock_dir / "tool-invocations.log"
        sentinel = mock_dir / "sentinel"
        sentinel.write_text(
            "#!/bin/sh\n"
            "printf '%s %s\\n' \"$0\" \"$*\" >> \"$NULLARC_TEST_TOOL_LOG\"\n"
            "exit 99\n",
            encoding="utf-8",
        )
        sentinel.chmod(0o755)
        env = dict(os.environ)
        env["NULLARC_TEST_TOOL_LOG"] = str(tool_log)
        env.pop("PYTHONPATH", None)
        for name in (
            "KMUTIL", "CODESIGN", "PLUTIL", "OCVALIDATE", "LAUNCHCTL", "BASH",
            "CSRUTIL", "DISKUTIL", "SHASUM", "NVRAM", "SYSCTL", "PGREP",
            "SW_VERS", "UNZIP",
        ):
            env[f"NULLARC_{name}_BIN"] = str(sentinel)
        cwd = self.tmp / "isolated-cwd"
        cwd.mkdir()
        proc = subprocess.run(
            [sys.executable, "-B", str(packaged_cli), *rollback_args],
            cwd=str(cwd),
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        header, _, payload = proc.stdout.partition("\n")
        self.assertIn("nullarc-ctl rollback [APPLIED]", header)
        parsed = json.loads(payload)
        self.assertEqual(parsed["status"], "rolled_back")
        self.assertTrue(parsed["verified"])
        self.assertFalse(
            tool_log.exists(),
            f"rollback unexpectedly invoked system tools: {tool_log.read_text() if tool_log.exists() else ''}",
        )
        self.assertEqual(tree_snapshot(self.root), root_before)

    def test_rollback_dry_run_is_read_only(self):
        self.make_prepared_root(fresh=True)
        runner, _ = make_strict_runner(self.root)
        rep = self.run_setup_apply(runner)
        after_apply = tree_snapshot(self.root)
        dry = mutate_ops.run_rollback(runner, backup_dir=rep["backup_dir"], dry_run=True)
        self.assertTrue(dry["dry_run"])
        self.assertEqual(dry["status"], "would_rollback")
        self.assertEqual(tree_snapshot(self.root), after_apply)
        manifest = json.loads((pathlib.Path(rep["backup_dir"]) / "manifest.json").read_text())
        self.assertEqual(manifest["status"], "committed")


if __name__ == "__main__":
    unittest.main(verbosity=2)
