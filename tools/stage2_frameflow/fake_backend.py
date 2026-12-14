#!/usr/bin/env python3
"""Fake read/write backend for the Phx trial runbook rehearsal.

This exists ONLY for the offline rehearsal: it is reached through a temporary PATH shim and keeps every
gate, counter, process and log in $PHX_FAKE_ROOT.  It never calls sudo, never talks to IOKit, never writes
the real sysctl tree, never touches a real ESP/AuxKC/NVRAM and never launches a real workload.

Dispatch is by argv[0] (busybox style); harness/fakebin.py creates the symlinks.
"""
import ctypes
import hashlib
import json
import os
import re
import shutil
import signal
import struct
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(os.environ["PHX_FAKE_ROOT"])
STATE = ROOT / "state.json"
SCENARIO = ROOT / "scenario.json"
WS_PID = int(os.environ.get("PHX_FAKE_WS_PID", "6931"))
WS_LSTART = "Thu Dec  4 10:00:00 2026"
BOOT_SEC = 1764000000  # long before "now"; any real adopt timestamp is inside this boot
PROBE_PID = 555
WS_CONN, WS_REG, WS_EPOCH = 3, 7, 1

GATES = {"debug.phx_surfshare": 0, "debug.nvaccel_iop_flip": 0, "debug.phxfb_zerocopy": 0}


def load_state():
    if STATE.is_file():
        return json.loads(STATE.read_text())
    return {"gates": dict(GATES), "counters": {}, "mode": "baseline", "request": 0}


def save_state(s):
    STATE.write_text(json.dumps(s, sort_keys=True))


def scenario():
    if SCENARIO.is_file():
        return json.loads(SCENARIO.read_text())
    return {}


SHORT = {
    "nvaccel_iop_copy_h0": "copy",
    "nvaccel_iop_copy_h0_us_sum": "copy_us",
    "phxfb_zc_presented": "presented",
    "phxfb_zc_lease_acquired": "lease",
    "phxfb_zc_flips": "zcflips",
    "nvaccel_iop_flips": "iopflips",
    "nvaccel_iop_ok_h0": "okh0",
    "nvaccel_iop_src_surf": "srcsurf",
}


def add_copy(s, how_many):
    """One real CPU copy event: copy_h0 +1 and copy_us +10 (a copy and its time move together)."""
    c = s["counters"]
    c["nvaccel_iop_copy_h0"] = c.get("nvaccel_iop_copy_h0", 0) + how_many
    c["nvaccel_iop_copy_h0_us_sum"] = c.get("nvaccel_iop_copy_h0_us_sum", 0) + 10 * how_many


def counter(s, name):
    key = name[len("debug."):] if name.startswith("debug.") else name
    c = s["counters"]
    c.setdefault(key, 0)
    mode = s["mode"]
    sc = scenario()
    short = SHORT.get(key)
    if key == "phxfb_vbl_n":
        # The display keeps scanning in every mode, including a no-progress negative.  VBL is a sanity gate for
        # frameflow, never frame evidence, so it must move independently of the transaction counters.
        c[key] += 1
        save_state(s)
        return c[key]
    if sc.get("flat_all") or (mode == "shared" and sc.get("flat_shared")):
        # A no-progress negative: frames are drawn but no completion counter moves.  The read must come back
        # numeric (an absent key is a different, also-refused failure), just frozen.
        return c[key]
    if mode == "baseline" and short in ("copy", "copy_us"):
        if sc.get("baseline_copy", 1) and short == "copy":
            add_copy(s, 100)
    elif mode == "home" and short in ("copy", "copy_us"):
        if short == "copy":
            add_copy(s, 100)
    elif mode == "shared":
        sm = sc.get("shared_mode", "shared")
        if short == "copy":
            # Between the gate openings the kernel may still copy the first frames.  The budget is the
            # honest "copy+N" transition; once it is spent, a stable window must see ZERO copies.
            budget = int(s.get("shared_copy_budget", 0))
            if sc.get("stable_copy"):
                budget = 1
            if budget > 0:
                add_copy(s, 1)
                if not sc.get("stable_copy"):
                    s["shared_copy_budget"] = budget - 1
        elif sm == "shared" and short in ("presented", "lease", "zcflips", "iopflips", "okh0", "srcsurf"):
            c[key] += 1
        elif sm == "descriptor" and short in ("zcflips", "iopflips"):
            c[key] += 1
    save_state(s)
    return c[key]


