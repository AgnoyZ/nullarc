# Upstream Issue #63 / #57 / PR #62 Audit & Hardening (Item 210 / P13-E)

Status: offline audit + hardening, 2026-12-21. No live GPU, Metal, Vulkan,
VCN, `sysctl`, `/System`, `/Library`, EFI, NVRAM or codesign action was taken.
Line numbers below are against `origin/main` at `d4665ea` (the pre-hardening
tree); the fix locations name the files as changed by this branch.

Upstream references:

- Issue #63: `luuumi-dev/nullarc#63` (2026-12-20, 8845H / 780M / 2560x1600@120Hz)
- Issue #57: `luuumi-dev/nullarc#57` (2026-12-08, 8845HS / 780M / Tahoe 26.7.3)
- PR #62: `luuumi-dev/nullarc#62` (draft, 2026-12-19)

---

## 1. Issue #63: `res1` / `res2` eviction storm, accounting distortion, fence deadlock

### 1.1 Confirmed hazards in our tree (and root cause)

| # | Hazard | Pre-fix location | Root cause |
|---|--------|------------------|------------|
| 63-A | Census reports `budget 512 MB used 0 MB (measured)` | `src/nmplugin/nvmtl_vk.c:2101-2120` (`nvmtl_vk_vram_budget`), `:2183-2192` (`nvmtl_vk_vram_wall0`) | `VK_EXT_memory_budget` returns a non-zero `heapBudget` with `heapUsage == 0`. The code trusts `measured=1` and `used=0` even while `g_vram_bytes` holds live images. `used` therefore collapses below the bytes our own images already own. |
| 63-B | Pressure target exceeds the physical card (`... target 1292 MB while free 512 MB`) | `src/nmplugin/NVMTLObjects.m:560`; headroom in `src/nmplugin/nvmtl_vk.c:266-273` | `target = NVMTL_VRAM_HEADROOM(1024 MB) + gRes2Margin(256 MB) + want`, never clamped to the card. On a 512 MB card the default 1 GB headroom alone exceeds the card. |
| 63-C | VRAM gate silently disabled on a 512 MB card | `src/nmplugin/nvmtl_vk.c:2182-2188` | `inv = bud/9*10` (568 MB on a 512 MB card); `else if (inv >= card) gate = 0;` turns the wall off entirely instead of clamping the overcommit ceiling to the card. |
| 63-D | One submission can copy 71+ textures | `src/nmplugin/NVMTLObjects.m:439-443` (`nvmtl_res2_pend`), `:445-452` (`nvmtl_res2_batch_end`) | The only cap was `if (gPendN >= 128)`; there is no byte cap. A pressure spike can queue up to 128 textures of arbitrary total size into one `nvmtl_vk_mig_batch_end()` submission. |
| 63-E | Drain claim `waited 16 ms ... and it did not` then reports `0 MB` freed | `src/nmplugin/NVMTLObjects.m:394-419` (`nvmtl_res2_evict`) | `freed` was `after - before` of a budget-derived free counter. The census lags the real graveyard frees, so a successful eviction can report `0 MB`; only `gGraveVram` was logged, never the actually drained bytes. The 16 ms loop was a fixed 1 ms busy poll. |
| 63-F | Unbounded fence wait / watchdog kill between `nvmtl.execution` and `ws_main_thread` | `src/nmplugin/nvmtl_vk.c:9617-9645` (`nvmtl_vk_submit_finish`), `NVMTLEventSync.m:827` (`nvmtlFinishExecution`), `NVMTLObjects.m:7295-7312` (`commitAndWaitUntilSubmitted`), `:7415-7426` (`waitUntilCompleted`/`waitUntilScheduled`) | `give_up_ms = budget_ms * 10` = 50 s in WindowServer, which is longer than the ~40 s userspace watchdog. `nvmtlFinishExecution` set `_executionDone = YES` but did not broadcast `_completionCondition`, so a waiter could sleep through the terminal transition. |
| 63-G | Synchronous pump holds the command-buffer class lock across a blocking submit | `NVMTLEventSync.m:1169-1192` | `nvmtl_pump_buffers_sync` held `@synchronized([NVMTLCommandBuffer class])` while calling `nvmtlAdvancePart` -> `nvmtl_vk_submit_finish`. Any other commit/enqueue/dealloc needing that lock inherited the full fence wait. |
| 63-H | Batch flush waits on a fence while holding `@synchronized(texture)` | `src/nmplugin/NVMTLObjects.m:453-473` (`nvmtl_res2_move` -> `nvmtl_res2_pend` -> `nvmtl_res2_batch_end`) | The texture lock was held across `nvmtl_vk_mig_batch_end`'s submit fence wait, so a thread touching that texture could block behind an unrelated GPU wait. |

