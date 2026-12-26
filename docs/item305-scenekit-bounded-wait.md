# Item 305 — SceneKit 1x probe bounded wait, callback lifetime & timeout abort (offline)

- **Status:** strictly offline audit + bounded source fix + isolated CPU-only mock tests + docs. No
  Metal device, no GPU, no live probe binary execution (not even an offline guard run of the probe),
  no host state read/write, no driver build/sign/install, no deployment, no reboot, no gate default
  change, and no hardware claim.
- **Base:** `origin/main` = `3a7cdda845e429e7e3ce4d15bb7c84697c0d566f` (PR #260 / Item 302 merge;
  Items 291–302 preserved). Worktree branch `AgnoyZ/item305-native-metal` at base.
- **Frozen invariants kept:** default-OFF native gates and exact-`"1"` selectors untouched; 4x MSAA
  stays fail-closed (`0x400` no-resolve / `0x800` resolve); the 37 capture diagnostic bits and 13 G2
  fallback buckets are unchanged; `kKextBuild=36`; Wave32 compute interlock untouched. No driver,
  runtime, Makefile or CI file was modified.
- **Scope files:** `tools/metal_realapp_scenekit_probe.m` (only existing file changed),
  `tests/test_item305_scenekit_wait_mock.m` (new CPU-only mock test source),
  `tests/test_item305_scenekit_bounded_wait.py` (new offline contract/mock runner), and this doc.

## 1. Gap audit

At base, `tools/metal_realapp_scenekit_probe.m --live` called `scn_snapshot_ok()` synchronously on
the main thread for both `SCNAntialiasingModeNone` (1x) and `SCNAntialiasingModeMultisampling4X`:
it assigned `renderer.scene`, then called `[renderer snapshotAtTime:withSize:antialiasingMode:]` with
no probe-level bound. Item 297 documented this probe as "Out of scope" because it is the separate
SceneKit/pixel-evidence workstream; Item 305 closes that gap for the SceneKit 1x snapshot path while
preserving the 4x MSAA fail-closed policy (`0x400`/`0x800`).

| Path at base | Blocking wait | Bound | Item 305 result |
|---|---|---|---|
| `tools/metal_realapp_scenekit_probe.m` `--live` snapshot loop | synchronous `[SCNRenderer snapshotAtTime:...]` | none | **fixed:** background worker + `--timeout-ms` bounded `dispatch_semaphore_wait`, abandoned job, exit code 5 abort before further submissions/readbacks |
| Offline modes (`--help`, `--dry-run`, `--self-test`, `--validate-source`) | none | `gpu_calls=0` | unchanged, still never create a Metal device or SceneKit renderer; dry-run adds one timeout plan line |
| `--live` without `--i-understand-live-gpu` | none | exits 3, `gpu_calls=0` | unchanged; refusal remains before `run_live()` |
| 4x MSAA (`SCNAntialiasingModeMultisampling4X`) | bounded snapshot wait | fail-closed policy | unchanged `0x400`/`0x800` classification and live/existing mode accounting; a hang now times out instead of blocking forever |

## 2. Bounded wait and callback lifetime contract

- **CLI:** `--timeout-ms <N>` (space or `=` form, repeatable, last valid value wins) bounds every
  `--live` snapshot wait. The strict decimal parser accepts only `1..10000`, default `2000` ms.
  `0`, `>10000`, signs, whitespace, suffixes, overflow, empty and missing values exit `2` during CLI
  parsing before any Metal/SceneKit call, with usage printed and no `MODE=live` output. `--dry-run`
  additively reports `plan: timeout_ms=<N> timeout_max_ms=10000 timeout_fail_closed=1`.
- **Retained job:** `SCNPSnapshotJob` holds the renderer, scene, mode, time, size, result image,
  status flags, `abandoned` marker and `callback_runs`. The background worker block strongly
  captures the job, so renderer/scene/image stay alive for the full callback lifetime even after
  the caller scope or `@autoreleasepool` exits.