def snapshot_bytes(s):
    req = int(s.get("request", 0))
    header = struct.pack("<qqIIII", req, 4, 2, 1, 0, 0)
    home = struct.pack("<qIIIIIIIII", 2, 0, 6, (1 << 2) | (1 << 12), 0, 3, 1, 1, 1, 0)
    return header + home + b"\x00\x00\x00\x00"


def cmd_sysctl(argv):
    s = load_state()
    if argv and argv[0] == "-w":
        with open(ROOT / "writes.log", "a") as w:
            w.write(" ".join(argv) + "\n")
        for spec in argv[1:]:
            if "=" not in spec:
                continue
            name, value = spec.split("=", 1)
            if name == "debug.phx_surfshare" and int(value) == 0:
                # Fault injection: the close write "succeeds" but the gate does not move.  A runbook that
                # clears its OPENED record before reading back cannot report or retry this.
                left = int(s.get("close_fail_left", 0))
                if left > 0:
                    s["close_fail_left"] = left - 1
                    s["close_failures"] = int(s.get("close_failures", 0)) + 1
                    save_state(s)
                    continue
            s["gates"][name] = int(value)
            if name == "debug.phxfb_zerocopy":
                if int(value) == 0:
                    s["mode"] = "home"
                    s["request"] = int(s.get("request", 0)) + 1
                elif s["gates"].get("debug.nvaccel_iop_flip", 0) == 1 and s["mode"] != "shared":
                    s["mode"] = "shared"
                    s["shared_copy_budget"] = int(scenario().get("transition_copies", 0))
            elif name == "debug.nvaccel_iop_flip" and int(value) == 1:
                if s["gates"].get("debug.phxfb_zerocopy", 0) == 1 and s["mode"] != "shared":
                    s["mode"] = "shared"
                    s["shared_copy_budget"] = int(scenario().get("transition_copies", 0))
            elif name == "debug.phx_surfshare":
                if int(value) == 1 and s["mode"] == "baseline":
                    s["mode"] = "baseline"
        save_state(s)
        return 0
    if argv and argv[0] == "-b":
        name = argv[1]
        if name == "debug.phxfb_zc_home_snapshot":
            sc = scenario()
            at = int(sc.get("home_request_change_at", 0))
            if at:
                # Cross-counterexample for the HOME bracket: a newer request lands between the copy window's
                # start and end coherent snapshots.  The real tool compares them and must fail the window.
                path = ROOT / "home-snapshot-reads"
                try:
                    n = int(path.read_text().strip() or "0")
                except (OSError, ValueError):
                    n = 0
                n += 1
                path.write_text("%d\n" % n)
                done = ROOT / "home-snapshot-changed"
                if n >= at and not done.exists():
                    done.write_text("1\n")
                    s["request"] = int(s.get("request", 0)) + 1
                    save_state(s)
            sys.stdout.buffer.write(snapshot_bytes(s))
            return 0
        print("", end="")
        return 0
    if argv and argv[0] == "-n":
        name = argv[1]
        if name == "kern.bootsessionuuid":
            print("FAKE-BOOT-0000-0000-0000-000000000000")
            return 0
        if name == "kern.boottime":
            print("{ sec = %d, usec = 0 } Thu Nov 20 00:00:00 2025" % BOOT_SEC)
            return 0
        if name in s["gates"]:
            print(s["gates"][name])
            return 0
        if name == "debug.phxfb_zc_home_request":
            print(int(s.get("request", 0)))
            return 0
        if name == "debug.phxfb_vbl_n":
            print(counter(s, name) + 10)
            return 0
        print(counter(s, name))
        return 0
    # sysctl name... (plain)
    for name in argv:
        if name in s["gates"]:
            print("%s: %d" % (name, s["gates"][name]))
    return 0


