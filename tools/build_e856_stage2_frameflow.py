#!/usr/bin/env python3
"""Build the independent stage-2 frame-flow package ON TOP OF the frozen e856 package.

What it does:
  1. verifies the source e856 package against its own FROZEN.sha256 (refuses on any mismatch),
  2. copies it (the original is never modified),
  3. overlays the stage-2 runbook, fake backend, frame-flow + capacity tools, the animated workload source and its
     two synthetic panels,
  4. compiles the animated workload,
  5. regenerates PINS.sha256 / FROZEN.sha256 / stage2-manifest.json and prints the pins.

Every replacement is a source file in this repository, so a verifier can re-run this script and compare bytes.
No kernel, userspace driver, gate, screenshot or live process is touched.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC_TOOLS = ROOT / "tools" / "stage2_frameflow"
DEFAULT_SRC = ROOT / "build" / "e856-auto-capture-stage2" / "package"
DEFAULT_OUT = ROOT / "build" / "e856-stage2-frameflow" / "package"

# Relative paths whose bytes the runbook pins.  Everything a verifier can execute or read as contract goes here.
PIN_ROOTS = ("tools/", "runbook/", "harness/", "capture/lib/", "capture/bin/", "userspace/candidate/",
             "signing/", "validation/", "stage2/", "assets/")
PIN_FILES = {"trial-stage.sh", "trial_stage.py"}
OVERLAY = [
    ("runbook/trial_plan.sh", SRC_TOOLS / "trial_plan.sh", 0o755),
    ("harness/fake_backend.py", SRC_TOOLS / "fake_backend.py", 0o755),
    ("tools/phx_frameflow.py", SRC_TOOLS / "phx_frameflow.py", 0o755),
    ("tools/phx_capacity_diag.py", SRC_TOOLS / "phx_capacity_diag.py", 0o755),
    ("tools/ws_anim_scaled.m", SRC_TOOLS / "ws_anim_scaled.m", 0o644),
    ("stage2/make_anim_fixture.py", SRC_TOOLS / "assets" / "make_anim_fixture.py", 0o755),
    ("stage2/run_stage2_frameflow_offline.sh", SRC_TOOLS / "run_stage2_frameflow_offline.sh", 0o755),
    ("stage2/measure_evidence_budget.cpp", SRC_TOOLS / "measure_evidence_budget.cpp", 0o644),
    ("stage2/home_snapshot_offline.py", SRC_TOOLS / "home_snapshot_offline.py", 0o755),
    ("REPORT.md", ROOT / "docs" / "STAGE2-FRAMEFLOW-REPORT.md", 0o644),
]


def sha(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, text=True, **kw)


def verify_frozen(pkg: Path) -> None:
    frozen = pkg / "FROZEN.sha256"
    if not frozen.is_file():
        sys.exit("REFUSED: source package has no FROZEN.sha256: %s" % pkg)
    r = subprocess.run(["shasum", "-a", "256", "-c", "FROZEN.sha256"], cwd=pkg,
                       text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        print(r.stdout, file=sys.stderr)
        sys.exit("REFUSED: source package does not match its FROZEN.sha256: %s" % pkg)
    print("SOURCE_FROZEN_OK %d files" % (r.stdout.count(": OK") or r.stdout.count("OK")))


# The frozen e856 stager writes only NVMTL_PHX_SURFSHARE into nvrm610.conf.  The NVMTL constructor clears every
# inherited NVMTL_* variable and then loads this file, so the sampling interval has to be written here as well;
# launchd/console environment values never reach the running WindowServer.  Patch the copied stager (the frozen
# original is untouched) so stage writes both knobs in the same inode-preserving write and recover restores the
# original bytes.  Each replacement must occur exactly once.
STAGER_PATCHES = [
    (
        'KNOB = "NVMTL_PHX_SURFSHARE"\n',
        'KNOB = "NVMTL_PHX_SURFSHARE"\n'
        '# Stage-2 trial knob: the NVMTL constructor clears inherited NVMTL_* and loads NVMTL_* from this file, so\n'
        '# the sampling interval must be written here to reach WindowServer.  Both lines are stripped/recovered as\n'
        '# one set, keeping the inode and both hard links.\n'
        'SAMPLE_KNOB = "NVMTL_PHX_SS_SAMPLE_MS"\n'
        'SAMPLE_LINE = SAMPLE_KNOB + "=1000\\n"\n',
    ),
    (
        '    kept = [line for line in lines if not line.startswith(KNOB + "=")]\n',
        '    kept = [line for line in lines\n'
        '            if not line.startswith(KNOB + "=") and not line.startswith(SAMPLE_KNOB + "=")]\n',
    ),
    (
        'def knob_on(data):\n'
        '    stripped, had = striped_knob(data)\n'
        '    if had and stripped == data:\n'
        '        return data\n'
        '    return stripped + (KNOB + "=1\\n").encode()\n',
        'def knob_on(data):\n'
        '    stripped, _had = striped_knob(data)\n'
        '    return stripped + (KNOB + "=1\\n").encode() + SAMPLE_LINE.encode()\n',
    ),
]


def patch_stager(pkg: Path) -> None:
    path = pkg / "tools" / "surface_trial_stage.py"
    text = path.read_text()
    for old, new in STAGER_PATCHES:
        n = text.count(old)
        if n != 1:
            sys.exit("REFUSED: stager patch target occurs %d times (want 1): %r" % (n, old[:60]))
        text = text.replace(old, new)
    path.write_text(text)
    compile(text, str(path), "exec")     # syntax-check the patched stager in memory
    print("STAGER_PATCH_OK %s (SURFSHARE + SAMPLE_MS in one inode-preserving conf write; recover restores orig)"
          % path.relative_to(pkg))


HOME_TOOL_PATCHES = [
    (
        '    base = counter_snapshot()\n',
        '    base = counter_snapshot()\n'
        '    # Evidence starts AFTER every baseline counter read: frames drawn while those serial reads run are not\n'
        '    # counted against this window.  (The coherent start proof precedes the reads.)\n'
        '    base_mono = time.monotonic_ns()\n'
        '    base_wall = time.time()\n',
    ),
    (
        '    now = counter_snapshot()\n',
        '    now_mono = time.monotonic_ns()\n'
        '    now_wall = time.time()\n'
        '    now = counter_snapshot()\n',
    ),
    (
        '    print("window %.1fs request=%d generation=%d gate=0->0" %\n'
        '          (seconds, start["request"], start["generation"]))\n',
        '    print("window %.1fs request=%d generation=%d gate=0->0" %\n'
        '          (seconds, start["request"], start["generation"]))\n'
        '    # The actual counted interval, with both clocks.  The start is taken after ALL baseline counter reads\n'
        '    # and the end immediately before the first final counter read, so the same ~2 s interval is bracketed\n'
        '    # by every counter while the coherent request+generation proofs bracket all reads.  The runbook uses\n'
        '    # exactly these bounds for the HOME frame/WS window (no extra unbounded delay after the count).\n'
        '    print("window_bounds mono_start_ns=%d mono_end_ns=%d wall_start=%.6f wall_end=%.6f" %\n'
        '          (base_mono, now_mono, base_wall, now_wall))\n',
    ),
]


def patch_home_tool(pkg: Path) -> None:
    path = pkg / "tools" / "phx_home_snapshot.py"
    text = path.read_text()
    for old, new in HOME_TOOL_PATCHES:
        n = text.count(old)
        if n != 1:
            sys.exit("REFUSED: HOME-tool patch target occurs %d times (want 1): %r" % (n, old[:60]))
        text = text.replace(old, new)
    path.write_text(text)
    compile(text, str(path), "exec")
    print("HOME_TOOL_PATCH_OK %s (prints the counted interval's wall+monotonic bounds; request/generation "
          "proofs already bracket it)" % path.relative_to(pkg))


def compile_workload(pkg: Path) -> None:
    src = pkg / "tools" / "ws_anim_scaled.m"
    out = pkg / "tools" / "ws_anim_scaled"
    run(["clang", "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
         "-framework", "Cocoa", str(src), "-o", str(out)])
    out.chmod(0o755)
    uuids = subprocess.run(["dwarfdump", "--uuid", str(out)], text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
    print("WORKLOAD_OK %s sha256=%s %s" % (out.name, sha(out),
          [l for l in uuids.splitlines() if l.startswith("UUID:")][0] if "UUID:" in uuids else ""))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=str(DEFAULT_SRC))
    ap.add_argument("--out", default=str(DEFAULT_OUT))
    ap.add_argument("--keep-existing", action="store_true")
    a = ap.parse_args()
    src, out = Path(a.src), Path(a.out)
    verify_frozen(src)
    if out.exists():
        if not a.keep_existing:
            shutil.rmtree(out)
        else:
            sys.exit("REFUSED: --keep-existing and the output exists: %s" % out)
    print("COPY %s -> %s" % (src, out))
    shutil.copytree(src, out, symlinks=True)
    patch_stager(out)
    patch_home_tool(out)
    for rel, source, mode in OVERLAY:
        dst = out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, dst)
        dst.chmod(mode)
        print("OVERLAY %s <- %s" % (rel, source.relative_to(ROOT)))
    # Keep the predecessor's negative fixtures (they are not part of the frozen package tree) and add ours.
    e856_assets = src.parent / "assets"
    if e856_assets.is_dir():
        (out / "assets").mkdir(parents=True, exist_ok=True)
        for p in sorted(e856_assets.glob("*.png")):
            shutil.copyfile(p, out / "assets" / p.name)
            print("ASSET %s <- %s" % (p.name, p.relative_to(ROOT)))
    # Deterministic panels: regenerate from the shipped generator so the bytes are reproducible, not cropped
    # from any screenshot.
    gen = out / "stage2" / "make_anim_fixture.py"
    run([sys.executable, "-I", str(gen)], cwd=out / "stage2")
    (out / "assets").mkdir(parents=True, exist_ok=True)
    for name in ("anim-p1.png", "anim-p2.png"):
        shutil.move(str(out / "stage2" / name), str(out / "assets" / name))
    compile_workload(out)

    # PINS: every shipped executable/contract file by relative path.
    files = []
    for p in sorted(out.rglob("*")):
        if not p.is_file() or p.is_symlink():
            continue
        rel = p.relative_to(out).as_posix()
        if rel in {"PINS.sha256", "FROZEN.sha256", "manifest.json", "stage2-manifest.json"}:
            continue
        if rel in PIN_FILES or any(rel.startswith(r) for r in PIN_ROOTS):
            files.append(rel)
    pins = "".join("%s  %s\n" % (sha(out / rel), rel) for rel in files)
    (out / "PINS.sha256").write_text(pins)
    print("PINS_WRITTEN %d files" % len(files))

    # FROZEN: every regular file except FROZEN itself (manifest included, as the e856 predecessor does).
    frozen = {}
    for p in sorted(out.rglob("*")):
        if p.is_file() and not p.is_symlink() and p.name != "FROZEN.sha256":
            frozen[p.relative_to(out).as_posix()] = sha(p)
    (out / "FROZEN.sha256").write_text("".join("%s  %s\n" % (h, rel) for rel, h in sorted(frozen.items())))
    print("FROZEN_WRITTEN %d files" % len(frozen))

    manifest = {
        "name": "e856-stage2-frameflow",
        "base": "build/e856-auto-capture-stage2/package (FROZEN.sha256 verified before copy)",
        "date": "2026-12-07",
        "purpose": "independent offline stage-2 package: one continuous animated workload + one continuous log "
                   "through A2 -> B -> HOME, per-window real-frame verdicts, bound WS verdicts, and refusal "
                   "attribution that never reads reserved[3]=0 as live=0",
        "new_tools": {
            "tools/ws_anim_scaled": {"source": "tools/ws_anim_scaled.m",
                                     "note": "fixed e754 panel + out-of-ROI moving marker + per-draw monotonic receipt"},
            "tools/phx_frameflow.py": {"version": "phx_frameflow/2",
                                       "note": "proven only with frames in both window halves from one pid, strictly "
                                               "increasing frame numbers, changing marker x, required counters on "
                                               "both sides, a copy-free stable window, and a WS wrapper bound to "
                                               "this window AND this WindowServer pid"},
            "tools/phx_capacity_diag.py": {"version": "phx_capacity_diag/1",
                                          "note": "liveness known only with reason=1 + cap>0 + numeric used/live + "
                                                  "livecap=1 (PHXN_HELLO_F_LIVEDIAG); live=0 without the grant is "
                                                  "unknown"},
        },
        "hello_capability": "PHXN_HELLO_F_LIVEDIAG (1<<10) is requested with SURFSHARE and retried with legacy "
                            "flags on kIOReturnBadArgument, so an old kernel keeps selector 23 and reports "
                            "livecap unknown",
        "patched_frozen_tools": {
            "tools/surface_trial_stage.py": "stage-2 overlay only: knob_on() writes NVMTL_PHX_SURFSHARE=1 and "
                                            "NVMTL_PHX_SS_SAMPLE_MS=1000 in the same inode-preserving conf write; "
                                            "striped_knob() removes both, so recover restores the original bytes",
            "tools/phx_home_snapshot.py": "prints the counted copy window's wall+monotonic bounds (start after all "
                                          "baseline counter reads, end before the first final read); the coherent "
                                          "request+generation proofs still bracket every read",
        },
        "home_window": "the HOME frame/WS window is the tool's actual counted interval, with no post-window nap; "
                       "the runbook refuses a non-~2 s interval or a post-window snapshot later than 1.8 s, and "
                       "rejects a request change inside the bracket or frames only outside it",
        "evidence_budget": {
            "legacy": "32 lines per (surface, connection, epoch); one bounded op=evidence-budget state=exhausted "
                      "marker on first exhaustion; the runbook classifies it as WS_BUDGET UNKNOWN, never a hardware "
                      "failure and never a pass",
            "sampled": "NVMTL_PHX_SS_SAMPLE_MS (default 0=off, STRICT requires >=500): one COMPLETE "
                       "ARM/READY/COMPOSITE group per (surface, connection, epoch) per interval, bounded per ROLLING "
                       "ONE-HOUR window by what the interval can spend (1 s -> 10,803 lines), group admitted only "
                       "when all three lines fit; a duplicate line for a complete generation is dropped, and the "
                       "one marker appears only if the real window budget is exceeded",
            "config_path": "the trial value is written by the patched stager into "
                            "/Library/GPUBundles/nvmtl/nvrm610.conf in the SAME inode-preserving write as "
                            "NVMTL_PHX_SURFSHARE=1 (backed up and byte-restored by recover).  The NVMTL constructor "
                            "clears inherited NVMTL_* and loads NVMTL_* from this file, so a launchd/console variable "
                            "is NOT proof; the runbook reads this conf and additionally requires complete sampled "
                            "groups (pid + ~1 s period) from the real plugin in the continuous log",
            "measured": "offline 30 fps timing shape: legacy 32-line gives 0 complete groups in A2/B/HOME for 1 or 3 "
                        "rotating surfaces; sampled 1 s gives 4/4/4 (1 surface) and 10/11/12 (3 surfaces), 243 total "
                        "lines, no marker; a simulated 200 s run at 1 s records 600 complete lines with no marker "
                        "(the old 256-line lifetime cap would have stopped at ~85 s)",
        },
        "panels": {"anim-p1.png": sha(out / "assets" / "anim-p1.png"),
                   "anim-p2.png": sha(out / "assets" / "anim-p2.png")},
        "offline_entry": "stage2/run_stage2_frameflow_offline.sh",
    }
    (out / "stage2-manifest.json").write_text(json.dumps(manifest, indent=1, sort_keys=True) + "\n")
    # The manifest is part of the freeze; refresh FROZEN so verify covers it.
    frozen["stage2-manifest.json"] = sha(out / "stage2-manifest.json")
    (out / "FROZEN.sha256").write_text("".join("%s  %s\n" % (h, rel) for rel, h in sorted(frozen.items())))

    r = subprocess.run(["shasum", "-a", "256", "-c", "FROZEN.sha256"], cwd=out,
                       text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        print(r.stdout, file=sys.stderr)
        sys.exit("REFUSED: the built package does not verify against its own FROZEN.sha256")
    print("OUT_FROZEN_OK %s" % out)
    print("PINS_SHA256 %s" % sha(out / "PINS.sha256"))
    print("FROZEN_SHA256 %s" % sha(out / "FROZEN.sha256"))


if __name__ == "__main__":
    main()