### 1.2 `res1` (`nvmtl_purge_reclaim`) audit

`src/nmplugin/NVMTLObjects.m:239-274` walks only `NVMTLTexture` objects and
only those whose purgeable state exactly matches the current pass. Buffers,
state mismatches, `_resRefs` (in-use) textures and `_rstate` CAS losers are
skipped. The reported `purged 0 textures, 0 MB ... 0 in use by a command
buffer` can therefore be truthful: the purged set is empty because every
candidate is ineligible, not because the purge path lost the bytes. This
fork's eligibility is already stricter than upstream (`_resid`, `_surf`,
`_swzView`, `_shareable`, etc. are excluded). We did not relax it (that would
risk bindless/swapchain integrity); the res1 path is unchanged. Its `freed`
value is a true sum of the old allocations handed back by
`nvmtl_vk_image_reback`.

### 1.3 Paths where this fork already differs from upstream / N/A

- The fork has a bounded per-thread res2 pager epoch / graveyard
  (`gRes2Epoch`, `gGraveLock`, `nvmtl_ep_room`) that upstream issue #63 does not
  describe; the PAUSED path (`NVMTLObjects.m:515+`) already refuses to move
  textures while a command buffer from an old epoch is live.
- `NVMTL_NO_RES2_EVICT`, `NVMTL_NO_RES2`, `NVMTL_NO_PURGE_RECLAIM` and the
  per-process `app-profiles.conf` remain the kill switches; none was removed.
- No `radv`/`vk` glue in this repo implements `acd_kext_wait_deadline`; that
  symbol is below the Mesa/winsys boundary. The deadlock fixes here are at the
  nmplugin boundary (bounded waits, clean error propagation, lock ordering).

### 1.4 Fixes implemented

All policy lives in `src/nmplugin/nvmtl_res2_guard.{h,c}`; hooks in
`nvmtl_vk.c` / `NVMTLObjects.m` are small call sites.

- **63-A/B/C accounting** — `nvmtl_res2_guard_account()` sanitises the census:
  a measured `used == 0` (or `used < our_vram_bytes`) is lifted to our tracked
  image bytes and marked `distorted`; a zero/absent budget falls back to the
  driver estimate (`card*7/10`) and is reported unmeasured; budget/used are
  clamped to the card; the overcommit ceiling is `min(budget*10/9, card)` so
  the gate stays meaningful on a 512 MB card; headroom is clamped to
  `card/4`. `nvmtl_vk_pressure_target()` clamps the pressure target to the
  usable ceiling. Hooks: `nvmtl_vk.c` `nvmtl_vk_vram_budget_raw`,
  `nvmtl_vk_vram_budget`, `nvmtl_vk_vram_account`, `nvmtl_vk_vram_wall0`,
  `nvmtl_vk_vram_headroom`, `nvmtl_vk_pressure_target`; `NVMTLObjects.m`
  pressure target.
- **63-D batch bounds** — `NVMTL_RES2_BATCH_MAX_TEX_DEFAULT = 16`,
  `NVMTL_RES2_BATCH_MAX_BYTES_DEFAULT = 32 MiB`, configurable with
  `NVMTL_RES2_BATCH_MAX_TEX` / `NVMTL_RES2_BATCH_MAX_MB` (clamped to 64
  textures / 256 MiB). `nvmtl_res2_pend` flushes before either cap would be
  exceeded; an oversized single texture still gets its own batch, so no
  texture is dropped and bytes are conserved. `nvmtl_res2_move` pre-flushes
  before taking the texture lock (63-H).
- **63-E drain accounting / backoff** — `gGraveVram` and
  `gGraveDrainedVram` are tracked atomically; `nvmtl_res2_reap` adds the exact
  freed VRAM bytes. `nvmtl_res2_evict` now reports
  `max(budget_delta, actually_drained)` and uses a bounded exponential
  backoff (`200 us` doubling to `4 ms`, 16 ms default deadline,
  `NVMTL_RES2_DRAIN_TIMEOUT_US`, capped at 500 ms) instead of a fixed 1 ms
  poll.
- **63-F bounded fence / waiter wakeup** — `nvmtl_res2_wait_policy_resolve`
  caps WindowServer `give_up_ms` at 25 s (below the 40 s watchdog) and each
  `pvkWaitForFences` slice at 2 s. `nvmtlFinishExecution` (both the ObjC and
  native paths) broadcasts `_completionCondition` at the `_executionDone`
  transition, so `waitUntilScheduled` / `waitUntilCompleted` are released with
  the error instead of hanging to the watchdog.
- **63-G lock ordering** — `nvmtl_pump_buffers_sync` now advances command
  buffers outside `@synchronized([NVMTLCommandBuffer class])` and uses the
  existing pump-generation counter to pick up work committed while the lock
  was dropped, matching the async worker's discipline.