def cmd_kextstat(argv):
    print("Index Refs Address            Size               Wired              Name (Version) UUID <Linked Against>")
    print("    1    1 0xffffff8000000000 0x10000 0x10000 com.luuumi.PhxAccel (0.1) "
          "9E22053C-721A-314B-AC99-6D0A7EBBC404 <0 0 0>")
    print("    2    1 0xffffff8000010000 0x20000 0x20000 org.drip.PhxBringup (1.0.0) "
          "09AAD236-F75D-30FA-815C-2580EC3C879B <1 0 0>")
    return 0


def cmd_pgrep(argv):
    print(WS_PID)
    return 0


def cmd_ps(argv):
    if "-o" in argv and any(a.startswith("comm=") for a in argv):
        print("WindowServer")
        return 0
    if "-o" in argv and any(a.startswith("lstart=") for a in argv):
        print(WS_LSTART)
        return 0
    print("  PID STARTED          ELAPSED")
    print("%5d %s 2-00:00:00" % (WS_PID, WS_LSTART))
    return 0


def inode_of(path):
    try:
        return os.stat(path).st_ino
    except OSError:
        return 0


def cmd_stat(argv):
    # stat -f FORMAT PATH
    fmt = argv[argv.index("-f") + 1] if "-f" in argv else ""
    paths = [a for a in argv[1:] if not a.startswith("-") and a != fmt]
    path = paths[-1] if paths else ""
    try:
        st = os.stat(path)
    except OSError:
        print(0)
        return 0
    if fmt == "%u":
        print(st.st_uid)
    elif fmt == "%g":
        print(st.st_gid)
    elif fmt == "%Su":
        print("tester")
    elif fmt == "%i":
        print(st.st_ino)
    elif fmt == "%Lp":
        print(oct(st.st_mode & 0o777)[2:])
    elif fmt == "%Sp":
        import stat as statmod
        print(statmod.filemode(st.st_mode))
    elif fmt == "%z":
        print(st.st_size)
    else:
        print("0")
    return 0


def devstr(path):
    try:
        st = os.stat(path)
    except OSError:
        return "0,0"
    return "%d,%d" % (os.major(st.st_dev), os.minor(st.st_dev))


def size_of(path):
    try:
        return os.stat(path).st_size
    except OSError:
        return 0


def cmd_lsof(argv):
    ws = WS_PID
    sysroot = Path(os.environ.get("SYSROOT", ""))
    pg = sysroot / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
    nv = pg / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
    mesa = pg / "nvmtl/libvulkan_radeon.dylib"
    translate = pg / "NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib"
    shader = (sysroot / "private/var/folders/zz/WindowServer/nvmtl-mesa/mesa_shader_cache/index")
    print("COMMAND     PID        USER   FD   TYPE             DEVICE SIZE/OFF                NODE NAME")
    # The two real executable/library mappings.  The companion dylib and the shader cache are also txt/REG
    # and must be ignored because their exact paths are not targets.
    for path in (nv, mesa, translate, shader):
        if path.is_file():
            print("WindowSer %d _windowserver  txt    REG  %8s %8d %19d %s"
                  % (ws, devstr(path), size_of(path), inode_of(path), path))
    # Another process mapping the same file must never satisfy the WindowServer check.
    print("phx_surface_acc %d tester  txt    REG  %8s %8d %19d %s"
          % (PROBE_PID, devstr(nv), size_of(nv), inode_of(nv), nv))
    return 0


def cmd_nvram(argv):
    return 1


def uuid_for(path):
    name = os.path.basename(path)
    if "PhxBringup" in path:
        return "09AAD236-F75D-30FA-815C-2580EC3C879B"
    if "PhxAccel" in path:
        return "9E22053C-721A-314B-AC99-6D0A7EBBC404"
    if name.startswith("libvulkan_radeon"):
        return "CA6BCA4B-CA86-3416-B696-9283FE158C6C"
    if "NVMTLDriver" in name:
        return "4AC3D4CF-53C2-3A36-9554-CC2F4C5F7A7E"
    return "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"


def cmd_dwarfdump(argv):
    path = argv[-1] if argv else ""
    print("UUID: %s (x86_64) %s" % (uuid_for(path), path))
    return 0


def cmd_ioreg(argv):
    print("+-o PhxAMDFB <class PhxAMDFB>")
    return 0


def ts(offset=0.0):
    t = time.time() + offset
    return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(t)) + (".%06d" % int((t % 1) * 1e6)) + "+0000"


