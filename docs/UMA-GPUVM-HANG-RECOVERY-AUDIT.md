# ITEM #74 — UMA 4 GiB, GPUVM Isolation & Hang Recovery Audit

Scope: offline audit and hardening of the existing `phx_core` memory manager, GPUVM/TLB path,
scheduler watchdog/soft-reset path, the v2 client teardown shell, and NVMTL completion/device-loss
propagation. No live EFI, AuxKC, NVRAM, SIP, `/System`, `/Library`, `/Users/Shared`, installed kext
or live GPU workload was touched. All validation below is CPU/simulator + ASan/UBSan offline
validation; it is not hardware acceptance.

## 1. Architecture boundaries and invariants audited

### 4 GiB UMA pool and BO management (`core/mm/`, `core/phx_mm.h`, `v2/PhxNativeClient*`)
- One existing allocator only: `UmaPool` / `phx::uma::HighUmaAllocator`, `BoTable`,
  `WiredBudget`, `SurfaceShare`. No second allocator, cache, or interface was introduced.
- Pool: fixed allocation table, first-fit over aligned byte ranges, 4 KiB..2 MiB power-of-two
  alignment, `alignUp` overflow-free placement, zeroing through WC windows outside the locks,
  quarantine for late frees, `clflush + mfence` (`PHX_OS_CACHE_WB_INV`) preserved on zero/coherence
  paths.
- Accounting: per-client `visUsed_/hiUsed_/gttUsed_/hostUsed_/sharedUsed_`; global `WiredBudget`
  caps (`kVisTotal`, `kHiTotal`, `kGttCap`, `kHostCap`, `cap`); `Refusal` counters; `MemoryObserver`
  telemetry deltas; `Region` rollback on every partial allocation/import failure; zombie reaping
  and deferred GPU retirement; generational `BoHandle{slot,gen}` resolution; map overlap/range
  validation and unmap generation checks.
- Teardown: `BoTable::closeAll()` must release every BO, map, shared grant, zombie, pin, budget
  charge and telemetry delta exactly once, including abrupt client destruction and failed starts.

### GPUVM, page tables, GART, VMID & TLB invalidation (`core/vm/`, `core/mm/`, `v2/`)
- 4-level page table `Space`: 64 KiB chunks, 16 pages/chunk, `kMaxTables=3072` reservation budget,
  `prepareRange` exact table counting, `walk` allocation-free after prepare, `mapPages/mapEncoded/
  unmap/revokePhys/resetTables/readPte`, leaf bitmap reuse accounting.
- `VmidLender`: hardware VMIDs 8..15, LRU bind/rebind/context identity, release and `ctxOf/vmidOf`.
- TLB: `vmidProgram` writes the VMID context and `tlbFlush` polls `kRegInvEng17Ack` with a
  per-VMID request word; map/unmap/rebind ordering must publish the PTE state before the flush.
- Teardown: abrupt client close must release active BOs and shared-surface references, unmap only
  its own VMID, and leave no dangling slot/generation references or other clients' mappings.

### Hang recovery & Metal device-loss (`core/sched/`, `v2/`, `src/nmplugin/`)
- Watchdog escalation: three stages (single-VMID kill, kill-all, soft reset), progress detection,
  escalation reset on fence movement, first-fault snapshot with offending PID/VMID/queue/seq.
- Reset state machine: bump generation, record lost ranges tagged with the pre-reset generation,
  restart queues/rings, publish fences, and keep lock-free readers safe against the
  generation/fence race. `Ticket` results must never read lost work as `Ok`.
- NVMTL: per-command-buffer first-fault state machine, exactly-once callback dispatch, error
  classification preserving `MTLCommandBufferErrorDeviceRemoved` as device loss, and isolation so
  one command buffer/client losing the device does not disturb innocent command buffers.

## 2. Bugs found and fixed

