# e856 live-round offline diagnosis — capacity refusal, coverage, and the Stage-B window

Round: `e856-20261206T225436` (boot `2F8CC46F-0805-499D-A446-46DD9D562A70`, WindowServer pid 204).
This note is offline-only: it reads the collected receipts and production source. It does not deploy,
arm, reboot, open a gate, take a screenshot, or run a live test. The frozen e856 package is untouched.

## 0. Result in one paragraph

The `used=64 cap=64` line is consistent with the **device-wide kernel share-entry table**
(`phx::mm::SurfaceShare::e_[kShareMaxEntries=64]`) and with its source-level refusal path; the receipts do
not by themselves prove which table produced it, but `reason=1`, `used=64`, `cap=64` and the 96-byte ABI
contract are the shape that path writes. The single captured refusal (`23:29:18.828`) is **0.436 s after**
`p2-after` (`23:29:18.392`), so it cannot explain the measured window's flat counters. That window proves
**no transaction completed** (copy, flip and zerocopy counters are all flat while `phxfb_vbl_n` advanced by
**506**; the `+925` figure is the different gate0 → after span, not this window). It does **not** distinguish
"no submission", "a transaction that was skipped/kept the previous frame", or "submitted but never completed":
the runbook never sampled `nvaccel_iop_empty`/`copy_skip`/`fail`. Only **four** exports are logged before the
blind interval, which proves four attributed entries, **not** that the table held only four; the growth from
four observed exports to `used=64` happened in the 18.392 s blind interval and is **inference**, not an
observation, and the receipts cannot attribute that growth to this run's process or to any other owner. The
one-shot still workload leaving the measured window without a transaction is the leading **hypothesis** for the
empty window (a measurement-design failure), not a proven product behavior. The receipts cannot separate live
from revoked/stale entries; that is the observation gap the minimal diagnostic candidate closes in the next
package, not something e856 measured.

### Claim / evidence class

| Claim | Class |
|---|---|
| `used=64 cap=64` at the captured refusal | **read** from the receipt |
| the refusal is 0.436 s after `p2-after` | **read** (timestamps) |
| no copy/flip/zerocopy **completion** inside `p2-before..p2-after` | **read** (counter deltas) |
| `phxfb_vbl_n` +506 in that window; +925 across gate0..after | **read** (keep the two spans separate) |
| "no submit / skipped / incomplete" | **not observable** in e856 (fields unsampled) |
| table occupancy was 4 before the blind interval | **not proven**; four exports ≠ four used entries |
| growth in the blind interval belongs to this run/process | **inference**, not attribution |
| the still workload caused the empty window | **hypothesis** (strong, but a design inference) |
| `reserved[3]` is a live count | **source/model contract** in the candidate, **not a live field** in e856 |

## 1. Which table reports `used=64 cap=64`

| Candidate table | Slots | What it would report | Why it is not this line |
|---|---|---|---|
| `SurfaceShare e_[64]` | 64 entries per **device** | `reason=1 used=usedCount_ cap=64` | Matches exactly. `usedCount_` counts **live + revoked-but-unreleased** entries. |
| `SurfaceReady` version table | `kSrSlots=64` | `op=arm`/Busy, `reserved[3]=kSrSlots` | Different op and field; no ARM refusal exists in this round. |
| `BoTable` (per client) | `kMaxBos=4096` | `reason=3 used=liveBos cap=4096` | Reason would be 3 and the cap 4096. |
| plugin `g_ss_bindings[64]` | 64 per process | no wire refusal (returns `-1` locally) | It can refuse before EXPORT, but it emits no `export-refused` line. |

Field meanings on `op=export-refused` (`PhxNativeABI.h`, `reserved[4]` is diagnostic-only, size stays 96 B):

- `reason=1`: no free **share entry** (`kShareMaxEntries`). `used` is `usedCount_` (live + revoked).
- `reason=2`: the target backing already holds `kShareMaxRefs=32`. `used` is that backing's refs.
- `reason=3`: the per-client `BoTable` is full. `used` is `liveBos`, cap `kMaxBos`.
- The status word alone (`2` = `NoResources`) cannot distinguish these; the reserved words do.

`usedCount_` is deliberately not a live count: `invalidate()` marks every entry revoked but keeps it used
until its holders release (`release()` decrements and frees only at `refs == 0`). A table full of live
backings and a table full of stale references look identical in `used` alone.

## 2. Four observable classes — what the receipts prove, and what they do not

Coverage boundaries (all times +0800):

| Channel | Covers |
|---|---|
| registration log (`log show --last 24h --debug`) | boot start `23:20:13.797` → last record `23:28:52.514` |
| p1 real-time stream | `23:28:37.63` → `23:28:52.49` |
| **blind interval** | **`23:28:52.514` → `23:29:10.906` = 18.392 s** |
| p2 real-time stream | `23:29:10.906` → `23:29:19.368` |
| counter snapshots | `23:28:57.96`, `23:29:08.24`, `23:29:10.678`, `23:29:11.964`, `23:29:14.181`, `23:29:18.392` |