def ev(line, offset=0.0):
    return "%s  %s" % (ts(offset), line)


def adopt_line(pid, conn=WS_CONN, reg=WS_REG, epoch=WS_EPOCH, capable=0, offset=-3 * 3600):
    return ev("phx surf-evidence: pid=%d op=adopt conn=%d reg=%d epoch=%d capable=%d" %
              (pid, conn, reg, epoch, capable), offset)


def chain_lines(pid, surface, seq, conn=WS_CONN, epoch=WS_EPOCH, include_export=True, include_ready=True,
                include_composite=True, offset=0.0):
    out = []
    if include_export:
        out.append(ev("phx surf-evidence: pid=%d op=export surface=%d plane=0 fmt=1 2560x1600 pitch=10240 "
                      "len=1024 bo=9 conn=%d epoch=%d" % (pid, surface, conn, epoch), offset))
    out.append(ev("phx surf-evidence: pid=%d op=arm surface=%d plane=0 seq=%d result=0 state=2 status=0 ack=%d "
                  "conn=%d epoch=%d" % (pid, surface, seq, seq, conn, epoch), offset + 0.1))
    if include_ready:
        out.append(ev("phx surf-evidence: pid=%d op=ready surface=%d plane=0 seq=%d result=0 state=2 status=0 "
                      "conn=%d epoch=%d" % (pid, surface, seq, conn, epoch), offset + 0.2))
    if include_composite:
        out.append(ev("phx surf-evidence: pid=%d op=composite surface=%d plane=0 seq=%d result=0 state=3 "
                      "status=0 conn=%d epoch=%d" % (pid, surface, seq, conn, epoch), offset + 0.3))
    return out


def reg_adopts(sc):
    """The 24 h registration lookback.  Old/prior-target adopts are real evidence lines with timestamps, so
    the runbook's boot/WS-lifetime filter has to exclude them."""
    if sc.get("stale_only"):
        return [adopt_line(WS_PID, conn=5, reg=2, epoch=1, offset=-7 * 86400)]
    if sc.get("stale_registration"):
        return [adopt_line(WS_PID, conn=5, reg=2, epoch=1, offset=-7 * 86400),
                adopt_line(WS_PID)]
    if sc.get("unrelated_adopt"):
        return [adopt_line(WS_PID, conn=5, reg=2, epoch=1, offset=-600),
                adopt_line(WS_PID, conn=WS_CONN, reg=WS_REG, epoch=WS_EPOCH, offset=-60)]
    return [adopt_line(WS_PID)]


def preamble_adopts(sc):
    if sc.get("stale_only"):
        return [adopt_line(WS_PID, conn=5, reg=2, epoch=1, offset=-7 * 86400)]
    if sc.get("stale_registration"):
        return [adopt_line(WS_PID, conn=5, reg=2, epoch=1, offset=-7 * 86400), adopt_line(WS_PID)]
    if sc.get("unrelated_adopt"):
        return [adopt_line(WS_PID, conn=WS_CONN, reg=WS_REG, epoch=WS_EPOCH, offset=-60)]
    return [adopt_line(WS_PID)]


def window_conn(sc):
    return 5 if sc.get("stale_registration") or sc.get("unrelated_adopt") else WS_CONN


def window_chains(sc):
    conn = window_conn(sc)
    return (chain_lines(WS_PID, 72, 31, conn=conn, offset=0.0) +
            chain_lines(WS_PID, 72, 33, conn=conn, offset=0.02))