| # | Subsystem | Bug | Fix (file:line) | Regression test |
|---|---|---|---|---|
| 1 | GPUVM | `Space::mapPages` accepted an unaligned/overflowing BO offset; the simulator rounded the offset down, silently mapping the wrong physical page. | Validate `off` page alignment and `off + bytes` wraparound in `mapPages` (`src/phxbringup/core/vm/gpuvm.cpp:231`). | `test_item74_gpuvm_isolation` — `testMapUnmapAdversarialAndTeardown` |
| 2 | GPUVM | `prepareRange` formed `va + bytes` in `uint64_t`, so a high aligned range could wrap and pass validation, then walk up to 2^48/2 MiB windows; the table-budget check ran only after the full walk. | Overflow-free range validation and early `NoResources` exit in the loop (`gpuvm.cpp:49-71`). | `testPrepareRangeAdversarial` |
| 3 | GPUVM | `markLeaf` read `chunk[k]`/`chunkPhys[k]` without acquire publication, racing `prepareRange`'s chunk publish. | Acquire load of `chunk[k]` then relaxed `chunkPhys[k]` (`gpuvm.cpp:177-188`). | `testMultiVmidIsolationAndTlbOrdering`, `testMapUnmapAdversarialAndTeardown` |
| 4 | UMA/BO | `releaseCommon` called `reapLocked(false)` after resolving `Bo *b`; `reapLocked` drops the table lock while retiring a batch, allowing another thread to free/reuse the slot and leave `b` dangling or pointing at an unrelated BO. | Reap before lookup under the lock (`src/phxbringup/core/mm/bo_table.cpp:447`). | `test_item74_uma_bo_stress` — `testReentrantReleaseRegression`, `testConcurrentBoChurn` |
| 5 | UMA/BO | `importHost` checked per-client quota before unlocking for budget charge/import; a concurrent import could pass the stale check and exceed `hostCap`. | Re-check `hostMaxBo`/`hostCap` under `lock_` with full unwind (`bo_table.cpp:238-249`). | `testConcurrentHostQuota` |
| 6 | UMA/BO | BO counters used unchecked subtraction; a double-release/unwind bug could wrap `hostUsed_`/`gttUsed_`/`hiUsed_`/`visUsed_` to a huge value or make telemetry negative. | Saturating subtraction in `releaseCommon` (`bo_table.cpp:483-492`) and `closeAll` (`src/phxbringup/core/mm/bo_fence_retire.cpp:109-119`). | `testTelemetryAndResetTeardown`, `testReentrantReleaseRegression` |
| 7 | UMA/BO | Map bookkeeping matched by BO slot only in `unmapAllLocked`, exact-map replacement, and `ibCovered`; a slot reused by a new generation could be unmapped/vouched for by stale map entries. | Match map BO generation (`bo_table.cpp:397,561,584-593`). | `testBoTableMapValidation`, `testConcurrentBoChurn` |
| 8 | Shared surfaces | `SurfaceShare::invalidate` checked the monotonic epoch before taking `lock_`, allowing concurrent invalidations to both pass the check and regress/lose a generation transition. | Move the epoch check under the lock (`src/phxbringup/core/mm/surface_share.cpp:395-403`). | `testSurfaceShareSnapshotAndInvalidateRace` |
| 9 | Shared surfaces | `liveSnapshot` stopped scanning once the output array was full, so a `queryRaw` entry beyond `max` was never resolved in `queryLifeOut` (completeness flag could not be trusted alone). | Continue scanning, track truncation, resolve query (`surface_share.cpp:460-468`). | `testSurfaceShareSnapshotAndInvalidateRace` |
| 10 | Scheduler reset | `softReset` wrote lost ranges then bumped generation; a reader could see the old generation, sample the restarted fence, and report a lost ticket `Ok`. | Bump generation before restarting queues/fences; lost ranges tagged with previous generation (`src/phxbringup/core/phx_sched.h:302-303`, `src/phxbringup/core/sched/softreset.cpp:22,93,161-179`). | `test_item74_hang_recovery` — `testSelectiveKillAndInnocentClient`, `testConcurrentResultResetRace` |
| 11 | Scheduler reset | `result`/`resultLockFree` sampled `retired()` without rechecking generation after the sample. | Double-check generation around `retired()` (`softreset.cpp:34-80`). | `testConcurrentResultResetRace` |
| 12 | Watchdog | After a fence-progress reset, `killedSeq`/`killedAll` survived; the next stall skipped stage 1 or jumped straight to reset/kill-all. | Clear escalation state on progress (`src/phxbringup/core/sched/watchdog.cpp:47-58`). | `testWatchdogProgressClearsEscalation` |
| 13 | v2 client teardown | `clientClose` used `proc_selfpid()` instead of the connection's pid, called `closeAll()` even if the table was not ready, and `free()` never released BOs/telemetry on an abrupt close/failed start. | Store `pid_`/`telemetryOpened_`; guard owner/table calls; call `closeAll()` and close telemetry from `free()` idempotently (`src/phxbringup/v2/PhxNativeClient.h:95-96`, `src/phxbringup/v2/PhxNativeClient.cpp:64-120`). | `testTelemetryAndResetTeardown`, `testAbruptClientSharedTeardown` |
| 14 | NVMTL device loss | `nvmtlFinishExecution` mapped every non-OOM error to `FAULT_SUBMIT`, downgrading a `DeviceRemoved` error arriving on the completion path to internal submit error (and `metal_code` to 1 instead of 11). | Shared classifier `nvmtl_cb_fault_from_metal_error` retaining `LOST` for `NVMTL_CB_METAL_DEVICE_REMOVED` (`src/nmplugin/nvmtl_completion.h:57-65`, `src/nmplugin/NVMTLEventSync.m:624`). | `tests/test_nmplugin_device_loss.py` — `test_metal_error_mapping`, `test_innocent_command_buffer_unaffected`, static assertions |

Verified without change: `kKextBuild` remains `36` (`src/phxbringup/v2/PhxV2Tables.h:26`);
`src/phxbringup/PhxBringup.cpp` SHA-256 remains
`81f45aa2e8166bc6ebed4106129bebebfd70f9b4bbea6dbe389be46263e3c699`; no sysctl handler returns
`EAGAIN`; high-UMA coherence (`clflush + mfence`) and `WiredBudget`/quota/global-cap paths remain
intact.