---

## 2. Issue #57: `nvlog` stack-guard SIGSEGV

### 2.1 Confirmed hazards in our tree

| # | Hazard | Pre-fix location | Root cause |
|---|--------|------------------|------------|
| 57-A | `nvlog` uses 1152 bytes of caller stack before libc formatting | `src/nmplugin/NVMTLDevice.m:121-132`, buffers at `:123` (`char b[512]`) and `:124` (`char t[640]`) | A 512-byte `vsnprintf` target plus a second 640-byte copy for the repeat suffix. Combined with `vsnprintf`'s own scratch, this can cross the guard page on a constrained worker stack. |
| 57-B | No re-entrancy guard | `src/nmplugin/NVMTLDevice.m:121-132` | If an allocator/error path reached from the emitter calls `nvlog` again, the frame recurses. |
| 57-C | Call chain exposes it to the compositor hot path | `src/nmplugin/nvmtl_vk.c:8317` (`nvmtl_vk_cmd_begin`) -> `:8306-8313` (`nvmtl_cmd_refused` -> `nvlog`) -> `src/nmplugin/NVMTLObjects.m:7452-7458` (`-[NVMTLCommandQueue commandBuffer]`) | Every command-buffer creation failure logs from this chain; upstream crashed when it ran on a worker thread whose stack was already near the guard. |

### 2.2 Fixes implemented

`src/nmplugin/nvmtl_nvlog_safe.h` now holds the compact core:

- 160-byte stack fast path (`NVMTL_NVLOG_STACK_BYTES`); a line that does not
  fit is formatted into a correctly sized `malloc` buffer and freed before
  return. The stack copy is always NUL-terminated.
- The repeat suffix is passed as a `uint64_t` to a tiny inline emitter rather
  than building a second stack string.
- A per-thread `nvmtl_nvlog_busy` re-entrancy guard drops nested emissions.
- `void nvlog(const char *fmt, ...)` in `NVMTLDevice.m` is now
  `{ uint64_t rep; if (nvlog_dropped(fmt,&rep)) return; NVMTL_NVLOG_BODY; }`,
  preserving `NVLOG_SITES` / `NVLOG_VERBATIM` / `NVLOG_EVERY` and the release
  `NullMoth:` / `nvmtl_log_failure` contract (the existing release-logging
  regression test passes unchanged).
- `nvmtl_vk_cmd_begin` itself was already compact; no local buffer change was
  needed. It remains the same function, with only an added guard include in
  the translation unit.

### 2.3 Compiler frame measurements

Measured with `xcrun clang -arch x86_64 -fobjc-arc -O1
-Wframe-larger-than={512,2048,1} ... -c src/nmplugin/NVMTLDevice.m` (which
`#include`s `nvmtl_vk.c` and all nmplugin `.m` files):

| Function | Frame | Limit result |
|----------|-------|--------------|
| `nvlog` (after fix) | **504 bytes** | no warning at `-Wframe-larger-than=512` |
| `nvmtl_vk_cmd_begin` | **184 bytes** | no warning at `-Wframe-larger-than=512` |
| `nvmtl_res2_guard.c` (all functions) | all small | no warning at `-Wframe-larger-than=2048` |
| `nvmtl_vk_cmd_begin_pass_impl` | 2488 bytes | pre-existing warning at 2048; not in the Issue #57 crash chain and not modified |
| `nvmtl_vk_submit_finish` | 2744 bytes | pre-existing (its `uint64_t r[256]` pass-timing block); runs on the unconstrained `nvmtl.execution` dispatch queue, not the constrained worker stack; not part of Issue #57 |

The constrained-stack test (`tests/test_nmplugin_nvlog_stack.c`) spawns eight
pthreads with a 64 KiB stack each and drives short, 255/256-byte boundary,
>8 KiB, concurrent and re-entrant `nvlog` calls under ASan/UBSan. It passes.

---

## 3. PR #62: diagnostic probe only, no policy override

- **NOT adopted:** `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=1` is not enabled
  globally; `NVMTLEventSync.m`'s default sync policy and
  `app-profiles.conf` are untouched.
- **Added:** `tools/phoenix_surface_visibility.m`, an offline-first probe that
  compares a GPU-written BGRA8 IOSurface as seen by a CPU `IOSurfaceLock`
  immediately after `waitUntilScheduled` versus after `waitUntilCompleted`.
  `--help`, `--dry-run` and `--self-test` call no Metal entry point
  (`gpu_calls=0`); `--live` requires `--i-understand-live-gpu` and is never run
  by CI. `tests/test_phoenix_surface_visibility_probe.py` compiles it and runs
  all three offline modes.

---

## 4. Offline verification summary

See the Item 210 worker report / PR description for exact counts. Everything
below is CPU/dry-run only; no live GPU claim is made.