def preamble_lines(sc):
    """Lines present when the stream starts: adopts and the transition-time publish.  In stage A this is the
    publish inside the whole capture; in stage B it is before the measured window and must not count."""
    lines = list(preamble_adopts(sc))
    if sc.get("probe_noise"):
        lines += chain_lines(PROBE_PID, 88, 7, offset=-0.01)
    kind = sc.get("ws_log", "complete")
    if kind == "arm-only":
        lines.append(ev("phx surf-evidence: pid=%d op=arm surface=72 plane=0 seq=71 result=0 state=2 "
                        "status=0 ack=71 conn=%d epoch=2" % (WS_PID, WS_CONN), -0.005))
    elif kind == "incomplete":
        lines += chain_lines(WS_PID, 72, 71, include_composite=False, offset=-0.005)
    elif kind == "refused":
        lines.append(ev("phx surf-evidence: pid=%d op=export-refused surface=72 plane=0 result=-1 status=6 "
                        "reason=1 used=1 cap=1 conn=%d epoch=2" % (WS_PID, WS_CONN), -0.005))
        lines += chain_lines(WS_PID, 72, 71, include_export=False, offset=-0.004)
    elif kind == "noisy-complete":
        lines.append(ev("phx surf-evidence: pid=%d op=export-refused surface=90 plane=0 result=-1 status=6 "
                        "reason=1 used=1 cap=1 conn=%d epoch=2" % (WS_PID, WS_CONN), -0.006))
        lines.append(ev("phx surf-evidence: pid=%d op=arm surface=90 plane=0 seq=41 result=-2 state=5 "
                        "status=6 ack=0 conn=%d epoch=2" % (WS_PID, WS_CONN), -0.005))
        lines += chain_lines(WS_PID, 72, 31, offset=-0.004)
        lines += chain_lines(WS_PID, 72, 33, offset=-0.003)
    else:
        # The transition/immediate publish.  It is inside stage A's whole-capture window and OUTSIDE the
        # bounded stage-B before/after window.
        lines += chain_lines(WS_PID, 72, 31, offset=-0.004)
        lines += chain_lines(WS_PID, 72, 33, offset=-0.003)
    return lines


def next_seq(step=2):
    p = ROOT / "ws-seq"
    try:
        n = int(p.read_text().strip())
    except (OSError, ValueError):
        n = 64000
    n += step
    p.write_text(str(n))
    return n


def ul_surface(buckets, sc):
    """Model the handful of surfaces the real WindowServer reuses.  The production per-(surface, connection, epoch)
    unified-log budget is shared by every op of the same surface, so cycling a fixed 2-3 surface set is what makes a
    budget-exhaustion negative reachable inside one measured window."""
    surfaces = [int(x) for x in sc.get("ul_surfaces", [72, 73, 74])]
    i = int(buckets.get("__next", 0))
    buckets["__next"] = i + 1
    return surfaces[i % len(surfaces)]


def ul_mode():
    """The two real logging regimes: (a) opt-in time-sampled groups, one complete generation per interval, bounded by
    the production ROLLING-WINDOW budget (3 lines x (3600 s / interval) + one group; 10,803 at 1 s), so a healthy
    stream never marks; (b) the legacy 32-line-per-lifetime budget.  `ul_legacy` models a plugin predating sampling
    even when the runbook has the interval configured.  The rehearsal is far shorter than one window, so one
    constant budget models the window; a scenario may lower `ul_sample_cap` to force a real overflow."""
    sc = scenario()
    ms = int(sc.get("ul_sample_ms", 1000))
    if ms > 0 and not sc.get("ul_legacy", False):
        default_cap = 3 * (int(3600e9 / (ms * 1e6)) + 1)
        return ("sample", int(sc.get("ul_sample_cap", default_cap)))
    return ("legacy", int(sc.get("ul_budget", 32)))


def emit_budgeted(buckets, lines, surface, conn, epoch, offset=0.0):
    """Print `lines` through the production budget.  Sampled mode admits a COMPLETE chain or nothing (never a partial
    generation); legacy mode counts lines and emits one bounded exhaustion marker when the budget is spent.  The
    marker is a logging receipt, never a publish."""
    mode, budget = ul_mode()
    pid = WS_PID
    for line in lines:
        m = re.search(r"pid=(\d+)", line)
        if m:
            pid = int(m.group(1))
            break
    if mode == "sample":
        key = "sample:%d:%d:%d" % (surface, conn, epoch)
        used = int(buckets.get(key, 0))
        if used + len(lines) > budget:
            if not buckets.get(key + ":marked"):
                buckets[key + ":marked"] = 1
                print(ev("phx surf-evidence: pid=%d op=evidence-budget state=exhausted surface=%d conn=%d "
                         "epoch=%d lines=%d sampled=1" % (pid, surface, conn, epoch, budget), offset), flush=True)
            return
        buckets[key] = used + len(lines)
        for line in lines:
            print(line, flush=True)
        return
    for line in lines:
        key = "legacy:%d:%d:%d" % (surface, conn, epoch)
        used = int(buckets.get(key, 0))
        if used < budget:
            buckets[key] = used + 1
            print(line, flush=True)
            continue
        if used == budget:
            buckets[key] = budget + 1
            print(ev("phx surf-evidence: pid=%d op=evidence-budget state=exhausted surface=%d conn=%d epoch=%d "
                     "lines=%d" % (pid, surface, conn, epoch, budget), offset), flush=True)
        return


