# Stage-2 frame-flow package — report, pins, and rerun

Round: offline only. Base: `build/e856-auto-capture-stage2/package` (its `FROZEN.sha256` is verified before the
copy; the original package and every uncommitted worktree change are untouched). Output:
`build/e856-stage2-frameflow/package`.

## What this package adds to the frozen e856 runbook

1. **One continuous animated workload and one continuous log across A2 → B → HOME.** The workload is
   `tools/ws_anim_scaled` (fixed e754 ROI, out-of-ROI moving marker, per-draw monotonic receipt). It is never
   relaunched between stages; `launch_still` truncates the receipt once and the log starts before the first gate.
2. **Per-window frame-flow verdicts** (`tools/phx_frameflow.py`), each bound to its own window:
   one start marker before the window, one pid, strictly increasing frame numbers, ≥2 marker positions, frames in
   both halves of the window, every required counter present on both sides (an absent field is never 0), a copy-free
   stable window, and a copy-only HOME window.
3. **A2 is verified before B opens**, and **B is verified before `SHARED_CLAIM_OK`**. The HOME verdict is taken
   while the same workload and the same log are still live. A negative therefore fails at its earliest verifiable
   site; if B fails after opening zerocopy, the normal EXIT cleanup still takes the explicit disable/HOME/proof route
   and closes every gate.
4. **WS verdicts are wrapped with `pid + window + since + until`** and refused if any of them does not match, so an
   A-segment verdict (e856 seq 63971) cannot authorize B.
5. **HOME frames and the WS chain are bound to the copy tool's actual counted interval.** The patched
   `tools/phx_home_snapshot.py` prints `window_bounds mono_start_ns=… mono_end_ns=… wall_start=… wall_end=…`,
   taken after all baseline counter reads and before the first final counter read. The same two coherent
   `request+generation` snapshots still bracket every read, so the evidence window is a strict subset of the
   request proof. The runbook no longer appends a delay after the count: the outer post-window snapshot must
   begin within 1.8 s of the counted end (offline ~1.1 s of mock `sysctl` startup; live is milliseconds), and
   the window must be ~2 s. A newer request inside the bracket, or frames only before the bracket, is refused.
6. **Capacity liveness is unknown unless the kernel granted `PHXN_HELLO_F_LIVEDIAG`** (`livecap=1`). A synthetic
   `live=0` inserted into an e856 refusal line stays unknown; the client retries once with legacy flags on
   `kIOReturnBadArgument`, so an old kernel keeps selector 23.

## Publish-evidence budget and time sampling

Production caps the unified evidence at **32 lines per (surface, connection, epoch)**. At a sustained 30 fps,
ARM+READY+COMPOSITE spend that in **~0.35 s** — long before the first measured window. Emission then stops; a
window with no line would otherwise be indistinguishable from "no publish".

- The plugin (and the offline backend) emits **one bounded marker**
  `phx surf-evidence: pid=… op=evidence-budget state=exhausted surface=… conn=… epoch=… lines=32` on first
  exhaustion. The runbook classifies a window with that marker as **`WS_BUDGET … UNKNOWN`**, never as a
  hardware/driver failure and never as a pass. An old plugin has no marker and the message says budget exhaustion is
  then indistinguishable from a real gap.
- The package also carries **opt-in time sampling**: `NVMTL_PHX_SS_SAMPLE_MS` (default 0 = off) records at most one
  **complete ARM/READY/COMPOSITE group** per (surface, connection, epoch) per interval, bounded per **rolling
  one-hour window** by what that interval can spend in an hour (1 s -> 10,803 lines, 500 ms -> 21,603); a group is
  admitted only if all three lines fit. The window rolls inside the process lifetime, so a WindowServer measured
  hours after boot still carries complete groups; the old fixed 256-line lifetime cap made every window after
  ~85 s of 1 s sampling unprovable, which is what the e873 A2 round hit. A duplicate line for an already-complete
  generation is dropped silently, and a generation already Composited is never chosen again, so an interval cannot
  end in a guaranteed NotReady COMPOSITE.
- **The trial value goes through the real configuration path, not launchd.** `src/nmplugin/NVMTLObjects.m` clears
  every inherited `NVMTL_*`/`NVK_*`/`NVRM_*` variable and then loads those keys from
  `/Library/GPUBundles/nvmtl/nvrm610.conf`, so a `launchctl getenv`/console value never reaches WindowServer.
  The builder patches the copied frozen stager: `knob_on()` writes `NVMTL_PHX_SURFSHARE=1` and
  `NVMTL_PHX_SS_SAMPLE_MS=1000` in the same `write_in_place()` call (same inode, both hard links preserved), and
  `striped_knob()` removes both; `recover` restores the original bytes. The frozen e856 package is untouched.
- The runbook's preflight reads that conf (`NVMTL_CONF` for the offline copy) and requires ≥500 ms. After HOME it
  additionally parses the continuous log and requires **≥3 complete same-seq groups from the measured
  WindowServer pid whose median gap is 0.5–2.5× the configured interval**, and refuses if the sampled lifetime cap
  marker appears. Configuration alone is never accepted as proof that the running plugin sampled.

### Measured timing shape (offline, real plugin publish path, 30 fps, real stage waits)

`tools/stage2_frameflow/measure_evidence_budget.cpp` drives the actual `nvmtl_surf_share_publish` with the fake
selector-23 service through the runbook's timing shape (13 s warm-up, 4 s A2, 2 s settle, 4 s B, 1 s transition,
4 s HOME) at 30 fps. `--quick` runs one mode; the default runs all four.

