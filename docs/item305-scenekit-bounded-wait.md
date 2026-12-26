# Item 305 — SceneKit 1x probe bounded wait, stage admission & timeout abort (offline)

- **Status:** strictly offline audit + bounded source fix + isolated CPU-only gated mock tests + docs.
  No Metal device, no GPU, no live probe binary execution (not even an offline guard run of the
  probe), no host state read/write, no driver build/sign/install, no deployment, no reboot, no gate
  default change, and no hardware claim.
- **Base:** `origin/main` = `3a7cdda845e429e7e3ce4d15bb7c84697c0d566f` (PR #260 / Item 302 merge;
  Items 291–302 preserved). Worktree branch `AgnoyZ/item305-native-metal` at base.
- **Frozen invariants kept:** default-OFF native gates and exact-`"1"` selectors untouched; 4x MSAA
  stays fail-closed (`0x400` no-resolve / `0x800` resolve); the 37 capture diagnostic bits and 13 G2
  fallback buckets are unchanged; `kKextBuild=36`; Wave32 compute interlock untouched. No driver,
  runtime, Makefile or CI file was modified.
- **Scope files:** `tools/metal_realapp_scenekit_probe.m` (only existing file changed),
  `tests/test_item305_scenekit_wait_mock.m` (new CPU-only gated mock test source),
  `tests/test_item305_scenekit_bounded_wait.py` (new offline contract/mock runner), and this doc.

## 1. Gap audit and follow-up correction

At base, `tools/metal_realapp_scenekit_probe.m --live` called `scn_snapshot_ok()` synchronously on
the main thread for both `SCNAntialiasingModeNone` (1x) and `SCNAntialiasingModeMultisampling4X`:
it assigned `renderer.scene`, then called `[renderer snapshotAtTime:withSize:antialiasingMode:]` with
no probe-level bound. Item 297 documented this probe as "Out of scope" because it is the separate
SceneKit/pixel-evidence workstream; Item 305 closes that gap for the SceneKit 1x snapshot path while
preserving the 4x MSAA fail-closed policy (`0x400`/`0x800`).

The first revision (`2180b45`) added a background worker and bounded semaphore wait but checked the
cancellation/`abandoned` flag only at result publication. A queued job could therefore start
SceneKit after the timeout, and a late snapshot could still call `TIFFRepresentation`. This revision
replaces that with one absolute monotonic deadline computed before enqueue, synchronized
cancellation, and stage admission checks before scene assignment, snapshot submission, TIFF
readback and publishing success.

| Path at base | Blocking wait | Bound | Item 305 result |
|---|---|---|---|
| `tools/metal_realapp_scenekit_probe.m` `--live` snapshot loop | synchronous `[SCNRenderer snapshotAtTime:...]` | none | **fixed:** background worker + pre-enqueue absolute monotonic deadline shared with bounded `dispatch_semaphore_wait`; synchronized stage admission/cancellation; exit code 5 abort before further submissions/readbacks |
| Offline modes (`--help`, `--dry-run`, `--self-test`, `--validate-source`) | none | `gpu_calls=0` | unchanged, still never create a Metal device or SceneKit renderer; dry-run adds one timeout plan line |
| `--live` without `--i-understand-live-gpu` | none | exits 3, `gpu_calls=0` | unchanged; refusal remains before `run_live()` |
| 4x MSAA (`SCNAntialiasingModeMultisampling4X`) | bounded snapshot wait | fail-closed policy | unchanged `0x400`/`0x800` classification and live/existing mode accounting; a hang now times out instead of blocking forever |

## 2. Deadline, stage admission and synchronized cancellation contract

- **CLI:** `--timeout-ms <N>` (space or `=` form, repeatable, last valid value wins) bounds every
  `--live` snapshot wait. The strict decimal parser accepts only `1..10000`, default `2000` ms.
  `0`, `>10000`, signs, whitespace, suffixes, overflow, empty and missing values exit `2` during CLI
  parsing before any Metal/SceneKit call, with usage printed and no `MODE=live` output. `--dry-run`
  additively reports `plan: timeout_ms=<N> timeout_max_ms=10000 timeout_fail_closed=1`.
- **One absolute monotonic deadline before enqueue:** `scn_snapshot_bounded_on_queue()` reads
  `scn_now_ns()` (`CLOCK_MONOTONIC` nanoseconds) and computes
  `deadline_ns = scn_deadline_ns_after_ms(start_ns, timeout_ms)` before creating/enqueueing the
  worker job. The same `deadline_ns` is stored in `SCNPSnapshotJob.deadline_ns`, used by every
  worker stage admission check, and passed to `scn_wait_semaphore_until(sem, deadline_ns)` (which
  calls `dispatch_semaphore_wait` with the remaining time). Enqueue/scheduling delay consumes the
  same deadline; the waiter never starts a fresh timeout after enqueue.