def emit_line_budgeted(buckets, line, offset=0.0):
    """A single evidence line (legacy path only).  Chains go through emit_budgeted as a complete group."""
    m = re.match(r"^\S+ \S+  phx surf-evidence: pid=(\d+) op=(\w+) surface=(\d+)\b.* conn=(\d+) epoch=(\d+)",
                 line)
    if not m:
        print(line, flush=True)
        return
    emit_budgeted(buckets, [line], int(m.group(3)), int(m.group(4)), int(m.group(5)), offset)


def emit_preamble(buckets, lines):
    """Adopts/refusals print directly; publish chains are admitted as one complete group."""
    pending, surface, conn, epoch = [], None, None, None
    for line in lines:
        m = re.match(r"^\S+ \S+  phx surf-evidence: pid=(\d+) op=(\w+) surface=(\d+)\b.* conn=(\d+) epoch=(\d+)",
                     line)
        if not m:
            print(line, flush=True)
            continue
        pending.append(line)
        surface, conn, epoch = int(m.group(3)), int(m.group(4)), int(m.group(5))
        if m.group(2) == "composite":
            emit_budgeted(buckets, pending, surface, conn, epoch)
            pending = []
    for line in pending:          # an incomplete preamble chain is not a sampled group
        print(line, flush=True)


def cmd_log(argv):
    if argv and argv[0] == "stream":
        sc = scenario()
        buckets = {}      # in-process only: the stream is the only emitter, so no concurrent state.json race
        emit_preamble(buckets, preamble_lines(sc))
        # One chain per newly appended measured-window mark.  The stream lives across A2 -> B -> HOME, so every
        # window (not only the first) gets its own publish with a fresh, increasing seq.
        def marks():
            try:
                return (ROOT / "window-marks").read_text().count("\n")
            except OSError:
                return 0
        seen = marks()
        while True:
            m = marks()
            if m > seen:
                for _ in range(m - seen):
                    if sc.get("ws_window", "in-window") != "none":
                        time.sleep(float(sc.get("window_delay", 0.03)))
                        seq = next_seq()
                        conn = window_conn(sc)
                        pid = WS_PID + 1 if sc.get("ws_wrong_pid") else WS_PID
                        surface = ul_surface(buckets, sc)
                        chain = chain_lines(pid, surface, seq, conn=conn, offset=0.0)
                        emit_budgeted(buckets, chain, surface, conn, WS_EPOCH)
                seen = m
            time.sleep(0.005)
    if argv and argv[0] == "show":
        sc = scenario()
        style = "json" if "--style" in argv and "json" in argv[argv.index("--style") + 1:] else "compact"
        if style == "json":
            print(json.dumps(json_reg_records(sc)))
            return 0
        for line in reg_adopts(sc):
            if sc.get("compact_offsetless"):
                line = strip_offset(line)
            print(line)
        return 0
    return 0


def strip_offset(line):
    """Drop a trailing +HHMM from the leading timestamp (the e847 compact shape)."""
    m = re.match(r"^(\S+ \S+?)([+-]\d{4})(\s{2}.*)$", line)
    return m.group(1) + m.group(3) if m else line


def compact_parts(line):
    m = re.match(r"^(\S+ \S+)\s{2}(.*)$", line)
    return (m.group(1), m.group(2)) if m else (None, line)