- **Bounded wait:** the snapshot runs on a global background queue inside an `@autoreleasepool`.
  The worker sets `renderer.scene`, calls `snapshotAtTime:withSize:antialiasingMode:` inside
  `@try`/`@catch (NSException *)`, performs the non-empty `TIFFRepresentation` check, then stores
  results under `@synchronized (job)` only when `!job->abandoned`, and finally signals the
  semaphore. The waiter uses `scn_wait_semaphore_bounded()` with
  `dispatch_time(DISPATCH_TIME_NOW, timeout_ms * NSEC_PER_MSEC)` and
  `dispatch_semaphore_wait(sem, deadline)`. The unbounded synchronous `scn_snapshot_ok()` helper is
  removed.
- **Timeout / late callback:** on expiry the waiter marks `job->abandoned = 1` under
  `@synchronized (job)`, returns `SCNP_SNAPSHOT_TIMEOUT`, and exposes no pixels/image to the caller.
  A late worker callback sees the abandoned marker, drops its image/result, and releases the
  retained job objects only after it returns; caller stack outputs are never touched after timeout.
- **Abort before further submissions/readbacks:** a 1x timeout prints
  `snapshot 1x: FAIL error=snapshot_timeout ... state=timeout` and breaks immediately before the
  4x snapshot submission and before the frame-0 PNG readback/write. A 4x timeout prints
  `snapshot 4x: FAIL error=snapshot_timeout ... state=timeout` and breaks before the next frame.
  The loop is guarded by `f < runs && !timed_out`. The final summary is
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

## 3. Dedicated CPU-only mock tests

`tests/test_item305_scenekit_wait_mock.m` compiles the probe translation unit with its program
`main` renamed (`scnp_probe_program_main_disabled`) and never calls the probe main, `--live`,
`MTLCreateSystemDefaultDevice()`, `SCNRenderer` or any GPU API. It uses `SCNOSMockRenderer` and
`SCNOSMockImage` mocks to exercise the real parser, bounded-semaphore helper and
`scn_snapshot_bounded()` state machine:

- strict parser boundaries (`1`, `2000`, `10000` accepted; `0`, `10001`, signs, suffix, space,
  empty, NULL, overflow rejected);
- bounded semaphore wait signaled/timeout/invalid bounds, with timeout returning promptly;
- invalid timeout bounds fail closed before any worker submission (mock call count stays zero);
- success path returns a non-empty image; nil image and empty TIFF representation fail closed;
  a mock SceneKit exception is contained on the worker and reported as failure;
- hang case: a 1 ms timeout returns `SCNP_SNAPSHOT_TIMEOUT` promptly with no pixels/image, the
  retained job keeps the mock renderer alive after the caller scope exits while the worker is
  stuck, then the late callback completes and releases it without writing caller outputs;
- a fresh bounded snapshot still succeeds after a timed-out one; `gpu_calls=0` throughout.

`tests/test_item305_scenekit_bounded_wait.py` pins the source contract, abort ordering, frozen
invariants and docs. It compiles the probe binary **without executing it** (not even offline guard
modes) and compiles/runs the mock test with ASan/UBSan (`-fsanitize=address,undefined`,
`mode=cpu-only`). This is a CPU-only test result, not a hardware or live acceptance claim.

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
- ObjC/SceneKit cannot forcibly cancel a worker thread stuck inside SceneKit. On timeout the probe
  abandons the job, drops any late result, stops all further submissions/readbacks, prints the
  fail-closed timeout summary and terminates with exit code 5; the late worker may finish during
  process teardown. An external wall-clock watchdog remains recommended for any future
  owner-approved live run.
- Device/renderer creation and scene construction are setup calls before the bounded snapshot
  wait; they are not timeout-bound here (same limitation class as Item 297). `--snapshot-out` PNG
  writes happen only after a bounded 1x snapshot succeeds.