- **Retained job and synchronized state:** `SCNPSnapshotJob` holds the renderer, scene, mode, time,
  size, `deadline_ns`, result image, `published`/`ok`/pixels flags, `canceled`, `in_flight_stage`,
  `canceled_in_flight_stage`, `admitted_mask`, `denied_stage` and `callback_runs`. The worker block
  strongly captures the job, so renderer/scene/image stay alive for the full callback lifetime even
  after the caller scope or `@autoreleasepool` exits.
- **Stage admission checks:** `scn_snapshot_worker_run()` admits each stage through
  `scn_snapshot_job_admit()` under `@synchronized (job)`, which fails closed if `canceled` is set or
  `now_ns >= deadline_ns` and records the first `denied_stage`:
  1. `SCNP_STAGE_SCENE_ASSIGN` before `renderer.scene = scene`;
  2. `SCNP_STAGE_SNAPSHOT` before `[renderer snapshotAtTime:...]`;
  3. `SCNP_STAGE_TIFF_READBACK` before `[img TIFFRepresentation]`;
  4. `SCNP_STAGE_PUBLISH` inside `scn_snapshot_job_publish()`, coupled atomically with storing
     success/failure under the same synchronized state transition.
  `scn_snapshot_job_complete_stage()` clears `in_flight_stage` after each admitted blocking stage;
  `scn_snapshot_job_take_result()` consumes the published result (or reports `TIMEOUT` after
  cancellation) under synchronization and clears caller outputs on failure/timeout.
- **Never hold locks across blocking calls:** every `@synchronized (job)` block guards only state
  updates/checks. Scene assignment, `snapshotAtTime:`, `TIFFRepresentation`, semaphore waits and
  `dispatch_semaphore_signal` execute outside the lock; the source contract test scans every
  synchronized job block for those blocking tokens.
- **Synchronized cancellation and already in-flight uncancellable calls:** on timeout the waiter
  calls `scn_snapshot_job_cancel(job)` under synchronization. It sets `canceled`, captures
  `in_flight_stage` into `canceled_in_flight_stage` (preserving the first observed stage) and
  returns that stage. Timeout output explicitly distinguishes the two cases:
  `in_flight=<stage> cancel_scope=none_in_flight` (worker queued or between stages: subsequent
  stage admission denies scene assignment/snapshot/TIFF/publish, giving zero snapshot and zero TIFF)
  versus `in_flight=snapshot cancel_scope=in_flight_uncancellable` (the admitted SceneKit snapshot
  call cannot be revoked while it is already in flight; when it returns late, TIFF admission
  denies readback, giving zero TIFF, and publication drops the result). No caller outputs are
  exposed after timeout.
- **Abort before further submissions/readbacks:** a 1x timeout prints
  `snapshot 1x: FAIL error=snapshot_timeout frame=<f> timeout_ms=<N> elapsed_ms=<ms>
  in_flight=<stage> cancel_scope=<scope> gpu_calls=<n> state=timeout` and breaks immediately before
  the 4x snapshot submission and before the frame-0 PNG readback/write. A 4x timeout prints
  `snapshot 4x: FAIL error=snapshot_timeout ...` and breaks before the next frame. The loop is
  guarded by `f < runs && !timed_out`. The final summary is
  `metal_realapp_scenekit_probe: MODE=live FAIL state=timeout timeout_ms=<N> gpu_calls=<n>
  remaining_snapshots_skipped=1`, flushed, and exits with exit code 5 (fail-closed termination);
  normal `state=done` summary work is skipped. `--snapshot-out` is only written after a bounded,
  successful 1x snapshot, so no snapshot file is produced after a timeout.
- **CPU-only self-test:** `--self-test` also checks the strict timeout parser boundaries and the
  bounded semaphore wait with a signaled semaphore, a 1 ms timeout (must return promptly), and
  invalid bounds/NULL (must fail closed), with zero Metal/SceneKit calls.
- **Unchanged:** offline modes and their `gpu_calls=0` output, the explicit `--live`
  acknowledgement gate (exit 3), `--snapshot-out` live-only rejection (exit 2), `--frames` bounds,
  gate defaults, and 4x MSAA fail-closed classification (`0x400`/`0x800`). Exit codes 0–4 are
  unchanged; `5` is added only for the live snapshot wait timeout.