def json_reg_records(sc):
    """The same registration evidence in `log show --style json` shape."""
    recs = []
    for line in reg_adopts(sc):
        stamp, msg = compact_parts(line)
        if stamp is None:
            continue
        if sc.get("json_offsetless"):
            stamp = re.sub(r"[+-]\d{4}$", "", stamp)
        recs.append({
            "timestamp": stamp,
            "bootUUID": "FAKE-BOOT-0000-0000-0000-000000000000",
            "processID": WS_PID,
            "eventMessage": msg,
            "subsystem": "com.phx.PhxBringup",
        })
    if sc.get("oldboot_same_pid"):
        # A prior boot reused PID 204 and its adopt line survives the 24 h lookback.  Only the boot UUID (JSON)
        # can reject it if its wall time were forged forward; time alone rejects the honest case.
        stamp = ts(0.0)
        if sc.get("json_offsetless"):
            stamp = re.sub(r"[+-]\d{4}$", "", stamp)
        recs.append({
            "timestamp": stamp,
            "bootUUID": "FAKE-OLD-BOOT-1111-1111-1111-111111111111",
            "processID": WS_PID,
            "eventMessage": "phx surf-evidence: pid=%d op=adopt conn=9 reg=1 epoch=1 capable=0" % WS_PID,
        })
    if sc.get("pid_process_mismatch"):
        stamp, msg = compact_parts(reg_adopts(sc)[-1])
        recs.append({
            "timestamp": stamp,
            "bootUUID": "FAKE-BOOT-0000-0000-0000-000000000000",
            "processID": 999,
            "eventMessage": msg,
        })
    return recs


def cmd_launchctl(argv):
    # The runbook wraps both the workload and screencapture in `launchctl asuser ... sudo -u ...`.
    # A capture must produce the scenario's image; a workload becomes a live frame producer.
    # NVMTL_PHX_SS_SAMPLE_MS is deliberately NOT served here: the real NVMTL constructor clears inherited
    # NVMTL_* and loads them from nvrm610.conf, so a launchd/console value would be a false proof.  The offline
    # entry writes the conf the runbook reads (NVMTL_CONF) instead.
    if "screencapture" in argv:
        sc = scenario()
        if sc.get("capture_fail"):
            print("screencapture: simulated failure", file=sys.stderr)
            return 1
        path = argv[-1]
        png(path, 2560, 1600, bool(sc.get("capture_pattern", True)))
        return 0
    return run_workload(argv)


class _PhxTimespec(ctypes.Structure):
    _fields_ = [("tv_sec", ctypes.c_long), ("tv_nsec", ctypes.c_long)]


_PHX_LIBC = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)


def mono_ns():
    """Darwin CLOCK_MONOTONIC via libSystem, independent of the interpreter's time.monotonic_ns domain.

    Apple's /usr/bin/python3 (3.9) reports time.monotonic_ns() as process-relative nanoseconds (~ms), which
    is not comparable with the runbook's snapshot anchors; phx_frameflow compares this receipt to those
    anchors, so it must read the same kernel clock the real workload does.
    """
    ts = _PhxTimespec()
    if _PHX_LIBC.clock_gettime(6, ctypes.byref(ts)) != 0:
        raise RuntimeError("clock_gettime(CLOCK_MONOTONIC) failed")
    return ts.tv_sec * 1000000000 + ts.tv_nsec


