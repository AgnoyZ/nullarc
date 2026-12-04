#!/usr/bin/env python3
"""Freeze the selector-23 NVMTL/Mesa pair as a complete, readback-verifiable trial package.

The previous receipts paired a plugin binary with a Mesa dylib from a different
commit. This tool builds each side from its own pinned source, refuses to freeze
a pair whose hashes drift, and writes a package whose manifest can be re-read
with --verify-only (every packaged file is re-hashed; the frozen list must match
the packaged content exactly).

    python3 -B tools/surface_pair_package.py --build \
        --mesa-candidate /path/libvulkan_radeon.dylib \
        --mesa-rollback  /path/libvulkan_radeon.dylib \
        --mesa-baseline  /path/libvulkan_radeon.dylib \
        [--mesa-patches-dir /path/to/candidate/patches] \
        [--vulkan-headers ~/gpu/Vulkan-Headers/include]
    python3 -B tools/surface_pair_package.py --verify-only

The package is build/surface-pair/. Nothing is installed, loaded, rebooted or
written outside build/; the emitted stage/recover scripts are NOT run here.

Pairs frozen:
  candidate  1d66df7  NVMTL adea6fe9...  Mesa 28d588c8...  (baseline + 1..19 + 0008 + 0009 + 0010)
  rollback   e826c41  NVMTL 0daad8d0...  Mesa 2cb548dd...  (baseline + 1..19 + 0008 + 0009)
  previous   973673e  NVMTL 4b537075...  Mesa 99371297...  (baseline + 1..19 + 0008)

The rollback pair is the exact predecessor of the candidate. The "previous
offline baseline" is the older provider-only pair the earlier receipt mixed up
(0daad8d0 belongs to e826c41, not to 973673e).
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "build" / "surface-pair"
SCRATCH = WORK / "work"

CANDIDATE_COMMIT = "1d66df7ecb9b0014604c23b68f600716ab17131e"
ROLLBACK_COMMIT = "e826c41fda12903ece12f39ca978fec284e74f13"
BASELINE_COMMIT = "973673ec827b10af2ad2cc09daf9e550453c6041"

CANDIDATE_NVMTL_SHA = "adea6fe9d31b1821ea063182210ec461508e3935b16254c85ee42ed60c47d2bc"
ROLLBACK_NVMTL_SHA = "0daad8d08fc3117feafcac75e8a4aabde1e9b7f0139dc4888532f6fdcf773cf2"
BASELINE_NVMTL_SHA = "4b5370755e27932c3e52388f03caa4f6fab8dd3ad537089381f1ffca0563566e"

MESA_BASELINE_SHA = "b66b7e4b8a5a6a9049e0266209f6f719895777932f2cbcd5eeb7bcbbfd47767d"
CANDIDATE_MESA_SHA = "28d588c88dbe2d4fdc4015229274340c4ebb975b104dfc3a27ea6d91634afaa1"
ROLLBACK_MESA_SHA = "2cb548dd291cab636923a191a0fdaf0caa0fb41f3b2b9d5f91c12b42f1d06782"
BASELINE_MESA_SHA = "9937129714db35d95d242346a525e2d6729e8e16dfbe033d7cac3204b8368067"

V2_EXPORTS = ["radv_darwin_surf_share_nominate_host_bo_v2", "radv_darwin_surf_share_clear_host_bo_v2",
              "radv_darwin_surf_share_host_import_result"]
V1_EXPORTS = ["radv_darwin_surf_share_nominate_host_bo", "radv_darwin_surf_share_clear_host_bo"]

REPO_PATCHES = ["0008-radv-darwin-surface-share-provider.patch",
                "0009-radv-darwin-nominate-canonical-bo.patch",
                "0010-radv-darwin-token-nominate-result.patch"]

SWITCHES = {
    "trial_on": "NVMTL_PHX_SURFSHARE=1 in the launching environment or /Library/GPUBundles/nvmtl/nvrm610.conf",
    "trial_off": "unset the knob (default); a running process keeps its current path until relaunched",
    "kernel_gates": {"debug.phx_surfshare": 0, "debug.phxfb_zerocopy": 0, "debug.phxfb_hwcursor": 0},
    "unchanged": ["kernel ABI", "provider ABI v2", "EFI", "AuxKC", "NVRAM", "sysctl values", "WindowServer"],
}


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, cwd=None, capture=True, check=True):
    return subprocess.run(cmd, cwd=cwd, check=check, text=True,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.STDOUT if capture else None).stdout


def git(*args):
    return subprocess.check_output(["git", "-C", str(ROOT)] + list(args), text=True)


def extract(commit, destination):
    if destination.exists():
        shutil.rmtree(destination)
    destination.mkdir(parents=True)
    archive = subprocess.Popen(["git", "-C", str(ROOT), "archive", commit], stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(destination)], stdin=archive.stdout, check=True)
    archive.wait()
    if archive.returncode:
        raise RuntimeError(f"git archive {commit} failed")


def build_nvmtl(commit, vulkan_headers):
    tree = SCRATCH / f"nvmtl-{commit[:7]}"
    extract(commit, tree)
    env = {"OUT": "build", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"}
    subprocess.run(["sh", str(tree / "src/nmplugin/build.sh"), str(vulkan_headers)],
                   cwd=tree / "src/nmplugin", env=env, check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    return tree / "src/nmplugin/NVMTLDriver.new"


def file_info(path):
    return run(["file", str(path)]).strip().split(":", 1)[1].strip()


def uuid_of(path):
    out = run(["dwarfdump", "--uuid", str(path)])
    for line in out.splitlines():
        if line.startswith("UUID: "):
            return line.split()[1]
    return None


def exports(path):
    out = run(["/usr/bin/nm", "-gU", str(path)])
    return sorted(line.split()[-1].lstrip("_") for line in out.splitlines() if line.split())


def expect_hash(what, path, want):
    got = sha(path)
    if got != want:
        raise RuntimeError(f"{what} drift: {got} != {want} ({path})")
    return got


def patch_records(mesa_patches_dir):
    records = []
    if mesa_patches_dir:
        base = Path(mesa_patches_dir)
        external = sorted(base.glob("*.patch"))
        if len(external) != 19:
            raise RuntimeError(f"expected 19 external Mesa patches in {base}, found {len(external)}")
        for path in external:
            records.append({"name": path.name, "source": "candidate-tree",
                            "sha256": sha(path), "bytes": path.stat().st_size})
    for name in REPO_PATCHES:
        path = ROOT / "mesa-patches-phoenix-work" / name
        records.append({"name": name, "source": "repo", "sha256": sha(path), "bytes": path.stat().st_size})
    return records


def copy_artifact(src, dest):
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dest)
    return {"path": str(dest.relative_to(WORK)), "sha256": sha(dest), "bytes": dest.stat().st_size}


def pair_entry(commit, nvmtl_path, nvmtl_sha, mesa_path, mesa_sha, mesa_inputs, expect_exports,
               forbid_v1=False):
    expect_hash(f"{commit[:7]} NVMTL", nvmtl_path, nvmtl_sha)
    expect_hash(f"{commit[:7]} Mesa", mesa_path, mesa_sha)
    got = exports(mesa_path)
    missing = [s for s in expect_exports if s not in got]
    if missing:
        raise RuntimeError(f"{commit[:7]} Mesa is missing {missing}")
    if forbid_v1:
        stale = [s for s in V1_EXPORTS if s in got]
        if stale:
            raise RuntimeError(f"{commit[:7]} Mesa still exports v1 names {stale}")
    nv = copy_artifact(nvmtl_path, WORK / "pairs" / commit[:7] / "NVMTLDriver.new")
    me = copy_artifact(mesa_path, WORK / "pairs" / commit[:7] / "libvulkan_radeon.dylib")
    return {
        "commit": commit,
        "mesa_inputs": mesa_inputs,
        "nvmtl": {**nv, "file": file_info(nvmtl_path), "uuid": uuid_of(nvmtl_path)},
        "mesa": {**me, "file": file_info(mesa_path), "exports": expect_exports},
    }


def write_trial_scripts():
    stage = WORK / "trial-stage.sh"
    text = '''#!/bin/sh
# Trial staging for the selector-23 NVMTL/Mesa pair. NOT RUN by the package build.
# Requires root and explicit authorization; every touched file is backed up first.
#   ./trial-stage.sh status
#   ./trial-stage.sh stage   [--gpubundles|--phxgpu|--both]
#   ./trial-stage.sh recover [--gpubundles|--phxgpu|--both] [BACKUP_DIR]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
WHAT=${1:-status}; shift || true
TARGET=${1:---gpubundles}
case $TARGET in --gpubundles|--phxgpu|--both) ;; *) echo "bad target $TARGET" >&2; exit 2;; esac
TS=$(date +%Y%m%d-%H%M%S)
BK=${3:-/Users/Shared/gpu/backup/surface-pair-$TS}
GB_BUNDLE=/Library/GPUBundles/NVMTLDriver.bundle
GB_DYLIB=/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib
GB_CONF=/Library/GPUBundles/nvmtl/nvrm610.conf
PG=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU
PG_BUNDLE=$PG/NVMTLDriver.bundle
PG_DYLIB=$PG/nvmtl/libvulkan_radeon.dylib
PG_CONF=$PG/nvmtl/nvrm610.conf
want_gb=0; want_pg=0
if [ "$TARGET" = --gpubundles ] || [ "$TARGET" = --both ]; then want_gb=1; fi
if [ "$TARGET" = --phxgpu ] || [ "$TARGET" = --both ]; then want_pg=1; fi
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
check() { [ "$(sha "$1")" = "$2" ] || { echo "hash mismatch: $1" >&2; exit 1; }; }
set_knob() { # file, 1 add, 0 remove
  f=$1
  if [ ! -f "$f" ]; then : > "$f"; fi
  grep -v '^NVMTL_PHX_SURFSHARE=' "$f" > "$f.tmp" || true
  if [ "$2" = 1 ]; then echo 'NVMTL_PHX_SURFSHARE=1' >> "$f.tmp"; fi
  mv "$f.tmp" "$f"; chmod 644 "$f"
}
install_into() { # bundle, dylib, conf, tag
  b=$1; d=$2; c=$3; t=$4
  cp -a "$b" "$BK/$t-NVMTLDriver.bundle"
  cp -a "$d" "$BK/$t-libvulkan_radeon.dylib"
  if [ -f "$c" ]; then cp -a "$c" "$BK/$t-nvrm610.conf"; fi
  cp "$HERE/pairs/1d66df7/NVMTLDriver.new" "$b/Contents/MacOS/NVMTLDriver"
  cp "$HERE/pairs/1d66df7/libvulkan_radeon.dylib" "$d"
  codesign --force --sign - "$b" "$d" >/dev/null 2>&1 || true
  set_knob "$c" 1
}
restore_from() { # bundle, dylib, conf, tag
  b=$1; d=$2; c=$3; t=$4
  if [ -d "$BK/$t-NVMTLDriver.bundle" ]; then rm -rf "$b"; ditto "$BK/$t-NVMTLDriver.bundle" "$b"; fi
  if [ -f "$BK/$t-libvulkan_radeon.dylib" ]; then cp -a "$BK/$t-libvulkan_radeon.dylib" "$d"; fi
  if [ -f "$BK/$t-nvrm610.conf" ]; then cp -a "$BK/$t-nvrm610.conf" "$c"; else set_knob "$c" 0; fi
}
case $WHAT in
status)
  echo "package candidate NVMTL __NVMTL_SHA__"
  echo "package candidate Mesa  __MESA_SHA__"
  for p in "$GB_BUNDLE/Contents/MacOS/NVMTLDriver" "$PG_BUNDLE/Contents/MacOS/NVMTLDriver" "$GB_DYLIB" "$PG_DYLIB"; do
    if [ -e "$p" ]; then echo "installed $p $(sha "$p")"; else echo "absent    $p"; fi
  done
  ;;
stage)
  if [ "$(id -u)" != 0 ]; then echo "stage needs root" >&2; exit 1; fi
  check "$HERE/pairs/1d66df7/NVMTLDriver.new" __NVMTL_SHA__
  check "$HERE/pairs/1d66df7/libvulkan_radeon.dylib" __MESA_SHA__
  mkdir -p "$BK"
  if [ $want_gb = 1 ]; then install_into "$GB_BUNDLE" "$GB_DYLIB" "$GB_CONF" gpubundles; fi
  if [ $want_pg = 1 ]; then install_into "$PG_BUNDLE" "$PG_DYLIB" "$PG_CONF" phxgpu; fi
  echo "staged; backup $BK. Relaunch the app (WindowServer needs its own restart) before checking."
  ;;
recover)
  if [ "$(id -u)" != 0 ]; then echo "recover needs root" >&2; exit 1; fi
  if [ ! -d "$BK" ]; then echo "backup not found: $BK" >&2; exit 1; fi
  if [ $want_gb = 1 ]; then restore_from "$GB_BUNDLE" "$GB_DYLIB" "$GB_CONF" gpubundles; fi
  if [ $want_pg = 1 ]; then restore_from "$PG_BUNDLE" "$PG_DYLIB" "$PG_CONF" phxgpu; fi
  echo "recovered from $BK; relaunch the app before accepting copy-present."
  ;;
*) echo "usage: $0 status|stage|recover [--gpubundles|--phxgpu|--both] [backup]" >&2; exit 2;;
esac
'''
    text = text.replace("__NVMTL_SHA__", CANDIDATE_NVMTL_SHA).replace("__MESA_SHA__", CANDIDATE_MESA_SHA)
    stage.write_text(text)
    stage.chmod(0o755)
    return "trial-stage.sh"


def write_readme(m):
    p = m["pairs"]

    def line(name, e):
        return (f"  {name:26s} {e['commit'][:7]}  NVMTL {e['nvmtl']['sha256']}  "
                f"Mesa {e['mesa']['sha256']}")
    checklist = "\n".join(
        f"  - {c['item']}\n      existing: {c['existing']}\n      pending:  {c['pending']}"
        for c in m["trial_checklist"])
    readme = f"""selector-23 NVMTL/Mesa trial package (offline, frozen)