## 3. Dedicated deterministic CPU-only gated mock tests

`tests/test_item305_scenekit_wait_mock.m` compiles the probe translation unit with its program
`main` renamed (`scnp_probe_program_main_disabled`) and never calls the probe main, `--live`,
`MTLCreateSystemDefaultDevice()`, `SCNRenderer` or any GPU API. It shares production logic
(`scn_snapshot_bounded_on_queue`, `scn_snapshot_worker_run`, `scn_snapshot_job_admit`,
`scn_snapshot_job_cancel`, `scn_snapshot_job_publish`, `scn_snapshot_job_take_result`,
`scn_wait_semaphore_until`, deadline helpers) with `SCNOSMockRenderer`/`SCNOSMockImage` mocks and an
injectable deterministic fake clock (`mock_clock_ns`) instead of duplicating the state machine:

- **delayed start (zero snapshot):** (a) deterministic fake-clock worker with an expired absolute
  deadline admits no `SCNP_STAGE_SCENE_ASSIGN`, producing zero scene assignment, zero snapshot and
  zero TIFF readback, `denied_stage=scene_assign`, no publication and timeout/no output;
  (b) a suspended serial queue gates real production enqueue so the worker is still queued when the
  20 ms timeout fires, then a FIFO sentinel confirms the resumed worker also does zero scene
  assignment, zero snapshot and zero TIFF, reporting `none_in_flight`.
- **Late return (zero TIFF):** the gated mock snapshot advances the fake clock to the exact absolute
  deadline before returning an image; scene assignment and snapshot were admitted, but TIFF
  admission denies readback (zero TIFF), publish is not admitted, `denied_stage=tiff_readback`, no
  result image is published and `take_result` returns timeout with no output. A real-time hung
  in-flight snapshot test additionally reports `in_flight=snapshot` / `in_flight_uncancellable`,
  verifies zero TIFF after the late return, keeps renderer/scene alive after caller scope exit, and
  verifies the retained objects are released (ASan/UBSan).
- **Deadline:** absolute deadline is exactly `now + timeout_ms`; a signaled semaphore succeeds
  before the deadline, a past deadline fails closed even for a signaled semaphore, exact-deadline
  stage admission fails closed (`in_flight_stage` cleared on completion), and later admission on a
  canceled job is refused.
- **Normal success:** deterministic fake-clock worker admits scene assignment, snapshot, TIFF
  readback and publish in order (mock scene/snapshot/TIFF counts each exactly one), publishes the
  image and returns `SCNP_SNAPSHOT_OK`; the production on-queue core success path, nil image, empty
  TIFF, contained exception and post-timeout fresh success cases are also covered.

`tests/test_item305_scenekit_bounded_wait.py` pins the source contract (including deadline-before-
enqueue ordering, worker stage ordering, no blocking calls inside synchronized locks, in-flight
scope tokens, frozen invariants and docs). It compiles the probe binary **without executing it**
(not even offline guard modes) and compiles/runs the mock test with ASan/UBSan
(`-fsanitize=address,undefined`, `mode=cpu-only`). This is a CPU-only test result, not a hardware or
live acceptance claim.

## 4. Offline verification (CPU-only; probe binary not executed)

```sh
nice -n 15 python3 -B tests/test_item305_scenekit_bounded_wait.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

The Python test runs the compile-only probe check and the isolated ASan/UBSan mock test binary. No
probe binary was run, no `--live --i-understand-live-gpu` was invoked, and no GPU/device/live
state was touched. No Makefile, CI or driver edits were made by this item.

## 5. Remaining / not claimed

- No live GPU run, hardware probe, live-state read/write, deployment or reboot was performed; no
  native-render or pixel-evidence acceptance claim is made, and gate defaults are unchanged.
- ObjC/SceneKit cannot forcibly cancel a call already admitted and in flight. Timeout cancellation
  is synchronized with admission: queued or between-stage work performs zero snapshot/TIFF, while
  an already in-flight snapshot is explicitly reported as `in_flight_uncancellable`; its late
  return performs zero TIFF readback, publishes nothing, and the probe stops all further work,
  prints the fail-closed timeout summary and terminates with exit code 5. An external wall-clock
  watchdog remains recommended for any future owner-approved live run.
- Device/renderer creation and scene construction are setup calls before the bounded snapshot
  wait; they are not timeout-bound here (same limitation class as Item 297). `--snapshot-out` PNG
  writes happen only after a bounded 1x snapshot succeeds.
