# Item 297 — native-render G2 Metal probe bounded timeout / fail-closed termination (offline)

- **Status:** strictly offline audit + bounded source fix + CPU-only tests only. No Metal/GPU call,
  no live probe, no host state read/write, no driver build/sign/install, no deployment, no reboot,
  no gate default change, no hardware claim.
- **Base:** `origin/main` = `eb51b23b44aacf2ca6ac13f2d888118fd1bff946` (PR #257 / Item 296 merge;
  Items 291–296 preserved). Worktree branch `AgnoyZ/item297-g2-probe-timeout` at base.
- **Frozen invariants kept:** `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain exact-`"1"` default-OFF; `NVMTL_AIR_COMPILER_FC` stays
  default-ON with exact `FC=0` kill-switch; 4x MSAA stays fail-closed (`0x400`/`0x800`); the 37
  capture diagnostic bits and 13 G2 fallback buckets are unchanged; `kKextBuild=36`; Wave32 compute
  interlock untouched. No SceneKit texture, barycentric, binding-diagnostic, runtime or driver source
  was modified.

## 1. Timeout-gap audit (Item 289/290 and repository probes)

- Item 289's native live-acceptance plan (§2.1 and §8.7) documented the gap: **"No internal timeout:
  `commit_and_wait()` calls `[cb waitUntilCompleted]` unstoppably. Any live run must be wrapped in an
  external 30 s wall-clock watchdog."** Item 290's Phase A report retained the same external-watchdog
  requirement for the candidate probe. That gap was still present at this item's base.

| Probe path | Blocking wait at base | Existing bound | Audit result |
|---|---|---|---|
| `tools/metal_native_render_g2_probe.m` | `commit_and_wait()` -> `[cb waitUntilCompleted]` (23 call sites, 25 nominal GPU calls) | none | **Real gap — fixed here (fail-closed exit 5, default 2000 ms, max 10000 ms)** |
| `tools/native_render_g2_probe.c` | `nvmtl_phxn_c_wait_seq()` in `run_single_live_scene()` | `--timeout-ms` default 2000 ms, range 1..10000, `NVMTL_G2_PROBE_EXIT_SUBMIT_WAIT` on timeout; the suite breaks on any nonzero scene result | **Already bounded — no change needed** |
| `tools/metal_realapp_scenekit_probe.m` | synchronous `SCNRenderer snapshotAtTime:` | none at probe level | Out of scope (SceneKit workstream; not the Item 289/290 G2 probe gap; untouched) |

- Offline modes (`--help`, `--dry-run`, `--self-test`, `--validate-source`) never create a Metal
  device and never reach `commit_and_wait()`. `--live` without `--i-understand-live-gpu` still exits 3
  with `gpu_calls=0` before `live_main()`.

## 2. Fail-closed bounded timeout / termination contract

- **CLI:** `--timeout-ms <N>` (space or `=` form, repeatable, last valid value wins) sets the
  per-command-buffer `--live` completion bound; strict decimal parser accepts only `1..10000`,
  default `2000` ms. `0`, `>10000`, signs, whitespace, suffixes, overflow, empty and missing values
  exit `2` during CLI parsing before any Metal entry point, with usage printed and no `MODE=live`
  output. `--dry-run` additively reports `plan: timeout_ms=<N> timeout_max_ms=10000 timeout_fail_closed=1`.
- **Bounded wait:** `commit_and_wait()` attaches an `addCompletedHandler:` block that signals a
  dispatch semaphore, commits, and waits with
  `dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, N * NSEC_PER_MSEC))`. The unbounded
  `[cb waitUntilCompleted]` call is removed. Invalid/zero/oversized bounds fail closed as timeout.
- **Timeout behavior:** on expiry the probe sets `g_probe_timed_out = 1`, prints
  `scene <name>: FAIL error=command_buffer_timeout timeout_ms=<N> elapsed_ms=<ms> gpu_calls=1 state=timeout`
  and returns `PROBE_EXIT_TIMEOUT` (`5`). All 24 `commit_and_wait()` call sites propagate the code
  (the R8/RG8 scene's two previously collapsed-to-4 calls were corrected). `live_main()` skips every
  remaining scene and readback, then prints
  `metal_native_render_g2_probe: FAIL state=timeout timeout_ms=<N> elapsed_ms=<ms> gpu_calls=<n> remaining_scenes_skipped=1`
  and exits `5`. No pixel-verification call consumes an uncompleted target.
- **CPU-only self-test:** `--self-test` now also checks the strict timeout parser (valid/invalid
  boundaries) and exercises `probe_wait_semaphore_bounded()` with a signaled semaphore, a 1 ms
  timeout (must return timeout without blocking; measured under 5 s), and invalid bounds/NULL
  (must fail closed), with zero Metal calls.
- **Unchanged:** offline/dry-run/self-test/validate-source behavior, default-off runtime gates,
  live acknowledgement gate, scene filters, exit codes 0–4, and every runtime/driver file.
- **Exit codes:** `5` is added for the live command-buffer timeout only; all existing codes are
  unchanged.

## 3. Source paths

- `tools/metal_native_render_g2_probe.m` — `--timeout-ms` parser/usage, bounded semaphore wait,
  timeout abort and exit 5, self-test coverage.
- `tests/test_metal_native_render_g2_probe.py` — source contract (no `waitUntilCompleted`, bounded
  wait tokens), offline timeout-option bounds/usage tests, dry-run default bound.
- `tests/test_item297_g2_probe_timeout.py` — source/invariant/wiring contract.
- `docs/NATIVE-RENDER-G2-METAL-OPTIN.md` — CLI/exit-code update for `--timeout-ms` and exit 5.
- `Makefile`, `tools/nullarc_offline_ci.py` — `test-item297-g2-probe-timeout` wiring.
- `docs/item297-g2-probe-timeout.md` — this record.

## 4. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 make -j2 test-metal-native-render-g2-probe
nice -n 15 make -j2 test-item297-g2-probe-timeout
nice -n 15 python3 -B tests/test_item297_g2_probe_timeout.py
nice -n 15 python3 -B tests/test_metal_native_render_g2_probe.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Coverage: source contract and zero-warning compile; default 2000 ms dry-run bound; valid space/`=`
values accepted in offline modes; invalid/missing/empty timeout values exit 2 before Metal;
`--live` without acknowledgement still exits 3 with `gpu_calls=0`; CPU-only parser and bounded
semaphore timeout/signal/invalid-bound self-test checks; frozen gate/invariant scan; docs, Makefile
and offline-CI wiring. All offline checks never invoke `--live --i-understand-live-gpu`.

## 5. Remaining / not claimed

- No live GPU run, hardware probe, live-state read/write, deployment or reboot was performed. This
  item makes no native-render acceptance claim and does not change any runtime gate default.
- The internal bound is defense-in-depth; an external wall-clock watchdog remains recommended for
  any future owner-approved live run. The probe's setup/library-creation calls are not timeout-bound.
- The other probes listed in §1 are unchanged: `native_render_g2_probe` was already bounded, and the
  SceneKit probe belongs to the separate SceneKit/pixel-evidence workstream.