def run_workload(argv):
    """A real producer loop: one PHX-ANIM start, then one PHX-FRAME per ACTUAL 'draw' (timer-driven here, but the
    receipt is the only load evidence frameflow reads), until SIGTERM.  Scenarios can suppress/poison the frames:
    none|one|static|mixed|wrongpid|stale_start.  The process a runbook kills is this process itself."""
    sc = scenario()
    receipt = os.environ.get("PHX_ANIM_RECEIPT", "")
    for a in argv:
        if a.startswith("PHX_ANIM_RECEIPT="):
            receipt = a.split("=", 1)[1]
    # The wrapped command is `launchctl asuser <uid> sudo -u <user> env ... <workload> <seconds>`; the FIRST
    # numeric token is the uid, so take the LAST one (the workload's run length).
    secs = 300.0
    for a in reversed(argv):
        if re.match(r"^[0-9]+(\.[0-9]+)?$", a):
            secs = float(a)
            break
    pid = os.getpid()
    mode = sc.get("frames", "normal")
    fd = -1
    frames = 0
    stopped = {"v": False}

    def stop(_signum, _frame):
        stopped["v"] = True

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    if receipt:
        fd = os.open(receipt, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
        start = mono_ns() + (10_000_000_000 if mode == "stale_start" else 0)
        os.write(fd, ("PHX-ANIM start mono_ns=%d pid=%d fps=100.0\n" % (start, pid)).encode())

    def emit(x, frame_pid=None):
        nonlocal frames
        frames += 1
        if fd < 0:
            return
        line = "PHX-FRAME frame=%d mono_ns=%d x=%d pid=%d\n" % (
            frames, mono_ns(), x, frame_pid if frame_pid is not None else pid)
        os.write(fd, line.encode())

    start_t = time.monotonic()
    wrote_one = False
    while not stopped["v"] and (time.monotonic() - start_t) < secs:
        if mode == "none":
            pass
        elif mode == "one":
            if not wrote_one:
                emit(0)
                wrote_one = True
        elif mode == "static":
            emit(0)
        elif mode == "mixed":
            emit((frames * 37) % 1000, pid + 1 if frames % 5 == 4 else pid)
        elif mode == "wrongpid":
            emit((frames * 37) % 1000, pid + 1)
        else:
            emit((frames * 37) % 1000)
        time.sleep(float(sc.get("frame_interval", 0.01)))
    if fd >= 0:
        os.write(fd, ("PHX-ANIM end frames=%d mono_ns=%d pid=%d\n" % (frames, mono_ns(), pid)).encode())
        os.close(fd)
    return 0


def png(path, w, h, pattern):
    # The real capture is 2560x1600 and the real ROI is 1024,544,512,512 (points x scale 2).  Keep the
    # same geometry so the real ROI checker exercises the same region, but only paint the ROI band.
    cache = ROOT / (".capture-pattern.png" if pattern else ".capture-flat.png")
    if cache.is_file():
        shutil.copyfile(cache, path)
        return
    rx, ry, rw, rh = 1024, 544, 512, 512
    flat = bytes((128, 128, 128)) * w
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        if pattern and ry <= y < ry + rh:
            row = bytearray(flat)
            for x in range(rx, min(rx + rw, w)):
                r = (x * 4) % 256
                g = (y * 4) % 256
                b = ((x + y) * 3) % 256
                off = x * 3
                row[off:off + 3] = bytes((r, g, b))
            raw += row
        else:
            raw += flat

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    blob = (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(raw), 1)) + chunk(b"IEND", b""))
    Path(path).write_bytes(blob)
    try:
        shutil.copyfile(path, cache)
    except OSError:
        pass


def cmd_screencapture(argv):
    sc = scenario()
    if sc.get("capture_fail"):
        print("screencapture: simulated failure", file=sys.stderr)
        return 1
    path = argv[-1]
    png(path, 2560, 1600, bool(sc.get("capture_pattern", True)))
    return 0


def cmd_codesign(argv):
    if scenario().get("bad_signature"):
        print("code object is not signed at all", file=sys.stderr)
        return 1
    return 0


def cmd_sleep(argv):
    try:
        secs = float(argv[0]) if argv else 0
    except ValueError:
        secs = 0
    # Every measured nap (>= 2 s) in A2, B and HOME appends one mark; the single continuous log stream emits one
    # publish chain per newly appended mark, so each measured window gets a chain strictly inside it.  The sleep
    # is shortened so the offline rehearsal does not actually wait the full wall time.
    marked = False
    if secs >= 2:
        with open(ROOT / "window-marks", "a") as f:
            f.write("%.6f\n" % time.time())
        marked = True
    time.sleep(min(secs, 0.6) if marked else 0.05)
    return 0


def main():
    name = os.path.basename(sys.argv[0])
    argv = sys.argv[1:]
    table = {
        "sysctl": cmd_sysctl,
        "kextstat": cmd_kextstat,
        "pgrep": cmd_pgrep,
        "ps": cmd_ps,
        "stat": cmd_stat,
        "lsof": cmd_lsof,
        "nvram": cmd_nvram,
        "dwarfdump": cmd_dwarfdump,
        "ioreg": cmd_ioreg,
        "log": cmd_log,
        "launchctl": cmd_launchctl,
        "screencapture": cmd_screencapture,
        "codesign": cmd_codesign,
        "sleep": cmd_sleep,
    }
    fn = table.get(name)
    if not fn:
        print("fake_backend: unimplemented shim %s" % name, file=sys.stderr)
        return 127
    return fn(argv)


if __name__ == "__main__":
    sys.exit(main())