## 3. Stress and adversarial regression coverage

All new core suites build with `-fsanitize=address,undefined -fno-sanitize-recover=all` via the
existing pattern rule and run in `make test-core` (34 tests total).

| Suite | Coverage |
|---|---|
| `tests/core/test_item74_uma_bo_stress.cpp` | UMA dirty-cache zeroing, 2 MiB alignment and fragmentation/coalescing; 2048-slot cap; high-UMA alignment validation; reentrant free-during-reap; per-client quota + global `WiredBudget` cap OOM unwind and exact zero after teardown; telemetry observer consistency across alloc/map/zombie/reap/abrupt `closeAll`; concurrent multi-threaded alloc/import/map/free with zombie retirement and forced OOM; 8-thread `importHost` race against a 64 KiB cap; map overlap/exact/partial/PRT/clear/4096-slot exhaustion validation. |
| `tests/core/test_item74_gpuvm_isolation.cpp` | 8 distinct VMIDs 8..15 with disjoint roots/mappings; same VA in multiple spaces resolves own physical; per-context unmap does not affect peers; TLB request-word and PTE-visibility ordering at map/unmap; VMID release/reacquire isolation; `prepareRange` wrap/overflow/alignment/128 TiB budget rejection and exact reservation counts; top-of-VA page; invalid map/unmap rollback; remap in place; partial unmap; reservation exhaustion mid-map rollback; `revokePhys` leaf-only behavior; `resetTables` chunk retention/reacquire; abrupt client close with active BOs, deferred zombie map and shared surface refs, verifying only its own VMID is unmapped and the importer stays valid; `SurfaceShare` snapshot truncation/query and concurrent `invalidate` monotonicity. |
| `tests/core/test_item74_hang_recovery.cpp` | Watchdog wait-timeout evidence capture; innocent client (WindowServer simulation) vs guilty VMID selective kill; innocent queue drain/forward progress and clean result; stage1 single-VMID kill, stage2 kill-all, stage3 soft reset; generation ordering probes (`genAtReset`, `genAtLost`); lost/Ok/StaleHandle results across reset; post-reset fresh tickets; escalation reset on fence progress; concurrent `result`/`resultLockFree` vs `softReset` race; wait-timeout capture with watchdog disabled and retained snapshot. |
| `tests/test_nmplugin_device_loss.py` | Existing state machine/driver wiring plus Metal `DeviceRemoved`/OOM/Internal mapping and independent innocent command-buffer completion/callback isolation. |

Exact offline verification (macOS 26.7.2 / Darwin 25.6.0):
- `make -j4 test-core`: OK — 34 tests, ASan + UBSan (including the `test_smu13_dpm` -O2 TBAA gate),
  82.48 s wall.
- `make test-security`: OK — `security hardening: 8319 checks, 0 failures`, `nmtrust policy: 219
  checks, 0 failures`, `v2 security: OK`, `test_file_safety: 6 cases passed` (0.70 s).
- `make test-nmplugin-device-loss`: OK — 2 tests (0.760 s, 0.87 s wall).
- Offline v2 kext build (`sh src/phxbringup/v2/build.sh <MacKernelSDK>`, copied to
  `/tmp/item74-stage/PhxBringup.kext`): clean compile with `-Wall -Wextra -Werror
  -Wframe-larger-than=1024`, ad-hoc signed, `codesign --verify --deep --strict` passes.
- `python3 -B tools/check_core_arch.py --audit-kext-bundle /tmp/item74-stage/PhxBringup.kext
  --kernel-sdk <MacKernelSDK>`: `audit-kext-bundle: OK` — K1 largest frame 904 B (cap 1024), K2
  no C++/STL runtime imports, K3 3-file bundle/signature, K4 `clflush + mfence`, high-UMA PTEs M4,
  `zeroRange` ends with `PHX_OS_CACHE_WB_INV`, K5 all 395 undefined symbols exported by the live
  `BootKernelExtensions.kc` (kKextBuild stays 36; no deployed artifact was modified).

## 4. Remaining hardware-only risks not covered offline

- Real Phoenix GPU behavior: hardware TLB invalidation completion timing/ack semantics, VMID
  context context-switch races, and page-table memory coherency under live GFX/SDMA/VCN traffic.
- Actual hang injection and firmware/RLC/PSP response to selective kill (`killWaves`), kill-all and
  GPU soft reset; simulator hooks validate scheduler state, not silicon/firmware timing.
- Real UMA/WC cache-line behavior under DMA, GPU reset during active VCN/SDMA traffic, and whether
  any firmware leaves stale TLB/PTE state after reset.
- Live Metal/RADV device-loss propagation into WindowServer/MTLCommandBuffer callbacks and
  `MTLDevice` removal/relaunch behavior; Python tests exercise the state machine and static wiring
  only.
- Physical memory pressure, real fragmentation of the 3776 MiB high-UMA carve-out, and interaction
  with the live Build34/telemetry sysctls and installed kext; none of these can be accepted without
  an explicitly authorized hardware trial.
