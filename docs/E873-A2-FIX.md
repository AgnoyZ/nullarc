# e873 A2 failure — root cause, fix, and next-round build

Round: offline only. Nothing here staged, installed, loaded, armed, rebooted, or written to the ESP/NVRAM. The
frozen e873 package, its receipts, and `phx-live-evidence/e873-20261207T010127` are read-only and untouched.
Task `task_26c84cbc83c7`, dispatch `ctx_6c438b1df039`.

## 1. What failed in e873 (two independent causes)

**A. Publish evidence stopped at a LIFETIME cap, not at the hardware.** The NVMTL source baked into
`76AB5E93` (`src/nmplugin/nvmtl_surf_share.c` = `1876c68377bdf4c05db643356428c11d2c22b6c6fcd9e9a17ee4d94090b0936f`)
bounded time sampling at **256 unified lines per (surface, connection, epoch) for the whole process lifetime**.
At `NVMTL_PHX_SS_SAMPLE_MS=1000` WindowServer 204 spends exactly 3 lines per second, so the cap is reached after
~85 s of WindowServer life (~02:13:34). It was reported at 02:25:21.307:

```
op=evidence-budget state=exhausted surface=20 conn=84995 epoch=6 lines=256 sampled=1
```

After that the plugin emitted no further ARM/READY/COMPOSITE for that bucket. A2 (02:25:31.620677–35.827051) had a
real VBL and `copy_h0 +118 / copy_us +350864`, but its window log carried only the legacy export/nominate/map
lines, so `phx_publish_verdict` printed `proven=0 … missing=export,arm,ready,composite` and the runbook exited 4.
That is a **logging-budget failure**, not a driver/hardware failure: the same window's copy counters moved.

There was a **second accounting bug in the same path**. When a duplicate publish named the same seq as the
current sampled generation (WindowServer re-publishes its last submit when no new frame arrived), `arm`/`ready`
already made the group complete; the next extra line took the `sample_lines >= 3` branch and emitted the
`lines=256` cap marker **with only three lines spent**. That is the marker that appeared immediately before the
`composite=-2/status=9` duplicate line in e873.

Kernel semantics behind that duplicate line, from `src/phxbringup/core/sched/surface_ready.cpp`: `arm()` is
idempotent `Ok` for the same binding and does not change the version state; `composited()` accepts only
`SurfState::Ready`, so a second COMPOSITE of an already-Composited seq returns `Status::NotReady = 9`. It is a
truthful kernel answer, but it is not a new publish and must not spend a fresh evidence group.

**B. The animated workload could not write its receipt.** `launch_still()` ran `: >"$OUT/anim.txt"` as root and
then launched the workload as the console user. The file was `root:staff 0600`, so the uid-501 append failed and
the receipt stayed 0 bytes. Even with publish evidence fixed, the frame-flow verdict would fail. This is a real
permission-path defect, not a workload defect.

## 2. Fix A — rolling window, truthful marker, no duplicate groups

`src/nmplugin/nvmtl_surf_share.c` now keeps the same rate (one complete same-seq group per configured interval,
default off) but bounds it **per rolling one-hour window per bucket** instead of per lifetime:

- window length `NVMTL_SS_SAMPLE_WINDOW_NS` = 1 h; budget =
  `NVMTL_SS_SAMPLE_GROUP * ((3600 s / interval) + 1)` (1 s -> 10,803 lines / 3,601 groups; 500 ms -> 21,603).
- a window starts when the previous one has elapsed (a backwards clock step also starts one instead of stalling);
  the budget and the one-marker latch reset with it.
- a group is admitted only when all three of its lines fit; a partial group is never recorded.
- an extra line for an already-complete generation is **dropped silently** (duplicate event), never reported as a
  cap.
- a generation already recorded as Composited is **never chosen** as the next sampled generation (`composited()`
  can succeed once per version), so an interval cannot land on a duplicate and end in a guaranteed NotReady
  COMPOSITE.
- the marker is emitted only when the real per-window budget is exceeded, and reports that budget
  (`lines=<budget> sampled=1`), once per window.
- the legacy 32-line per-(surface, connection, epoch) channel for EXPORT/refusal/failure lines is unchanged, and
  the `reserved[]` ABI is unchanged (`sizeof(phxn_surf_share) == 96`).

Start/end boundary for the runbook: sampling is armed by the same conf knob as before
(`NVMTL_PHX_SS_SAMPLE_MS`, written into `nvrm610.conf` by the stager) and is per process lifetime; the window rolls
inside that lifetime. A2/B/HOME each get complete same-seq groups because each measured window (4 s at a 1 s
interval) contains ~4 intervals, and each interval admits one fresh generation. No runbook assertion is weakened:
the window still needs a complete ARM/ACK==seq + READY(state=2) + COMPOSITE(state=3) chain from the measured
WindowServer pid, and an in-window budget marker still makes the window UNKNOWN (never a pass).

## 3. Fix B — console-uid session receipt with a two-UID proof

The runbook (`tools/stage2_frameflow/trial_plan.sh`, and the e873-lineage patch below) now:

- keeps the receipt in a dedicated `mktemp -d` session directory under `/tmp` (world-traversable, sticky) owned by
  the console uid with mode 0700 — **outside the root-owned evidence root**, and immune to a restrictive umask on
  that root; the file itself is console-uid-owned, 0600, one link.
- on a live root run, proves the path with a **real different-UID append**:
  `launchctl asuser "$CONSOLE_UID" sudo -u "$CONSOLE_USER" /bin/sh -c 'id -u'` must report the console uid and
  must differ from the runbook uid, the console subprocess appends one probe line, root verifies it, the inode is
  unchanged, and only then is the probe truncated on the same inode. Any failure exits `RECEIPT_UNWRITABLE`.
