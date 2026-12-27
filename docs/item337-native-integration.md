# Item 337 — Native Metal cross-module integration (3D + 3E + 3F + 3G)

- **Status:** CPU-only offline C ABI integration and reproducible tests under
  `src/native/integration/` plus item337 tests/tools/documentation. **Not
  production frontend wiring, not GPU execution, not pixel output and not
  hardware acceptance.** No Metal/IOKit/Vulkan/RADV/Turnip/metal2vulkan/LLVM
  runtime is linked, loaded or called; the production `NVMTLDriver.bundle` and
  the default release path are unchanged.
- **Base:** `origin/main` = `550c62a7e0c90b7167ae1b7faddbd9f9e6fc10d6`
  (PR #284 docs/AGENTS/README update, after PR #282 Item 326). Branch:
  `AgnoyZ/item337-native-integration`; independent PR against `main` containing
  only Item 337 increments.
- **Scope:** connect the four real offline layers through one C ABI:
  - 3D `#288` — `8a489d6edc0a70df16f426386d782b485568ec90`
    (`src/native/runtime/`, Item 331);
  - 3E `#289` — `74e0831b42f0f147b41f2323039caf7c594ed910`
    (`src/native/resources/`, Item 332 tree);
  - 3F `#291` — `37a2bbcf74416bb84693960abdab16bcabefe73e`
    (`src/native/plan/`, Item 333 tree);
  - 3G `#285` — `9225fee5a6a71c41bbec18eede951dc5e1f7661e`
    (`src/native/sync/`, Item 334).
- **Only outermost leaves injected:** the existing deterministic offline
  `nvmtl_native_mock_transport` behind the real `nvmtl_native_device` (BO/GPUVA
  transport) and outer completion/timeout/device-loss event calls. The real
  3D/3E/3F/3G implementations, real `nvmtl_native_device`/`nvmtl_native_heap`,
  real 2I compute and 2L render capture modules and 3F capture adapter all run
  unchanged.

## 1. Prerequisite pins, resolution and missing dependency behaviour

The prerequisite branches are unmerged at the pinned commits above. They are
read strictly at the specified commits and never modified. The runner stages
only the needed source directories via `git archive <pinned-sha> <dir>` into
the ignored temporary directory `build/item337-deps-stage/`, verifies each
staged file's SHA-256 against `git show <pinned-sha>:<path>`, and symlinks
`build/item337-deps-stage/src/nmplugin` to the worktree `src/nmplugin` for the
existing relative includes of 3E/3F.

- If a prerequisite commit is unavailable and its worktree files are absent,
  the runner prints `MISSING PREREQUISITE <label>` with the pinned commit and
  paths, exits with status 2 and prints
  `MISSING/INVALID PREREQUISITES (not a pass)`. It never reports a pass or
  silently skips a layer.
- If the prerequisite files are already merged into the worktree when run
  later, the worktree copies are used; a digest difference against the pinned
  commit is reported as a warning.
- The Item 337 PR adds no prerequisite files, so a bare `main` checkout of
  this PR alone intentionally cannot compile until #288/#289/#291/#285 land.
  Local integration re-verification uses the staged pinned tree above.

## 2. Interface review and C ABI differences resolved by the adapter

The four layers were designed independently; the integration module normalizes
the following concrete differences (see
`src/native/integration/nullarc_native_integration.{h,c}`):

| Area | Layer contract difference | Integration normalization |
|---|---|---|
| Resource handles | 3E `nullarc_native_res_handle_make(index, generation)` = `(gen << 32) | index` with **zero-based** index, so the first resource is `0x0000000100000000` (low slot 0). 3D requires `nvmtl_n3d_resource_handle_make(gen, slot)` = `(gen << 32) | (slot + 1)` (non-zero low slot); 3F requires non-zero slot and generation; 3G requires non-zero handle + non-zero generation. | Generation bits are preserved. Wire handle = `(gen << 32) | (index + 1)`; reverse maps low slot back to `index = low - 1`. Every 3D/3F/3G callback maps wire to 3E handle before 3E access. Both index 0 and later slots are covered. |
| Plan handles | 3F owns `nvmtl_native_plan_t *` and exposes no opaque handle; 3D requires a non-zero generation-tagged `nvmtl_n3d_plan_handle_t`; 3G uses opaque non-zero `nullarc_native_plan_handle`. | Integration plan registry assigns `(gen << 32) | (slot + 1)`, retains the 3F plan plus one 3E lease per referenced resource, tracks refcount (owner + 3D record retains), validates stored digest + `nvmtl_native_plan_validate()` + 3E liveness, and bumps generation on reuse. |
| Resource kinds | 3E kinds `BUFFER=1, TEXTURE=2, HEAP=3`; 3F expects `BUFFER=1` for compute/vertex/fragment buffers and `RENDER_TARGET=3` for the 2L color target (no heap kind). | 3F query adapter maps 3E `BUFFER -> 1`, `TEXTURE -> 3`, rejects direct `HEAP`; 2L target uses a real 3E texture (64x64 RGBA8 = 0x4000 bytes matching the capture target length), buffers use 3E buffers (including heap sub-allocations). |
| Plan lifetime vs leases | 3E requires 3F-held resources through leases while a plan is alive; 3F itself has no lease table. | `plan_create()` acquires one 3E lease per unique mapped resource before 3F build, rolls all leases back transactionally on any build/verify/budget/kind failure (no partial plan), transfers only leases referenced by the finalized plan, and releases them on final plan destruction (after 3D record refs drop). |
| Submission identity | 3D allocates per-queue `seq` starting at 1 and requires strict FIFO `queue_complete(seq == last+1)`. 3G independently allocates per-queue `seq` starting at 1; resolves submissions out of order and exposes a contiguous queue watermark. | The 3D submit provider calls 3E acquire, then 3G `submit_begin`; the returned sequence is verified equal to the 3D sequence (desync fails closed). 3G callbacks record terminal state per `(queue_id, seq)`; the flush bridge delivers only contiguous FIFO sequences to 3D `queue_complete()`. Out-of-order 3G terminals remain held until earlier sequences resolve; duplicates never re-deliver; timeouts are non-terminal. |
| Device loss | 3D `queue_complete(..., DEVICE_LOST)` latches loss and drains all queues FIFO; 3G `event_device_lost` terminates all non-terminal submissions once. | Integration marks loss before 3G termination, lets 3G retire resources/plans once, then calls `nvmtl_n3d_device_latch_lost()` once for the 3D FIFO drain (no per-seq duplicate `queue_complete`). A single `event_failure(reason=DEVICE_LOST)` is escalated to `event_device_lost` so both layers reach the same terminal state. |
| Status mapping | 3E/3D/3G statuses overlap numerically for INVALID/NOMEM/BUSY/STALE/DEVICE_LOST/TRANSPORT/UNSUPPORTED/OVERFLOW; 3D adds `STATE=-37`; 3F has its own negative enum; 3G returns `DUPLICATE=1`. | 3E statuses map to recognized 3D provider errors; 3G terminal states map to 3D completion status: SUCCESS -> OK, UNSUBMITTED -> TRANSPORT, TERMINATED/GPU_ERROR/ABORTED/etc -> TRANSPORT, TERMINATED/DEVICE_LOST -> DEVICE_LOST. 3G duplicate returns `NULLARC_NATIVE_SYNC_DUPLICATE` and no callback/3D delivery. |
| Callback tables | 3D submit/plan/resource/notify tables (`abi_version=1`, exact `struct_size`, reserved zero); 3F resource/queue/completion tables; 3G `nullarc_native_sync_ops` and per-submit complete/fence callbacks. | All tables are populated with exact ABI headers and pointers into the integration; 3F `nvmtl_native_plan_submit()` is also wired through queue_ops/completion_ops adapters (`plan_submit_3f`) into the same 3D->3G pipeline. 3D callbacks receive only generation-tagged handles; no raw GPU/capture pointer crosses a layer. |
| 3E serialization / reentrancy | 3E is caller-serialized with no internal locks; reclaim callbacks may not re-enter mutating 3E calls. | Every 3E API call from integration is wrapped by a recursive state mutex plus a thread-local guard. Nested 3E access from any callback is rejected with `NULLARC_NATIVE_INTEG_ERR_REENTRANT` and counted (`three_e_reentry_rejections`); `three_e_max_depth` is asserted 1 under concurrent threads. The integration never holds its lock while calling 3D or the transport hook; 3G/3E/3D callback observers are invoked outside the integration lock (the only leaf callback invoked inside 3E's own reclaim callback is the read-only observer hook, under the reentrancy guard). |
| 3D resource retain | 3D record `validate/retain/release` callbacks require 3E `retain` from LIVE; 3E CLOSING requires an existing lease. | 3D resource callbacks map directly to 3E validate/retain/release; legitimate flow creates resource (user 1), builds plan (lease 1), records command buffer (3D retain -> user 2), drops caller ref (user 1), commits (pin/in-flight +1), completes (3D release -> user 0, plan lease keeps CLOSING until plan destroy). Releasing the caller reference before record is rejected fail-closed by 3E `retain` (CLOSING); the tested valid flow releases the caller reference after recording the command buffer. |

## 3. Integration behaviour

`nullarc_native_integration` owns a real 3D device, a real 3E manager
(`nullarc_native_res_device_ops_native_device()` over the caller's real
`nvmtl_native_device`), a real 3G engine and a plan registry. Public API
(`nullarc_native_integration.h`):

- lifecycle/config/statistics: `config_init`, `create`, `destroy`,
  `get_stats`; `destroy` fails closed with `ERR_BUSY` while any integration
  queue, plan, resource, lease, usage or heap is live (used as leak gate);
- handle normalization: `wire_from_resource`, `resource_from_wire`;
- 3E wrappers (serialized/non-reentrant): buffer/texture/heap create, heap
  buffer alloc, retain/release/validate/query, heap query, stats;
- 3D queues: create/destroy/info, device stats/lost status; commit wrapper
  `cmdbuf_commit()` and explicit `flush()`; begin/record/end/state/destroy are
  called directly through the real 3D C ABI;
- 3F plans: `plan_create` from real 2I/2L captures (build + validate +
  verify_sources), `plan_destroy`, `plan_validate`, `plan_info`,
  `plan_digest`, and `plan_submit_3f` through `nvmtl_native_plan_submit`;
- outer events: `event_success`, `event_failure`, `event_timeout`,
  `event_device_lost`, `terminate_submission/queue/all`;
- queries: combined submission info, 3G submission/fence/stats wrappers.

Submit provider ordering: validate request/plan/resource set against the
immutable plan resource list (duplicates deduplicated, canonical plan order)
-> 3E `submission_acquire` (pins, in-flight count, queue/seq) -> 3G
`submit_begin` (allocates same seq) -> optional transport hook -> 3G
`submit_commit` (IN_FLIGHT) or `submit_refuse` (UNSUBMITTED terminal, resources
retired once). Any pre-3G failure rolls back 3E bindings and returns a 3D
provider error, so 3D notifies terminal with `seq == 0`, invokes no 3G record
and consumes no sequence. Multiple records (`entry_count != 1`) and resource
set mismatch are rejected with `UNSUPPORTED`/`INVALID` before partial submit.

## 4. Tests and deterministic evidence

Files added (only these):

- `src/native/integration/nullarc_native_integration.h`
- `src/native/integration/nullarc_native_integration.c`
- `tests/test_item337_native_integration.c`
- `tests/test_item337_native_integration.py`
- `tests/run_item337_native_integration.sh`
- `tools/item337_native_integration_build_audit.sh`
- `docs/item337-native-integration.md`

Run (offline CPU only, single-threaded, `nice -n 15`):

```sh
nice -n 15 sh tests/run_item337_native_integration.sh
nice -n 15 sh tools/item337_native_integration_build_audit.sh
```

The C harness drives the real modules with synthetic NVSC v2 fixtures through
the real 2I/2L capture APIs (same online-less capture path as Item 333; not
Apple AIR, Mesa/NIR/ACO, or a device submission). Covered scenarios and event
orders:

1. **2I compute submission:** two-dispatch compute capture -> 3F plan ->
   compute queue -> record/end/commit -> timeout-free success -> 3D terminal,
   3G completion/fence, contiguous queue progress, 3E live/CLOSING counts,
   BO live count 2 until plan release, two reclaim events, zero leaks.
2. **2L draw submission:** two-draw render capture using 3E texture target +
   vertex buffer -> graphics queue -> success; plan kind accounting; retirement.
3. **Multi-pass compute+render plan through 3F C ABI:** compute + 2 draws,
   2 passes / 3 ops / 3 resources; `plan_submit_3f()` route using
   `nvmtl_native_plan_submit` queue_ops/completion_ops; internal cmdbuf
   destroyed after commit; one 3D terminal and one 3F completion with plan
   digest.
4. **Queue identity and sequence:** nonzero queue handle/id, seq 1,2 strictly
   increasing; repeated commit returns `ERR_STATE` with no provider/3G call;
   empty commit/end state rejects; FIFO terminal delivery order.
5. **Out-of-order, duplicate, timeout and late resolution:** submit seq 1..3;
   resolve seq 3 then 2 (3G completion callbacks once each, 3D terminal count
   0, in-flight counts 2,1, queue progress 0); resolve seq 1 -> watermark
   advances to 3 once and 3D terminals fire FIFO 1,2,3; duplicate
   success/failure return `DUPLICATE` with no extra callbacks; timeout moves
   seq 4 to `IN_FLIGHT_UNKNOWN` with fence pending/unknown, no resource
   retirement and 3D pending; repeated timeout duplicate; wrong backend seq
   rejected `ERR_SEQ`; late success resolves once with
   `timed_out_before_resolution=1`; timeout + late GPU failure produces 3D
   `ERROR` with `TRANSPORT` and zero failed sequence gap.
6. **Submission rejection boundaries:** invalid plan handle -> sticky error ->
   commit returns error with 3D terminal `seq==0`, no provider/3G; stale
   generation resource -> record error; resource set mismatch -> commit
   `INVALID`; two-record command buffer -> commit `UNSUPPORTED`; render plan on
   compute queue -> `UNSUPPORTED`; transport hook refusal -> 3G UNSUBMITTED
   terminal, 3E usage unpinned, 3D terminal error with seq 1, next submission
   continues seq 2 in both layers; 3E usage capacity failure -> provider rejects
   before 3G record; 3G capacity failure after 3E acquire -> 3E usage rolled
   back, no 3G record, 3D seq remains 0; queue `max_in_flight=1` gives
   `ERR_BUSY`, leaves `RECORDED`, retry succeeds seq 2.
7. **Destroy races and concurrency:** destroy pending cmdbuf invalidates handle
   immediately while completion still reports original handle once and retains
   resources until then; queue destroy busy until drain; integration destroy
   busy on leaks; two threads race duplicate completion -> exactly one `OK`, one
   `DUPLICATE`, one sync callback, one 3D terminal; four pending cbs destroyed
   before completion still notify once each; two threads create/query/release
   24 resources with max 3E depth 1; 3E reclaim callback re-entry attempts
   return `ERR_REENTRANT` without corrupting state.
8. **Generation handles, plan lifetime and immutability:** 3E slot 0 -> wire
   slot 1; generation bump on reuse; stale wire/plan rejected; stale map and
   wrong-kind map fail plan_create with zero lease/plan leak; plan owner
   release while cmdbuf pending keeps plan valid for that record, rejects new
   records, finalizes at 3D terminal release and reclaims; digest stable across
   submissions; plan handle generation/pointer-slot reuse safe.
9. **Device loss:** two queues, 3 pending (one timed-out IN_FLIGHT_UNKNOWN);
   `event_device_lost` resolves all via 3G once, retires resources/plans,
   3D latch drains FIFO with `DEVICE_LOST` once each, fence error/lost,
   subsequent queue/cmdbuf fail closed, repeated loss/late completions
   duplicate; single `event_failure(DEVICE_LOST)` escalates and terminates the
   remaining submission once.
10. **Heap-backed in-flight retention:** 3E heap child owned by queue; timeout
    retains pin/in-flight count and BO; late success retires child then plan
    destroy reclaims child + heap with zero active heaps/usages/BOs.

Observed deterministic output (release and sanitizer identical):

```text
Item337 native integration: 1074 checks, 0 failures
EVIDENCE item337 checks=1074 failures=0 d3_terminals=34 sync_completions=27 reclaims=54 queue_progress=24 f3_completions=1
```

Focused prerequisite regressions also run on this worktree (offline, single
job, `nice -n 15`):

- `python3 -B tests/test_item323_air_compute_capture.py` -> `item323 checks=356 failures=0`
- `python3 -B tests/test_item325_air_render_capture.py` -> `263 checks` OK
- `python3 -B tests/test_item326_air_render_capture.py` -> `347 checks` OK
- Item 333 pinned archive `tests/item333_native_plan_test.py` ->
  `PASS item333_native_plan: sanitized_checks=755 release_checks=755
  evidence_lines=3 real_archive_link=1 dependency_audit=ok` (real 2I/2L
  capture + 3F plan; process-local synthetic NVSC CPU-only).

Leak verification is deterministic (no ASan LeakSanitizer on macOS:
`ASAN_OPTIONS=detect_leaks=1` reports platform unsupported): every fixture
asserts 3E `active_resources=active_leases=active_usages=active_heaps=0`,
mock transport `live_bos=0`, `plan_objects_created==destroyed`,
`active_plans=active_queues=0`, balanced 3D plan/resource retain/release
callbacks, `pins_ok==unpins_ok`, and `integration_destroy()` refuses any
remaining live object.

## 5. Build, link, load, dependency and fallback audit

- **Release build:** `cc -std=c11 -Wall -Wextra -Werror -O2`, all translation
  units compiled sequentially (`nice -n 15`, single job).
- **ASan+UBSan build:** `-O1 -g -fsanitize=address,undefined
  -fno-sanitize-recover=all`, same 18 real translation units + test; both
  binaries exit 0 with identical evidence lines.
- **Real modules linked:** 3D runtime core, 3E core + device adapter, 3F plan
  core + capture adapter, 3G sync core, 2I/2L capture modules and their
  compute/PM4/G1 preparation dependencies, `nvmtl_native_device.c` +
  `nvmtl_native_heap.c`, offline mock transport. Required symbol list (31
  symbols: integration ABI + `nvmtl_n3d_*`, `nullarc_native_res_*`,
  `nvmtl_native_plan_*`, `nullarc_native_sync_*`, capture validate,
  `nvmtl_native_device_bo_alloc`, `nvmtl_heap_init`) present in the linked
  release binary.
- **Source/ABI audit:** integration production includes restricted to its own
  header, standard C/pthread headers and the four prerequisite headers;
  forbidden runtime/dlopen/process/weak-symbol tokens absent; 40 declared
  `nullarc_native_integration_*` functions all exported by `integration.o` and
  no other globals defined. `integration.o` undefined symbols are only libc/
  compiler/pthread plus allowed 3D/3E/3F/3G API prefixes.
- **Final binary dependencies:** `otool -L` on release lists only
  `/usr/lib/libSystem.B.dylib`; sanitizer binary only system runtime plus
  clang ASan runtime. No `LC_LOAD_WEAK_DYLIB`, `LC_REEXPORT_DYLIB` or
  `LC_LOAD_UPWARD_DYLIB`. `nm -u` has zero `dlopen`/`dlsym`/process/Vulkan/
  LLVM/metal2vulkan/RADV/Turnip imports. `nvmtl_air_nir_loader.c` is compiled
  with `-Ddlopen=test_dlopen -Ddlsym=test_dlsym` and provides no dynamic
  loader symbols; its pre-existing narrative strings (and those of G1
  render plan/exec modules) are reported informationally, with zero strings
  in Item 337 or prerequisite 3D/3E/3F/3G objects.
- **Fallback audit:** source audit rejects literal fallback keyword and
  dynamic-loading/weak constructs in integration; runtime failures are
  fail-closed statuses (no alternate backend selection).
- **Per-component zero-dependency statement:** integration / 3D / 3E / 3F /
  3G objects and final test binaries have zero dependency on metal2vulkan,
  Vulkan/Turnip runtimes (including RADV), and libLLVM. No final
  `NVMTLDriver.bundle` is rebuilt or changed by this isolated item; the
  bundle-level audit remains outstanding for the future frontend-wiring task.
- **Privacy/path audit:** Item 337 files contain no personal paths, emails,
  tokens/keys, serials or private logs; `git status` shows only Item 337
  paths, no Makefile/public CI/other task directory change.

## 6. Limitations and not claimed

- **Not wired to the production frontend:** `NVMTLDriver.bundle` strict
  compute/render commit paths, Objective-C Metal frontend, WindowServer,
  AppKit/SceneKit and G2 `commit_ex2` were not modified or executed. The
  integration is a standalone C ABI boundary only.
- **No GPU/hardware/pixel evidence:** 2I/2L fixtures are synthetic NVSC v2
  containers run through the real pure-C capture modules; GPU submission,
  VCN, IOKit, hardware allocation, AIR decoding, Mesa/ACO and pixel readbacks
  remain unverified and are outside this task. Passing is not whole-driver
  acceptance.
- **Prerequisite dependencies:** until PRs #288/#289/#291/#285 merge, `main`
  lacks the prerequisite trees and this branch must not be treated as
  standalone-buildable on bare `main` (runner reports missing explicitly).
- No full-repository CI, no deployment/install/AuxKC/EFI/NVRAM/reboot, no merge
  or force push.
- **Rollback:** delete the seven Item 337 files or revert this commit; no
  existing public file, gate, kernel/kext or default path is modified.


## 7. Pull request record

- **PR:** #292 `item337: integrate native 3D/3E/3F/3G C ABI with real 2I/2L captures`
  <https://github.com/AgnoyZ/nullarc/pull/292> (base `main`, head
  `AgnoyZ/item337-native-integration`, baseline `550c62a7`).
- **Dependency state at submission:** prerequisite PRs #288 (3D), #289 (3E),
  #291 (3F), #285 (3G) are not merged into `main`; the PR contains only its
  seven Item 337 files and the runner explicitly reports missing prerequisites
  on bare `main` instead of passing.
- **Verified locally (offline CPU only, `nice -n 15`, single-threaded):**
  release + ASan/UBSan `1074 checks / 0 failures` with byte-identical evidence
  lines; `integration.o` 40/40 declared API functions, 80 allowlisted imports,
  zero forbidden symbols/strings; 31/31 required real-module symbols linked;
  release `otool -L` only `/usr/lib/libSystem.B.dylib`; zero dlopen/dlsym/
  weak/reexport imports; source/fallback, privacy and path audits OK; focused
  regressions Item 323/325/326/333 passed.
- **Hardware / frontend / deployment:** none performed or claimed.
