#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 408 AIR front-end ownership / partial-allocation regression runner.

Builds the ownership probe (release + debug Mesa), an instrumented OOM probe
with the frontend compiled through test-only allocation wrappers, and ASAN/
UBSan ownership probes. Runs success, early/late rejection, alternating calls,
partial allocation failure sweeps and post-return validate/lower/ACO checks.
Offline CPU-only; no corpus data, GPU or device access.
"""
from __future__ import annotations

import hashlib
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
import test_item405_nir_probe as t

WORK = ROOT / "build" / "item408_nir"
BIN = WORK / "bin"
LOG = WORK / "logs"
FIX = ROOT / "tests" / "fixtures" / "item408"
FRONTEND = ROOT / "tools" / "stage3_air_nir_poc"

OWNERSHIP_SRC = ROOT / "tests" / "item408_air_nir_ownership_probe.c"
OOM_SRC = ROOT / "tests" / "item408_oom_probe.c"
WRAP_SRC = ROOT / "tests" / "item408_alloc_wrap.c"

def run(cmd, log_path, env=None, timeout=1200):
    r = subprocess.run([str(c) for c in cmd], cwd=str(ROOT), env=env,
                       text=True, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=timeout)
    pathlib.Path(log_path).write_text(
        " ".join(str(c) for c in cmd) + "\n" + r.stdout, encoding="utf-8")
    return r.returncode, r.stdout

def build_probe(src, variant, mesa_dir, b, out, extra_flags=()):
    t.PROBE_SRC = pathlib.Path(src)
    cmd = t.mesa_build_args(mesa_dir, b, variant)
    if extra_flags:
        cmd[1:1] = list(extra_flags)
    oi = cmd.index("-o")
    cmd[oi + 1:oi + 1] = [str(out)]
    return run(cmd, LOG / f"build_{out.name}.log")

def build_oom_probe(variant, mesa_dir, b, out, extra_flags=()):
    t.PROBE_SRC = OOM_SRC
    base = t.mesa_build_args(mesa_dir, b, variant)
    i_probe = base.index(str(OOM_SRC))
    prefix = base[:i_probe]
    if extra_flags:
        prefix = [prefix[0], *extra_flags, *prefix[1:]]
    oi = base.index("-o")
    libs = base[oi + 1:]
    obj = WORK / f"frontend_oom_{variant}.o"
    cmd_obj = [*prefix, "-Dmalloc=item408_malloc", "-Dcalloc=item408_calloc",
               "-Drealloc=item408_realloc", "-Dstrdup=item408_strdup",
               "-c", str(FRONTEND / "air_nir_frontend.c"), "-o", str(obj)]
    rc, _ = run(cmd_obj, LOG / f"build_oom_frontend_{variant}.log")
    if rc != 0:
        return rc, ""
    cmd_link = [*prefix, str(OOM_SRC), str(WRAP_SRC),
                str(FRONTEND / "air_nir_compiler.c"), str(obj),
                "-o", str(out), *libs]
    return run(cmd_link, LOG / f"build_{out.name}.log")

def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()

def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    for d in (BIN, LOG):
        d.mkdir(parents=True, exist_ok=True)
    mesa_dir = pathlib.Path(os.environ.get("MESA_DIR") or os.path.expanduser(
        "~/gpu/stage3-phase0/mesa-min"))
    variants = {"release": mesa_dir / "build", "debug": mesa_dir / "build-dbg"}
    failures: list[str] = []
    checks = 0
    def check(cond: bool, msg: str) -> None:
        nonlocal checks
        checks += 1
        if not cond:
            failures.append(msg)

    # 0) Production source pins must remain untouched; only frontend changed.
    for rel, want in t.PRODUCTION_PINS.items():
        got = sha256_file(ROOT / rel)
        check(got == want, f"production source changed: {rel} {got} != {want}")

    # 1) Build probes.
    bins = {}
    for v, b in variants.items():
        out = BIN / f"item408_ownership_{v}"
        rc, _ = build_probe(OWNERSHIP_SRC, v, mesa_dir, b, out)
        check(rc == 0 and out.is_file(), f"ownership probe build failed: {v}")
        bins[v] = out
        out = BIN / f"item408_oom_{v}"
        rc, _ = build_oom_probe(v, mesa_dir, b, out)
        check(rc == 0 and out.is_file(), f"oom probe build failed: {v}")
        bins["oom_" + v] = out
        asan = BIN / f"item408_ownership_asan_{v}"
        rc, _ = build_probe(OWNERSHIP_SRC, v, mesa_dir, b, asan,
                            ("-fsanitize=address,undefined", "-fno-sanitize-recover=all"))
        check(rc == 0 and asan.is_file(), f"asan ownership probe build failed: {v}")
        bins["asan_" + v] = asan
        asan_oom = BIN / f"item408_oom_asan_{v}"
        rc, _ = build_oom_probe(v, mesa_dir, b, asan_oom,
                                ("-fsanitize=address,undefined", "-fno-sanitize-recover=all"))
        check(rc == 0 and asan_oom.is_file(), f"asan oom probe build failed: {v}")
        bins["asan_oom_" + v] = asan_oom
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print("test_item408_air_nir_ownership.py: FAIL (build)", file=sys.stderr)
        return 1

    # 2) Success (baseline and mixed) with post-return validate/lower/ACO.
    baseline = FIX / "baseline.ll"
    mixed = FIX / "mixed.ll"
    for v in ("release", "debug"):
        for repeat in (1, 2):
            rc, out = run([bins[v], "full", baseline, str(repeat)], LOG / f"full_baseline_{v}_{repeat}.log")
            check(rc == 0 and "OWNERSHIP_RESULT OK" in out, f"baseline full {v}/{repeat} failed")
            calls = re.findall(r"CALL \d+ rc=0 options_nonnull=1 isa_bytes=(\d+) last=([0-9a-f]+) fnv=([0-9a-f]{16})", out)
            check(len(calls) == repeat, f"baseline full {v}/{repeat} call count {len(calls)}")
            for isa_bytes, last, fnv in calls:
                check(isa_bytes == "120" and last == "bfb00000" and fnv == "baf49f224451e412",
                      f"baseline {v}: PS ISA/FNV drift bytes={isa_bytes} last={last} fnv={fnv}")
        for repeat in (1, 2):
            rc, out = run([bins[v], "full", mixed, str(repeat)], LOG / f"full_mixed_{v}_{repeat}.log")
            check(rc == 0 and "OWNERSHIP_RESULT OK" in out, f"mixed full {v}/{repeat} failed")
            calls = re.findall(r"CALL \d+ rc=0 options_nonnull=1 isa_bytes=(\d+) last=([0-9a-f]+) fnv=([0-9a-f]{16})", out)
            check(len(calls) == repeat, f"mixed full {v}/{repeat} call count {len(calls)}")
            if calls:
                check(calls[0] == calls[-1], f"mixed {v}/{repeat}: repeated call drift")
    # mixed release/debug evidence equality
    ro = "\n".join(ln for ln in (LOG / "full_mixed_release_1.log").read_text().splitlines() if ln.startswith("CALL "))
    do = "\n".join(ln for ln in (LOG / "full_mixed_debug_1.log").read_text().splitlines() if ln.startswith("CALL "))
    check(ro == do, "mixed release/debug call evidence mismatch")

    # 3) Early/late/inline rejection paths.
    rejects = [("early.ll", -4), ("reject_build.ll", -2),
               ("reject_late.ll", -2), ("reject_inline.ll", -3)]
    for name, want_rc in rejects:
        for v in ("release", "debug"):
            for repeat in (1, 2):
                rc, out = run([bins[v], "reject", FIX / name, str(repeat)],
                              LOG / f"reject_{name[:-3]}_{v}_{repeat}.log")
                check(rc == 0 and "OWNERSHIP_RESULT OK" in out,
                      f"reject {name} {v}/{repeat} rc={rc}")
                rcs = re.findall(r"REJECT \d+ rc=(-?\d+) sh=null err=", out)
                check(len(rcs) == repeat and all(int(x) == want_rc for x in rcs),
                      f"reject {name} {v}/{repeat}: rcs={rcs} want={want_rc}")

    # 4) Repeated alternation success/rejection in one process, no drift.
    for v in ("release", "debug"):
        rc, out = run([bins[v], "alternate", mixed, FIX / "reject_late.ll", "3"],
                      LOG / f"alternate_{v}.log")
        check(rc == 0 and "OWNERSHIP_RESULT OK" in out and "ALTERNATE_DRIFT" not in out,
              f"alternate {v} failed: {out[-400:]}")
        check(out.count("CALL ") == 3 and out.count("REJECT ") == 3,
              f"alternate {v} counts wrong")

    # 5) Partial allocation failure sweeps (frontend allocation sites).
    for v in ("release", "debug"):
        for name in ("baseline.ll", "mixed.ll"):
            rc, out = run([bins["oom_" + v], FIX / name],
                          LOG / f"oom_{v}_{name[:-3]}.log", timeout=1800)
            check(rc == 0 and "OOM_RESULT OK" in out and "OOM_INVALID" not in out,
                  f"oom {v}/{name} failed rc={rc}: {out[-600:]}")
            check("fail_at=0" in out and "OOM_BASELINE" in out,
                  f"oom {v}/{name} missing baseline")

    # 6) ASAN/UBSan success, rejection, alternation and OOM sweep.
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    env["UBSAN_OPTIONS"] = "halt_on_error=1"
    for v in ("release", "debug"):
        for name, mode, extra in (
            ("baseline.ll", "full", ["1"]),
            ("baseline.ll", "full", ["2"]),
            ("mixed.ll", "full", ["2"]),
            ("early.ll", "reject", ["2"]),
            ("reject_late.ll", "reject", ["2"]),
            ("reject_inline.ll", "reject", ["2"]),
        ):
            rid = f"{name[:-3]}_{mode}_{'_'.join(extra)}"
            rc, out = run([bins["asan_" + v], mode, FIX / name, *extra],
                          LOG / f"asan_{rid}_{v}.log", env=env)
            check(rc == 0 and "OWNERSHIP_RESULT OK" in out and "Sanitizer" not in out,
                  f"asan {rid} {v} failed rc={rc}: {out[-500:]}")
        rc, out = run([bins["asan_" + v], "alternate", mixed, FIX / "reject_late.ll", "2"],
                      LOG / f"asan_alternate_{v}.log", env=env)
        check(rc == 0 and "OWNERSHIP_RESULT OK" in out and "Sanitizer" not in out,
              f"asan alternate {v} failed rc={rc}: {out[-500:]}")
        asan_env = dict(env)
        asan_env["ASAN_OPTIONS"] = "detect_leaks=0:quarantine_size_mb=16"
        for name in ("baseline.ll", "mixed.ll"):
            rc, out = run([bins["asan_oom_" + v], FIX / name],
                          LOG / f"asan_oom_{name[:-3]}_{v}.log", env=asan_env, timeout=1800)
            check(rc == 0 and "OOM_RESULT OK" in out and "Sanitizer" not in out,
                  f"asan oom {v}/{name} failed rc={rc}: {out[-500:]}")

    if failures:
        for msg in failures[:80]:
            print("FAIL:", msg, file=sys.stderr)
        print(f"test_item408_air_nir_ownership.py: {len(failures)} FAIL", file=sys.stderr)
        return 1
    print(f"test_item408_air_nir_ownership.py: OK ({checks} checks; release+debug Mesa; "
          "success baseline 120B/baf49f224451e412 and mixed inline/struct/global fixtures; "
          "early/late/inline rejections; repeated alternation; OOM allocation-failure sweeps; "
          "post-return validate/lower/ACO; ASAN/UBSan clean; CPU-only offline)")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
