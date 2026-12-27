# Item 334 — Native 3G sync: completion tracking, fences and resource retirement (offline)

- **Status:** CPU-only source + injected-event tests + real-module link/dependency audit + documentation.
  No real ioctl, no GPU command, no Metal/Vulkan/IOKit device, no live-state read/write, no build/sign/install,
  no deployment/reboot, no hardware acceptance claim. This is **not production capability** and **not full driver
  compliance**: it verifies the 3G completion/notification state machine and the G2 adapter against injected
  events only. No full repository CI was run.
- **Baseline:** `origin/main` = `b8d39dee768e75bb45f7cc825fde494e5d96be64` (PR #282 merge, includes Item 326).
- **Branch:** `AgnoyZ/item334-native-sync` (independent branch from origin/main; PR opens to `main`).
- **Scope:** implement stage 3G under `src/native/sync/` only:
  - submission completion tracking located by non-zero `uint64_t` queue id + per-queue increasing `uint64_t` seq;
  - per-submission completion fences and queue progress notifications;
  - resource retirement notifications to 3E with non-zero generation-bearing `uint64_t` handles;
  - plan retirement notifications to 3F with opaque non-zero `uint64_t` plan handles;
  - existing G2 submit interface (`nvmtl_vk_native_render_g2_commit_ex2`, `nvmtl_drv_complete_fn`,
    `nvmtl_pm4_status`) and completion-event/fault (`nvmtl_cb_fault`) adaptation.
- **Not changed:** existing `src/nmplugin/*` files, `Makefile`, `tools/nullarc_offline_ci.py`, CI registration,
  gates, `kKextBuild=36`, the Wave32 interlock, other task directories, or default paths. Only new files with the
  Item 334 prefixes below were added.

## 1. Review of existing implementations and stage 3A–3C contracts

Before adding new code, the existing native sync/completion foundations and stage 3A–3C contracts were reviewed
and reused rather than duplicated:

| Existing contract | Location | Reuse in 3G |
|---|---|---|
| Native timeline/fence/PM4 sync engine | `src/nmplugin/nvmtl_native_sync.h/.c` | Audited for monotonic event values, queue binding, deadlock/cycle fail-closed behavior. Not modified or wrapped; 3G tracks host completion state and does not emit PM4. |
| First-failure / exactly-once command-buffer state machine | `src/nmplugin/nvmtl_completion.h` | `nvmtl_cb_fault` (NONE/ENCODING/SUBMIT/WAIT/LOST/PUBLISH/EVENT/TIMEOUT/PAGE_FAULT) and `nvmtl_cb_fault_from_metal_error()` are reused directly by the G2 adapter. The new tracker guarantees one terminal callback and first-terminal-wins semantics without replacing this file. |
| Existing G2 backend/pipeline contracts | Stage 3A `src/nmplugin/nvmtl_g2_backend_ops.h`, `nvmtl_g2_pipeline_shape.h` (docs/item304) | Audited as the submit-side shape boundary; 3G starts after backend commit and does not reshape/emit G2 pipelines. |
| G2 runtime adapter | Stage 3B `src/nmplugin/nvmtl_g2_runtime_adapter.h/.c` (docs/item309) | Audited normalization/committed-shape boundary; unchanged. |
| G2 preflight + draw/pass wiring | Stage 3C `src/nmplugin/nvmtl_native_render_g2_runtime.c` (docs/item315) | Audited submit call `nvmtl_g2_runtime_encode_and_submit()` -> `nvmtl_vk_native_render_g2_commit(_ex/_ex2)`. Its 0/-1 fallback contract and `nvmtl_drv_complete_fn(user, seqno, nvmtl_pm4_status)` completion callback shape are adapted by 3G. |
| Existing async/event runtime | `src/nmplugin/nvmtl_native_async.h/.c` | Audited retirement callback ordering and event signal-on-success behavior. Stage 3G does not call the runtime; injected host events stand in for it. |

Because 3D (queues), 3E (resources) and 3F (immutable plans) are adjacent layers, 3G owns no queue/resource/plan
tables. It defines typed C callbacks and the unified opaque-identifier boundary:

- **Queue id:** non-zero `uint64_t` supplied by 3D (`nullarc_native_queue_id`). Zero is rejected.
- **Submission:** located by non-zero queue id plus a strictly increasing per-queue `uint64_t` sequence number
  allocated by 3G (`nullarc_native_submission_id`), starting at 1; sequence numbers are never reused.
- **Resource handle:** non-zero `uint64_t` where bits 63..32 hold a non-zero generation and bits 31..0 hold the
  3E index (`nullarc_native_resource_handle_make(index, generation)`). Generation 0 or handle 0 is rejected.
- **Plan handle:** non-zero opaque `uint64_t` owned by 3F (`nullarc_native_plan_handle`); 0 means "no plan".
- No public C++ types or runtime objects cross the boundary; all functions are `extern "C"` C ABI v1.

## 2. Unified 3G C ABI and adjacent-layer integration points

New production files:

- `src/native/sync/nullarc_native_sync.h` — engine C ABI v1, states, reasons, fence/queue/retirement payloads,
  typed callback table and query APIs. Standard headers only (`stddef.h`, `stdint.h`).
- `src/native/sync/nullarc_native_sync.c` — pure C11 implementation. Imports only libc
  (`calloc`, `free`, `memcpy`, `sched_yield`, compiler stack check).
- `src/native/sync/nullarc_native_sync_g2.h/.c` — G2 adapter. Includes only the existing pure data/enum
  contract headers `nvmtl_completion.h` and `nvmtl_native_driver.h` for compatible types; emits no reference to
  driver/Vulkan/RADV/LLVM symbols.

Integration callbacks (all typed, engine-level, one shared `ctx`, never invoked under the engine lock):

| Adjacent layer | Callback in `nullarc_native_sync_ops` | Direction / contract |
|---|---|---|
| 3D queues | `queue_progress(ctx, const nullarc_native_queue_progress *)` | 3G -> 3D. Fired when the contiguous resolved watermark on a queue advances; reports resolved seq, active count, and `all_success` (1 only if every resolved seq SUCCESS). |
| 3E resources | `validate_resource(ctx, handle)` | 3G -> 3E before `submit_begin` accepts a resource list. Non-zero return rejects with `ERR_RESOURCE` and consumes no sequence number. |
| 3E resources | `resource_retire(ctx, handle, const nullarc_native_retirement *)` | 3G -> 3E exactly once per attached handle in request order on any terminal state. Never called on timeout/IN_FLIGHT_UNKNOWN. |
| 3F immutable plans | `validate_plan(ctx, plan_handle)` | 3G -> 3F when a non-zero plan is referenced. Non-zero return rejects with `ERR_PLAN`. |
| 3F immutable plans | `plan_retire(ctx, plan_handle, const nullarc_native_retirement *)` | 3G -> 3F exactly once on terminal state after resource retirements. |

Per-submission callbacks in `nullarc_native_submit_desc`:

- `on_fence(user, const nullarc_native_fence_info *)` — terminal fence completion (SIGNALED / UNSUBMITTED / ERROR)
  exactly once; timeout leaves the fence PENDING/IN_FLIGHT_UNKNOWN with no callback.
- `on_complete(user, const nullarc_native_completion_event *)` — terminal submission outcome exactly once, after
  resource/plan/fence callbacks. Delivery order: resource retirees -> plan retire -> fence -> completion -> queue
  progress. Fence query and submission/queue query APIs also expose pending, in-flight and in-flight-unknown states.

Engine lifecycle: `nullarc_native_sync_config_init`, `nullarc_native_sync_create` (bounded capacities; defaults
256 submissions / 16 resources per submission / 16 queues, hard caps 4096 / 64 / 64), `nullarc_native_sync_destroy`
(terminates unresolved submissions with `NULLARC_NATIVE_REASON_SHUTDOWN` and delivers notifications once).

Submission calls: `submit_begin` (PENDING, allocates seq) -> `submit_commit` (IN_FLIGHT, stores backend seqno) or
`submit_refuse` (UNSUBMITTED). Injected events: `event_success`, `event_failure`, `event_timeout`,
`event_device_lost`, `terminate_submission`, `terminate_queue`, `terminate_all`.

## 3. State semantics and edge cases (distinct outcomes)

| State | Terminal | Meaning | Resource/plan retirement | Fence/completion |
|---|---|---|---|---|
| `PENDING` | no | sequence reserved; backend result not confirmed | held | pending |
| `IN_FLIGHT` | no | backend accepted; awaiting completion | held | pending |
| `IN_FLIGHT_UNKNOWN` | **no** | timeout arrived; GPU may still use resources | **never retired early** | **not signaled**, no callback |
| `SUCCESS` | yes | authoritative success | retire once (`SUCCESS`, reason NONE) | signaled + callback once |
| `UNSUBMITTED` | yes | backend refused/fallback or pending terminated before commit | retire immediately once (`UNSUBMITTED`, reason SUBMIT_REFUSED) | fence `UNSUBMITTED` + callback once |
| `TERMINATED` | yes | failure, device loss, abort, queue destroyed, shutdown | retire once with the terminal reason | fence `ERROR` + callback once |

Key rules:

- **Timeout is not termination.** `event_timeout` only transitions `IN_FLIGHT -> IN_FLIGHT_UNKNOWN`
  (`reason = TIMEOUT`, `timed_out_before_resolution = 1`). No resource retirement, fence signal, completion
  callback or queue progress occurs. A repeated timeout returns `NULLARC_NATIVE_SYNC_DUPLICATE`; a later
  success/failure/device-lost/termination resolves terminal once and carries `timed_out_before_resolution = 1`.
- **Duplicate completion first-terminal-wins.** Any terminal event on a terminal submission (success, failure,
  timeout, refuse, terminate) returns `NULLARC_NATIVE_SYNC_DUPLICATE`, increments duplicate stats, and never fires
  another callback or retires resources again. Backend seqno mismatch (`ERR_SEQ`) leaves state unchanged.
- **Out-of-order completions are independent.** Each submission resolves individually; queue watermark advances
  only across the contiguous terminal prefix (e.g., completing seq 3 then seq 1 advances to 1, then seq 2 jumps
  to 3), tracking whether the prefix was all-success. Per-submission callbacks fire immediately.
- **Failure vs device loss.** `event_failure` normalizes reason NONE to `GPU_ERROR`; allowed terminal reasons are
  `GPU_ERROR`, `DEVICE_LOST`, `ABORTED`, `QUEUE_DESTROYED`, `SHUTDOWN`. `event_device_lost` terminally resolves
  every non-terminal submission: `IN_FLIGHT`/`IN_FLIGHT_UNKNOWN` -> `TERMINATED`/`DEVICE_LOST`, while `PENDING`
  (never submitted) -> `UNSUBMITTED`/`SUBMIT_REFUSED`. Per-submission termination of a PENDING record likewise
  becomes `UNSUBMITTED`, never `TERMINATED`.
- **Callback re-entrancy:** callbacks run outside the spinlock; re-entrant query/submit/complete is covered by
  the C test. A concurrent duplicate-completion test proves exactly one winner/callback.
- **Termination/quiesce note:** device-loss termination is an authoritative terminal event from the device/queue
  owner after it guarantees no further GPU access; timeout alone must never be treated as that event.

## 4. Existing G2 submit and completion event adaptation

`nullarc_native_g2_adapter` (C ABI v1) is configured with an injected commit hook of the exact existing
signature:

```c
int (*commit_ex2)(nvmtl_g2_runtime_capture *cap,
                 void *wait_event, uint64_t wait_value, int wait_satisfied,
                 void *signal_event, uint64_t signal_value,
                 const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                 nvmtl_drv_complete_fn on_complete, void *user);
```

Integration point in a future bridge: assign `nvmtl_vk_native_render_g2_commit_ex2` (or a thin wrapper over
`nvmtl_vk_native_render_g2_commit_ex` / `nvmtl_vk_native_render_g2_commit` passing NULL/0 planes). The adapter
forwards capture, wait/signal event/value/satisfied, planes/count 1:1 and supplies its own
`nvmtl_drv_complete_fn` trampoline.

- `commit_ex2` returns `0`: `submit_commit` marks the record IN_FLIGHT and `nullarc_native_g2_adapter_submit`
  returns `NULLARC_NATIVE_G2_OK`. A backend completion delivered synchronously from inside `commit_ex2` (before
  it returns) is buffered and replayed after commit; asynchronously delivered completion is routed directly.
- `commit_ex2` returns non-zero (fallback/refusal): `submit_refuse` records `UNSUBMITTED`, resources/plan/fence
  callbacks fire once, and the legacy `nvmtl_drv_complete_fn` user callback and completion event signal are
  deliberately suppressed to preserve the existing G2 no-callback-on-fallback contract.
- `nvmtl_drv_complete_fn(user, seqno, NVMTL_PM4_OK)` -> tracker `event_success` (backend seqno stored/correlated).
  Other `nvmtl_pm4_status` values -> `event_failure` with `GPU_ERROR`; the exact original pm4 error status is
  preserved for the legacy user callback.
- Completion event (`signal_event`/`signal_value`) adaptation: the configured `signal_completion_event` hook is
  invoked exactly once **only on SUCCESS**, before the legacy user callback, matching the existing G2
  `status == NVMTL_PM4_OK` signal rule. It is never invoked on timeout, failure, device loss or unsubmitted.
- Fault injection helpers reuse existing fault taxonomy:
  - `nullarc_native_g2_adapter_note_fault(..., nvmtl_cb_fault)`:
    `NONE -> success`, `TIMEOUT -> IN_FLIGHT_UNKNOWN` (no release), `LOST -> TERMINATED/DEVICE_LOST`, other
    faults -> `TERMINATED/GPU_ERROR`.
  - `nullarc_native_g2_adapter_note_metal_error(..., int metal_error_code)` maps through
    `nvmtl_cb_fault_from_metal_error()` (0 = success; 2 = timeout; 11 = device removed/lost; 7 = page fault; ...).
  - `nullarc_native_g2_adapter_note_device_lost()` terminally resolves all tracked submissions with
    `DEVICE_LOST` once each.
- `nullarc_native_g2_adapter_destroy()` resolves any still-tracked adapter submissions with `ABORTED` before
  freeing per-submission trampoline contexts, preventing callbacks into freed memory; sync must outlive adapter.

## 5. Files added (only Item 334 paths)

- `src/native/sync/nullarc_native_sync.h`, `src/native/sync/nullarc_native_sync.c`
- `src/native/sync/nullarc_native_sync_g2.h`, `src/native/sync/nullarc_native_sync_g2.c`
- `tests/test_item334_native_sync.c` — core + adapter injected-event C test suite.
- `tests/test_item334_native_sync_link.c` — separate C ABI consumer linked only against the built dylib.
- `tests/test_item334_native_sync.py` — reproducible source/contract/link/dependency audit + test driver.
- `tests/run_item334_native_sync.sh` — offline runner under `nice -n 15`.
- `tools/item334_native_sync_build_audit.sh` — reproducible build, shared module link and nm/otool/strings audit.
- `docs/item334-native-sync.md` — this record.

No Makefile, offline-CI registry, shared audit tool, existing source or other task directory is modified.

## 6. Tests, real module link and dependency audit

All tests are offline and inject completion/timeout/fault/termination events on the CPU; they are injection tests,
not production capability or hardware evidence.

```sh
nice -n 15 sh tests/run_item334_native_sync.sh
nice -n 15 sh tools/item334_native_sync_build_audit.sh
nice -n 15 cc -std=c11 -Wall -Wextra -Werror -O1 -g \
  -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Isrc/native/sync src/native/sync/nullarc_native_sync.c \
  src/native/sync/nullarc_native_sync_g2.c tests/test_item334_native_sync.c \
  -o /tmp/item334_test -pthread
```

Coverage in `tests/test_item334_native_sync.c` (609 checks, 0 failures expected):

- handle generation/non-zero validation and config/ABI/capacity rejection;
- success lifecycle, delivery order, backend seqno mismatch rejection, duplicate success/failure/timeout/
  refuse/terminate ignored once-per-submission and never re-retire;
- unsubmitted refusal path with immediate retirement and no late completion effect;
- out-of-order completion across queues, contiguous queue watermark reports and all-success flag;
- timeout -> `IN_FLIGHT_UNKNOWN` with zero resource retirement/callbacks, repeated timeout duplicate, late
  success/failure resolving once with `timed_out_before_resolution = 1`;
- GPU failure, device loss on in-flight/unknown vs pending (`UNSUBMITTED`), per-submission/queue/all termination
  and destroy-with-unknown `SHUTDOWN` termination;
- resource validation rejection, duplicate/zero/generation-0 handles, plan validation rejection, table capacity,
  invalid state transitions, not-found/null argument checks;
- re-entrant callback query/submit/complete and concurrent duplicate completion (two pthreads, one callback);
- G2 adapter config/request validation, async success + duplicate backend callback, backend refusal suppression,
  synchronous completion inside `commit_ex2`, timeout via `MTLCommandBufferErrorTimeout`, late completion,
  fault mappings (`PAGE_FAULT`, `DeviceRemoved`, `Internal`, `PageFault`, code 0/NONE), global device loss over
  two in-flight queues, and destroy-time termination of residual adapter submissions.

`tools/item334_native_sync_build_audit.sh` compiles both production translation units with strict
`-std=c11 -Wall -Wextra -Werror`, links `libnullarc_native_sync.dylib` (system libc/compiler runtime only), links
and runs `tests/test_item334_native_sync_link.c` against only that dylib, and audits:

- `otool -L` dependencies are `/usr/lib/*` / `/System/Library/*` only (link consumer additionally rpaths the
  module) and contain no metal2vulkan, Vulkan, Turnip, RADV/radeon, LLVM, translator, IOKit or Metal names;
- `nm -gU` exports are only `_nullarc_native_*` ABI symbols and include the required 24 core/adapter entry points;
- `nm -u` imports resolve only to libc/compiler runtime (`calloc`, `free`, `memcpy`, `bzero`, `sched_yield`,
  stack check) plus intra-module `nullarc_native_*` cross-TU calls for objects; no `dlopen`/`dlsym`, driver,
  Vulkan, LLVM, ioctl or IOKit imports;
- Mach-O string scan contains no forbidden runtime library names.

The Python driver repeats those audits independently on the built artifact, audits the new source tree for
forbidden includes/calls/strings, confirms no existing public/Makefile/CI file references the new module, verifies
only allowed Item 334 paths were added/modified, and runs the C suite under AddressSanitizer + UBSan.

## 7. Limitations / not claimed

- **Injected-event tests only:** no real G2 encode/submit, no `nvmtl_vk_native_render_g2_commit*` execution, no
  driver or runtime is linked or called, no GPU command, ioctl, Metal/Vulkan object or hardware run occurs.
  Passing these tests is not full driver compliance, standalone G2 readiness, or a hardware acceptance claim.
- **Unwired by design:** `src/native/sync/` is not referenced by existing production files, gates, Makefile or
  offline CI registration; 3D/3E/3F queues/resources/plans remain owned by their respective layers and are
  represented here only by typed callbacks/opaque ids. A future integration PR must connect queue/resource/plan
  owners and the real G2 commit path, and then validate on hardware under owner approval.
- Device-loss termination assumes the calling device/queue owner has established that no further GPU access will
  occur; timeout remains explicitly non-terminal/resource-retaining.
- No full repository CI run; only the focused Item 334 suite and build/dependency audit are executed.
- Rollback: remove the added Item 334 files or revert the commit; no production behavior/gate/Makefile/CI file is
  modified.