| mode | surfaces | A2 complete groups | B complete groups | HOME complete groups | total unified lines |
|---|---|---|---|---|---|
| legacy 32-line budget | 1 | 0 | 0 | 0 | 32 + 1 marker |
| sampled 1 s | 1 | 4 | 4 | 4 | 84 |
| legacy 32-line budget | 3 rotating | 0 | 0 | 0 | 96 + 3 markers |
| sampled 1 s | 3 rotating | 12 | 11 | 12 | 243 (≤256, no marker) |

The legacy row is the coordinator's concern made concrete: a normal sustained workload cannot leave a chain in any
measured window. The sampled row is the positive answer: every window carries several **complete, same-seq**
generations, and the total stays bounded. Each sampled group names the exact generation the kernel acknowledged
(`ack == seq`), and all three lines carry that same `seq`, so a group is never stitched from an old EXPORT or from a
different submission.

Rerun:

```
cc -std=c11 -DNVMTL_SS_TEST -O2 -Isrc -Isrc/uapi -c src/nmplugin/nvmtl_surf_share.c -o build/tests/nvmtl_measure.o
c++ -std=c++17 -O2 -DNVMTL_SS_TEST -Isrc -Isrc/amd -Isrc/uapi -Isrc/winsys \
    tools/stage2_frameflow/measure_evidence_budget.cpp build/tests/nvmtl_measure.o \
    src/uapi/phx_surf_share_c.cpp src/uapi/phx_surf_share_client.cpp \
    -framework IOKit -framework CoreFoundation -o build/tests/measure_evidence_budget
build/tests/measure_evidence_budget          # ~2 min; --quick runs the sampled 3-surface mode only
```

## Offline entry and negative cases

```
cd build/e856-stage2-frameflow/package
bash stage2/run_stage2_frameflow_offline.sh success      # rc 0, STAGE2_EVIDENCE_OK
bash stage2/run_stage2_frameflow_offline.sh frameflow-negative
```

The negative suite runs the real `runbook/trial_plan.sh live --authorized --execute` through PATH shims:

| case | first failure site | why |
|---|---|---|
| e856-static | stage-a (B never opens) | no frame inside A2 |
| static-frames | stage-a | every frame has the same marker x |
| mixed-pid | stage-a | a foreign pid's frame is inside the window |
| stale-start | stage-a | start marker is later than the window |
| log-gap | stage-a | no publish chain in A2 |
| budget-a2 | stage-a | legacy budget marker inside A2 |
| budget-before | stage-a | same-lifetime marker earlier; window is UNKNOWN by budget |
| home-request-change | stage-c | a newer request lands between the copy window's start/end coherent proofs; the same-request window refuses |
| home-frames-baseline-only | stage-c | frames exist only while the baseline counters are read (before the counted interval starts); the narrowed HOME window has no chain |
| sampling-off | stage-a, before surfshare | the staged conf has no sampling knob, so a sustained window cannot carry a chain; refused before any gate |
| sampling-conf-missing | stage-a, before surfshare | the conf path itself is absent; same fail-closed refusal |
| no-progress | stage-b | B opened, but no completion counter moved; HOME recovery still proven (`home_ok=1`) |
| budget-b | stage-b | legacy budget reaches B; HOME recovery still proven (`home_ok=1`) |

`SHARED_CLAIM_OK` must be absent in every stage-a negative; a stage-a negative must not write flip=1 or
zerocopy=1 (checked against the shim's write log). The full negative suite (13 cases) passes with 0 failures, and
the success case carries `HOME_WINDOW_BOUNDS`, `HOME_WINDOW_DURATION seconds=2.000` (offline; the 2 s sleep, no
baseline-read cost and no post-window delay), `HOME_POST_WINDOW_GAP_MS` and `SAMPLING_EVENTS groups=10`.

## Pins and rerun

The builder verifies the source `FROZEN.sha256`, writes `PINS.sha256` (57 files) and `FROZEN.sha256` (93 files),
refuses if the result does not verify against its own freeze, and prints both pin hashes:

```
PINS_SHA256   <printed>
FROZEN_SHA256 <printed>
```

The pins of the delivered build are also recorded in the worker_done/report message and in
`build/e856-stage2-frameflow/package/stage2-manifest.json` (which is itself inside `FROZEN.sha256`). They are not
embedded in this file, because this file is one of the frozen inputs and cannot contain the hash of the freeze that
contains it.

Rebuild:

```
python3 -I tools/build_e856_stage2_frameflow.py
```

Unit/regression tests used alongside the package:

```
make build/tests/test_nvmtl_publish && build/tests/test_nvmtl_publish
python3 -I tests/test_phx_frameflow.py
python3 -I tests/test_hello_pairing.py
build/tests/test_surf_share_hello_decode
```

## What is still hardware-only (explicit gaps)

- The animated workload and both automatic screenshots on the real display; the package checks the frozen e754 ROI
  and the out-of-ROI marker only on captured pixels.
- Real WindowServer/driver receipts: `op=arm/ready/composite` sequences, counter steady clocks, and a real HOME
  request window. The offline run uses the real runbook and the real plugin source, but the kernel half is faked.
- Writing `NVMTL_PHX_SS_SAMPLE_MS=1000` into the real `nvrm610.conf` through the stager and proving the running
  WindowServer plugin sampled: on hardware the conf read is the same one the constructor already performs, and the
  log's complete groups (pid + ~1 s period) are the proof. The offline entry models the conf at `NVMTL_CONF`; it
  cannot prove the real constructor/plugin pairing. The precise 2 s HOME counted interval on live sysctls
  (the offline number includes subprocess `sysctl` startup, ~1.1 s of post-window final reads).
- Live capacity liveness (`livecap=1`) and the refusal path itself.