| Class | Evidence | Verdict |
|---|---|---|
| **Still active** | `op=export` for surfaces 33, 31, 36, 35 (bo 159, 168, 103, 110) on `conn=51459 epoch=6`. | Proven for those four. No per-entry state is exposed for the other entries. |
| **Holds a reference** | By construction every entry carries the exporter's `SharedRef`; the display pin adds another while scanning. | Every used entry holds a reference. No per-entry ref count is logged, so "how many are pinned" is unknown. |
| **Missing release** | The plugin releases only on a duplicate/losing grant (`phx_ss_release` when `!keep`); `nvmtl_ss_bindings_invalidate_locked()` zeroes the cache on adopt/epoch bump **without** release; the kernel frees at connection close. | Possible in principle, but **not proven** here: the only post-gate epoch change was the `on-capable` bump at `23:28:39.063`, before any export. No epoch bump is observed after the exports. |
| **Unrecognizable** | Everything created in the 18.392 s blind interval, and every entry whose (surface, connection, epoch) was not logged. | The aggregate `used=64` is the only evidence. **This is the decisive unknown.** |

Only **4** exports are logged in this boot before `23:28:52.514`, yet `used=64` at `23:29:18.828`. The
difference is not observed: the 18.392 s blind interval (`23:28:52.514 → 23:29:10.906`) contains Stage A2
(`23:28:57.96 → 23:29:08.24`, +104 completed CPU copies), so this run's traffic is a plausible contributor,
but the receipts neither count the entries created there nor attribute them to this process, to WindowServer,
or to another client. The previous boot corroborates saturation under normal WindowServer use: **61 distinct
exported surfaces, 190 export events, 141 refusals, 12 of them `reason=1 used=64` between `21:50:15` and
`21:50:33`**, ~10 min after boot, and the table never drained for the rest of the WindowServer lifetime. That
is a separate boot's observation, used as context, not as proof about this run.

## 3. WindowServer 204 / conn 51459 / epoch 6 / surface 170

- Adopts logged for pid 204: `conn=58131 reg=1 epoch=1 capable=0`, `conn=58435 reg=2 epoch=3`,
  `conn=51459 reg=3 epoch=5` (`23:20:13`).
- `on-capable` on `conn=51459` at `23:28:39.063` moves the lifetime to `epoch=6`; all exports and the
  refusal carry `epoch=6`.
- `surface=170` is a **new** surface at `23:29:18.828`; its export is refused with `reason=1 used=64
  cap=64`. It is the **only** refusal captured in this round.

## 4. A→B bookkeeping, fallback, and the head-0 "no progress"

Bookkeeping is correct: `p2-gate0` = `surfshare=1 flip=0 zc=0`; after the two enables, `p2-transition` =
`surfshare=1 flip=1 zc=1`; both holds through `p2-after`. The HOME counter `phxfb_zc_home_request` going
`1 → 0` between `p2-gate0` and `p2-transition` is **not** a counter regression: it is the last published
HOME **request id** (a state word), republished on the gate change.

Measured window (`p2-before` → `p2-after`, 4.21 s):

| Counter | Delta |
|---|---|
| `nvaccel_iop_copy_h0` | 0 |
| `nvaccel_iop_copy_h0_us_sum` | 0 |
| `nvaccel_iop_flips` | 0 |
| `nvaccel_iop_ok_h0` | 0 |
| `nvaccel_iop_empty / copy_skip / fail` | **not sampled by the frozen runbook** (cannot distinguish no-submit from skip/incomplete) |
| `phxfb_zc_flips / presented / lease_acquired / fallbacks` | 0 / 0 / 0 / 0 |
| `phxfb_vbl_n` | +506 (~120/s) |

Keep the two spans separate: **+506** is `p2-before → p2-after` (the measured window); **+925** is the wider
`p2-gate0 → p2-after` span. The +925 figure never described the stable window.

`zc_fallbacks=0` proves `zcFlip` was never entered. Flat copy/ok counters prove no transaction **completed**
a copy or a flip. They do not prove that no transaction was submitted: the snapshot set has no
`empty`/`copy_skip`/`fail` taxonomy, so "no submit", "kept the previous frame" and "submitted but incomplete"
remain indistinguishable here. The display was scanning (vbl rising); what the workload did inside the window
is inferred from its one-shot launch shape, not read from a completion counter. Stage A2 did see the launch
burst because its 10 s window started at launch (+104 copies); Stage B waits `1 s + SETTLE_SECS=2 s` before
the measured window, so a still window has no new content to submit. `launch_still` also runs the workload with
`NVMTL_PHX_SURFSHARE=0`, so the workload is not a sharing source in either stage.