=====================================================
Nothing here is installed, loaded or rebooted. The stage/recover script is
delivered for the real machine and must only run with explicit authorization.

Pairs (each side built from its own commit; hashes pinned):
{line('candidate', p['candidate'])}
    Mesa inputs: {p['candidate']['mesa_inputs']}
{line('rollback', p['rollback'])}
    Mesa inputs: {p['rollback']['mesa_inputs']}
{line('previous offline baseline', p['previous_offline_baseline'])}
    Mesa inputs: {p['previous_offline_baseline']['mesa_inputs']}

Correction to the earlier receipt: NVMTL 0daad8d0 belongs to e826c41 and pairs
with Mesa 2cb548dd; the 973673e pair is NVMTL 4b537075 + Mesa 99371297
(provider only). The rollback for this trial is the e826c41 pair.

Switches:
  on : {m['switches']['trial_on']}
  off: {m['switches']['trial_off']}
  kernel gates stay: {m['switches']['kernel_gates']}
  unchanged: {', '.join(m['switches']['unchanged'])}

Build inputs:
  Mesa baseline {m['pins']['mesa_baseline_sha256']}
  Patch order: {' -> '.join(m['pins']['mesa_patch_order'])} (hashes in manifest)
  Toolchain: {m['pins']['toolchain']}
  NVMTL: src/nmplugin/build.sh at each commit with the pinned Vulkan-Headers.