- waits a bounded 10 s for `PHX-ANIM start` from the console-uid workload, re-checks the owner uid and inode, and
  fails closed if the workload exited or replaced the file.
- archives the single session file at end of run to `$OUT/anim-receipt.txt` with `sha256`, writer uid, inode and
  line count (`RECEIPT_ARCHIVE`), verifying the inode did not change before the copy.
- records `RECEIPT_TWO_UID proven …` only for the root/console-uid case. Sandbox/offline/same-uid rehearsals record
  `RECEIPT_TWO_UID not-proven reason=…` and never a green proof.

Two-UID execution status on this host: **not executed** — this session is uid 501 and `sudo` requires an
unattended password. The code path fails closed and does not claim green; the proof runs on the next live root leg.

## 4. Provenance and the next-round build

Independent directory: `build/e873-a2-fix/`. The frozen `build/e873-combined-candidate` is only read.

| item | SHA-256 / UUID |
|---|---|
| control input (e873 `input/`, unmodified) rebuilt | `24557886437cc55eaf2674644823533c3893d883f4c82d267da4f4fefebfad3c` / `76AB5E93-AC0B-3BBF-8049-4351F78D0A2D` |
| fixed source `src/nmplugin/nvmtl_surf_share.c` | `6f47f8fe91f9cdea493a703983b06c77a100ad47fd91a08f42c7040832da74fd` |
| fixed source `src/nmplugin/nvmtl_surf_share.h` | `388bb56d552b63172099a361a606f01c95f9d1caf01cbc94bc98d0b6b7caeaf7` |
| next-round raw `NVMTLDriver.new` (`build/e873-a2-fix/input-fix`, and the worktree rebuild) | `b169daecd869b3ac9cee455b9e767119d951efe2ad893b53cf9d0b772c6b4ef8` / `8087A222-6BE3-3BDE-B1D8-151852E573D8` |
| RADV/Mesa raw dylib (unchanged; no Mesa input touched) | `cc6cba9c68abfd533453e1e7033d955f85fd53cf7d08f3a9f35cc9b89e54cc5e` / `CA6BCA4B-CA86-3416-B696-9283FE158C6C` |

The control rebuild reproduced the sealed e873 raw bytes and UUID exactly before the fix was applied, so the next
round's delta is the two plugin files only. The delta is
`build/e873-a2-fix/nvmtl-evidence-budget.patch`
(`192099710d972104c73038c6c74632ef48ed070b351b5af7ff13c8b63154c0c3`, `patch -p1` against the frozen input).
The RADV dylib is byte-identical to the verified candidate; nothing in
`mesa/` changed. The binary is an unsigned raw `-bundle` product; the stager signs it (as before).

Runbook: `build/e873-a2-fix/runbook/trial_plan.sh` =
`e26fec3fd1b967659eb97e6b8ca59dc6a7cae01f31977a7c6f05fb880cbc053f`;
its delta against the frozen
`bb18fb50ee7b5e567dd9aac763208c9732b10f6903515c66fd2a8a326e3033a8` is
`build/e873-a2-fix/receipt-permission.patch`
(`17f3f3ae7d1c632114ea0082ded3801ce38a1ef8b77a1fef5b45f99f9b28f00f`, applies to the frozen runbook with
`patch -p1`). The source runbook
`tools/stage2_frameflow/trial_plan.sh` =
`287000776a2c68a45efc7134a216ff747a1bcff473b391a83fb90133fb8812bd`.

## 5. Tests (offline)

- `build/tests/test_nvmtl_publish`: the 10 s/1 s positive still records 9–11 complete same-seq groups with zero
  legacy lines; a duplicate publish of a Composited seq adds no sampled line and **no marker** (only the real
  failure line); a simulated 200 s run at 1 s records 200 complete groups (600 lines, past the old 256-line cap)
  with no marker; a forced budget of 3 emits exactly one `lines=3 sampled=1` marker and the next 1 s window admits
  again; 8 dense small surfaces each produce complete groups with no marker. ASan/UBSan.
- `tools/stage2_frameflow/measure_evidence_budget` (real plugin, real timing shape): sampled 1 s -> 4/4/4 groups
  (1 surface) and 10/11/12 (3 surfaces), 243 total lines, no marker; legacy rows unchanged (0 groups, marker).
- Offline stage-2 suite through the real runbook and fake backend (`build/e873-a2-fix/offline-suite.log`,
  `run_stage2_frameflow_offline.sh all`): **23 CASE_PASS, 0 CASE_FAIL, `ENTRY_SUITE_DONE failures=0`**, including
  the receipt assertions (recorded as `RECEIPT_TWO_UID not-proven`, `RECEIPT_START proven`, `RECEIPT_ARCHIVE` with
  a 64-hex sha256; a same-uid rehearsal that printed `RECEIPT_TWO_UID proven` would have failed the case).
  Package built from the final sources: `PINS.sha256` = `9e98c81cfc1e0e12473946479d3d6325f6532017949cea1f65f50328dd64eef0`,
  `FROZEN.sha256` = `4bbc317ef94867537d8498bc37a3ae0d062b391303da8f4a5e9aa043ff4a03f5`.
- `tests/fake_surf_share.h` now models the kernel's idempotent-same-binding ARM (an already-Composited version is
  not re-armed); all six fake-based suites pass.

## 6. Still hardware/live-only

- The next-round NVMTL bytes have not been loaded, signed into a bundle, staged, or run on the GPU.
- The real two-UID receipt proof (root -> console uid) has not executed here (no unattended root); it will run on
  the live leg and fails closed if absent.
- A2/B/HOME publish chains, HOME capture and the real WindowServer crash/lifetime behavior remain live checks.