Causality, stated precisely:

1. **Window-wide**: the window is empty because no display transaction completed inside it. The runbook's
   hard error (`flips==0 AND copy_h0==0`) is therefore a **measurement-design failure**, not a product
   failure.
2. **First refusal**: the captured refusal is 0.436 s **after** `p2-after`; it cannot explain the flat
   window. It is the first *observed* refusal, and it is downstream of the first post-window transaction
   (the capture/teardown path), not upstream of the counters.
3. **Capacity condition after the window**: the first observed refusal at `23:29:18.828` reports `used=64
   cap=64`; it is consistent with the table being full when the window ended, but it was captured 0.436 s
   after the window and does not prove the occupancy during it. *If* a new surface had been requested inside
   the window while the table was full, the defined fallback is the CPU copy path
   (`performTransaction` → `nvAccelIopFlip` false → `nvSurfWaitReady`/copy), which is what Stage A measured.
   Saturation is a legitimate full-load state, but the receipts do not show how many of the 64 entries are
   live; that is a diagnostic question for the next package, not a conclusion of this note.

Latch/HOME release ordering is already correct and unchanged: `zcReleasePin` is only called after a
confirmed latch or a confirmed HOME (`phxfb_zc_lease_released` is defined as exactly that), and a
refused/unknown lease is retained. No behavioral change is made here.

## 5. Observation gaps (verifiable, and why they matter)

1. **Blind interval 18.392 s** between the registration capture and the p2 stream — exactly where the table
   went from 4 to 64. The decisive interval has no evidence.
2. **No per-entry liveness**: only aggregate `used`. A full-of-live table and a full-of-revoked table are
   indistinguishable, so "still active / holds a reference" cannot be separated from "missing release".
3. **No transaction taxonomy in the snapshots**: `nvaccel_iop_empty` (no-plane transactions) and
   `nvaccel_iop_copy_skip` (transaction kept the previous frame) exist and are registered but the runbook
   does not snapshot them. "No transaction" vs "transaction that changed nothing" is therefore inferred,
   not read.
4. **Log starts after the workload**: the p2 stream begins ~1.3 s after `launch_still` (and `1 s + 2 s`
   before the window), so any startup export/refusal is outside coverage.
5. **One-shot workload**: a static still cannot be relied on to produce a transaction in an arbitrary
   later window; the assertion needs either a launch-anchored window or a continuously animating workload.

## 6. Minimal offline diagnostic candidate (implemented, isolated)

No product behavior changes. Counts only; ABI size and layout unchanged.

1. `SurfaceShare::exportBacking(..., uint32_t *liveOut = nullptr)` reports, for a `reason=1` refusal, how
   many of the used entries are **live** (not revoked). `used - live` is the revoked-but-unreleased backlog.
   It is 0 for reason 2 and on success. (`core/mm/surface_share.h/.cpp`)
2. `PhxSurfaceShare.cpp` returns that count in `reserved[3]` on `EXPORT NoResources reason=1`; the ABI
   contract in `PhxNativeABI.h` documents it (input still must be 0, output is refusal-only).
3. The kernel grants `PHXN_HELLO_F_LIVEDIAG` (bit 10) **only together with a SURFSHARE grant from the same
   reply**. An old kernel rejects the unknown want bit, so the client retries once on the same connection with
   the legacy flags and keeps selector 23; the old reply has the bit clear. The plugin prints
   `live=… livecap=1|0`; `phx_capacity_diag.py` treats liveness as KNOWN only when `reason=1`, `cap>0`,
   `used`/`live` are numeric **and** `livecap=1`. `live=0` without the grant (including a synthetic field
   inserted into an e856 line) stays **unknown** and is never read as "zero live".
4. Refusals use a **dedicated lifetime-keyed channel** (`connection, epoch`) with a small bound
   (4 lifetimes × 8 lines), independent of the 64 per-surface buckets. A refusal for a surface that never
   got a bucket can no longer be hidden by a full surface-bucket table. This is defense in depth; the e856
   gap itself is gap 1/4, not bucket starvation.

Not changed: the frozen e856 package and runbook, the ABI struct (`sizeof == 96`), export/release behavior,
the DCN latch/HOME release ordering, and any gate/NVRAM state.

## 6a. Stage-2 package (separate, offline; not part of e856)

`tools/build_e856_stage2_frameflow.py` copies the FROZEN-verified e856 package, overlays one continuous
animated workload (`ws_anim_scaled`), one continuous log across A2 → B → HOME, per-window `phx_frameflow.py`
verdicts, bound WS verdict wrappers, and `phx_capacity_diag.py`. It does not modify e856. The measured
requirements it adds:

- frames must come from one pid, strictly increasing frame numbers, at least two marker positions, and both
  halves of the window (a still, edge-only or foreign-pid receipt is rejected);
- every required counter must be present on both sides (an absent field is not zero);
- the stable window must be copy-free with a completed head-0 transaction; copy windows must have
  `flips==0`/`presented==0`;
- a WS verdict is accepted only in a wrapper naming this window and this WindowServer pid with that window's
  exact wall bounds, so the e856 A-segment verdict cannot authorize B;
- the HOME measured window starts **after** the disable proof and the advanced HOME request; the pre-disable
  transition sample is recorded separately, so a legitimate transition flip is not part of the HOME verdict;
- the HOME frame/WS window is exactly the copy tool's **actual counted interval**: it starts after every
  baseline counter read and ends before the first final counter read, and the tool prints both wall and
  monotonic bounds. The two coherent `request+generation` proofs bracket all reads, nothing is measured after
  the count (no post-window nap), and the runbook refuses an interval outside ~2 s or a late post-window
  snapshot;
- capacity liveness stays `unknown` unless the kernel granted LIVEDIAG on that connection;
- A2 is verified **before stage B opens any gate**, B is verified **before `SHARED_CLAIM_OK`**, and HOME is verified
  while its workload and continuous log are still live; a negative therefore fails at its earliest verifiable site,
  and a B failure still takes the explicit disable/HOME recovery route;
- publish evidence is bounded at **32 lines per (surface, connection, epoch)**; the plugin emits one
  `op=evidence-budget state=exhausted` marker on first exhaustion, and the runbook reports that as
  `WS_BUDGET … UNKNOWN` rather than a hardware failure or a pass. Because a sustained 30 fps producer spends those
  32 lines in ~0.35 s (measured: zero complete groups in every A2/B/HOME window), the package also carries opt-in
  time sampling (`NVMTL_PHX_SS_SAMPLE_MS`, default off, one complete same-seq ARM/READY/COMPOSITE group per interval,
  bounded per rolling one-hour window by what the interval can spend — 1 s -> 10,803 lines). At 30 fps with real stage
  waits, sampling yields 4/4/4 complete groups (1 surface) and 10/11/12 (3 rotating surfaces) with 243 total lines
  and no marker; a simulated 200 s run at 1 s records 600 lines with no marker (the old 256-line lifetime cap stopped
  at ~85 s). See `docs/STAGE2-FRAMEFLOW-REPORT.md` and `stage2/measure_evidence_budget.cpp`.
- the sampling value must reach the running plugin through `/Library/GPUBundles/nvmtl/nvrm610.conf`, not launchd:
  `src/nmplugin/NVMTLObjects.m` clears inherited `NVMTL_*` and loads them from that file. The package patches the
  frozen stager so `NVMTL_PHX_SURFSHARE=1` and `NVMTL_PHX_SS_SAMPLE_MS=1000` are written in the same
  inode-preserving write (recover restores the original bytes). The runbook reads the conf and additionally requires
  complete same-seq groups from the measured WindowServer pid at the configured ~1 s period in the continuous log.

## 7. Tests run (offline, ASan/UBSan where the target uses it)

```
build/core/test_surface_share                      OK   (new live-vs-revoked refusal case)
build/core/test_surface_ready                      OK
build/core/test_surface_binding                    OK
build/core/test_v2_abi_parity                      OK
build/core/test_lock_order                         OK
build/tests/test_nvmtl_publish                     PASS (incl. live= cases, refusal-under-full-buckets,
                                                        evidence-budget marker, time-sampled complete groups)
build/tests/test_surf_share_two_phase              PASS
build/tests/test_phx_surf_provider                 PASS (all provider seam tests)
build/tests/test_surf_share_renegotiate            PASS
build/tests/test_surf_share_client                 PASS
build/phx_evidence_test                            93 passed, 0 failed
tests/test_phx_surface_accept.py                   OK
tests/test_phx_marker_replay.py                    OK
make kext-v2-bundle (MacKernelSDK)                 audit-kext-bundle OK
```

## 8. Proposed next-round runbook deltas (not applied; frozen package preserved)

These are the changes that would make the next receipt sufficient. They belong to a **new** package, not
to e856:

1. Start the real-time log **before** `launch_still`, and keep one stream across A2 → B (no blind interval).
2. Anchor the Stage-B window at launch, or use a continuously animating workload, or drive a guaranteed
   transaction inside the window.
3. Snapshot `nvaccel_iop_empty`, `nvaccel_iop_copy_skip`, `nvaccel_iop_fail`, and a transaction total, so
   "no transaction" is read rather than inferred.
4. Log `live=`/`used=` on refusals (done in this candidate) and record the table occupancy at stage
   boundaries so saturation from the same run is visible.
5. Treat "table full" as an expected full-load state with an explicit fallback assertion, not as a Stage-B
   failure by itself.