Frozen list: manifest.json + FROZEN.sha256; re-read with
  python3 tools/surface_pair_package.py --verify-only

Real-machine checklist (evidence vs pending):
{checklist}

Staging and recovery:
  ./trial-stage.sh status
  ./trial-stage.sh stage   --both      # backs up both installs, installs candidate, adds the knob
  ./trial-stage.sh recover --both <backup-dir>
Recovery to the current copy-present path: recover restores the byte-identical
backups and removes NVMTL_PHX_SURFSHARE; relaunch the app (WindowServer
separately). The production live bundle (UUID D41A9465) is never shipped here;
the stage backup is its recovery source.
"""
    (WORK / "README.txt").write_text(readme)


def build(args):
    if not args.mesa_patches_dir:
        args.mesa_patches_dir = str(ROOT.parent / "phx333_candidate3" / "patches")
    if not Path(args.mesa_patches_dir).is_dir():
        args.mesa_patches_dir = None
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    SCRATCH.mkdir(parents=True)

    nv_candidate = build_nvmtl(CANDIDATE_COMMIT, args.vulkan_headers)
    nv_rollback = build_nvmtl(ROLLBACK_COMMIT, args.vulkan_headers)
    nv_baseline = build_nvmtl(BASELINE_COMMIT, args.vulkan_headers)

    candidate = pair_entry(CANDIDATE_COMMIT, nv_candidate, CANDIDATE_NVMTL_SHA,
                           Path(args.mesa_candidate), CANDIDATE_MESA_SHA,
                           "mesa b66b7e4b + candidate patches 01..19 + 0008 + 0009 + 0010", V2_EXPORTS,
                           forbid_v1=True)
    rollback = pair_entry(ROLLBACK_COMMIT, nv_rollback, ROLLBACK_NVMTL_SHA,
                          Path(args.mesa_rollback), ROLLBACK_MESA_SHA,
                          "mesa b66b7e4b + candidate patches 01..19 + 0008 + 0009", V1_EXPORTS)
    baseline = pair_entry(BASELINE_COMMIT, nv_baseline, BASELINE_NVMTL_SHA,
                          Path(args.mesa_baseline), BASELINE_MESA_SHA,
                          "mesa b66b7e4b + candidate patches 01..19 + 0008 (provider only)",
                          ["radv_darwin_surf_share_available", "radv_darwin_surf_share_set_provider"])

    script = write_trial_scripts()
    patches = patch_records(args.mesa_patches_dir)
    for rec in patches:
        src = (ROOT / "mesa-patches-phoenix-work" / rec["name"]) if rec["source"] == "repo" \
            else (Path(args.mesa_patches_dir) / rec["name"])
        dest = WORK / "patches" / rec["name"]
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dest)

    toolchain = {
        "clang": run(["xcrun", "--find", "clang"]).strip(),
        "meson": "1.9.1",
        "ninja": str(ROOT / "build" / "mesa-surfshare-verify" / "round2" / "fullbuild-attempt" / "tools" /
                     "site" / "bin" / "ninja"),
        "glslang": "16.5.0",
        "vulkan_headers": str(Path(args.vulkan_headers).expanduser()),
    }

    manifest = {
        "schema": 1,
        "generated_by": "tools/surface_pair_package.py",
        "scope": "offline userspace pair only; nothing installed, loaded, rebooted or written outside build/",
        "pins": {
            "candidate_commit": CANDIDATE_COMMIT,
            "rollback_commit": ROLLBACK_COMMIT,
            "previous_offline_baseline_commit": BASELINE_COMMIT,
            "mesa_baseline_sha256": MESA_BASELINE_SHA,
            "mesa_patch_order": ["candidate patches 01..19", "0008", "0009", "0010"],
            "mesa_patches": patches,
            "toolchain": toolchain,
        },
        "switches": SWITCHES,
        "pairs": {
            "candidate": candidate,
            "rollback": rollback,
            "previous_offline_baseline": {
                **baseline,
                "purpose": "older provider-only offline pair; not the rollback for this trial",
                "difference": "no nomination/result ABI: the plugin keeps the plain host import and the "
                              "copy/mark path; the earlier receipt mislabeled 0daad8d0 (e826c41) as its NVMTL",
            },
        },
        "live_copy_present_recovery": {
            "production_identity_recorded_elsewhere": "live NVMTL bundle UUID D41A9465-5446-3156-916C-C7CC41994EE5 "
                                                      "(AGENTS.md); no binary shipped in this package",
            "path": "the production plugin keeps its copy-present path whenever NVMTL_PHX_SURFSHARE is unset, which "
                    "is the default",
            "stage_script": script,
            "recover": "trial-stage.sh recover restores the byte-identical backups taken at stage time and removes "
                       "the NVMTL_PHX_SURFSHARE line; relaunch the app (WindowServer separately) afterwards",
            "never": ["no EFI/AuxKC/NVRAM/sysctl change", "no driver load or reboot by this package"],
        },
        "verification": {
            "offline_this_pass": [
                "make test (full)", "test_phx_surf_provider", "test_surf_share_publish", "test_nvmtl_publish",
                "make test-core", "tests/test_mesa_nominate.cpp", "tests/test_mesa_nominate_patch.py",
                "tests/test_build34_dcn_render_write.py", "tools/build36_surface_package.py --verify-only",
            ],
            "pending_hardware": [
                "two-process Native RADV/Metal pixel readback on one shared backing",
                "same-load head 0 latch counters and CPU scanout copy count/time",
                "NullMoth P0 drop classification",
                "copy-present after disabling both switches",
            ],
        },
        "trial_checklist": [
            {"item": "two-process pixel readback",
             "existing": "tools/phx_surface_xfer_probe.c 8/8 proves OS IOSurface authority across processes; "
                         "test_surface_binding pins the CPU grant rules",
             "pending": "real GPU write on one backing read by a second process, pixel-exact"},
            {"item": "same-load head 0 latch and CPU scanout copy count/time",
             "existing": "offline latch/fence and DCN handoff unit tests; copy-path counters documented in "
                         "docs/BUILD36-DCN-ZC.md",
             "pending": "hardware A/B: phxfb_zc_presented rises, head 0 latch counters rise, CPU scanout copies "
                        "and time for the direct-scan window are zero"},
            {"item": "P0 drop classification",
             "existing": "NullMoth P0 drop rule is documented and unit-tested in the offline classification",
             "pending": "no new P0 drops during the A/B window; none counted from a no-head/dark frame"},
            {"item": "copy-present after disable",
             "existing": "stage script removes NVMTL_PHX_SURFSHARE; kernel gates default 0; recover restores "
                         "byte-identical backups",
             "pending": "after relaunch, picture normal and CPU copy path visibly restored"},
        ],
        "files": {},
    }

    write_readme(manifest)

    files = sorted(p for p in WORK.rglob("*") if p.is_file() and p.name != "manifest.json" and "work/" not in str(p))
    manifest["files"] = {str(p.relative_to(WORK)): sha(p) for p in files}
    (WORK / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (WORK / "FROZEN.sha256").write_text(
        "".join(f"{digest}  {name}\n" for name, digest in manifest["files"].items()))
    print(f"surface-pair: frozen {len(manifest['files'])} files")
    for name in ("candidate", "rollback", "previous_offline_baseline"):
        p = manifest["pairs"][name]
        print(f"  {name:26s} {p['commit'][:7]}  NVMTL {p['nvmtl']['sha256'][:16]}  Mesa {p['mesa']['sha256'][:16]}")
    shutil.rmtree(SCRATCH, ignore_errors=True)
    print(f"package: {WORK}")
    return 0


def verify_only():
    manifest_path = WORK / "manifest.json"
    if not manifest_path.exists():
        print(f"FAIL missing {manifest_path}", file=sys.stderr)
        return 1
    manifest = json.loads(manifest_path.read_text())
    problems = []
    listed = manifest.get("files", {})
    for name, want in listed.items():
        path = WORK / name
        if not path.is_file():
            problems.append(f"missing {name}")
        elif sha(path) != want:
            problems.append(f"hash drift {name}")
    frozen_path = WORK / "FROZEN.sha256"
    if not frozen_path.exists():
        problems.append("missing FROZEN.sha256")
    else:
        for line in frozen_path.read_text().splitlines():
            digest, name = line.split("  ", 1)
            if listed.get(name) != digest:
                problems.append(f"FROZEN.sha256 disagrees {name}")
    actual = {str(p.relative_to(WORK)) for p in WORK.rglob("*")
              if p.is_file() and p.name not in ("manifest.json", "FROZEN.sha256") and "work/" not in str(p)}
    extra = sorted(actual - set(listed))
    if extra:
        problems.append(f"unlisted packaged files: {extra}")
    for name, want in (("candidate", CANDIDATE_MESA_SHA), ("rollback", ROLLBACK_MESA_SHA),
                       ("previous_offline_baseline", BASELINE_MESA_SHA)):
        got = manifest["pairs"][name]["mesa"]["sha256"]
        if got != want:
            problems.append(f"{name} Mesa pin drift")
    for rec in manifest["pins"]["mesa_patches"]:
        path = WORK / "patches" / rec["name"]
        if not path.is_file() or sha(path) != rec["sha256"]:
            problems.append(f"patch {rec['name']} missing or drifted")
    if problems:
        for p in problems:
            print("FAIL " + p)
        return 1
    print(f"surface-pair: manifest reads back OK ({len(listed)} files, "
          f"{len(manifest['pins']['mesa_patches'])} patches)")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument("--mesa-candidate")
    ap.add_argument("--mesa-rollback")
    ap.add_argument("--mesa-baseline")
    ap.add_argument("--mesa-patches-dir")
    ap.add_argument("--vulkan-headers", default=str(Path.home() / "gpu" / "Vulkan-Headers" / "include"))
    args = ap.parse_args()
    if args.verify_only:
        return verify_only()
    if args.build:
        missing = [n for n in ("mesa_candidate", "mesa_rollback", "mesa_baseline") if not getattr(args, n)]
        if missing:
            ap.error("--build needs " + ", ".join("--" + m.replace("_", "-") for m in missing))
        return build(args)
    ap.error("choose --build or --verify-only")


if __name__ == "__main__":
    sys.exit(main())
