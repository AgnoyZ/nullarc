# Item 268 — PhxBringup: 12 KiB in-kernel log ring, `Refusal::Pt` activation, `Space::prepareRange` clamp fix

Date: 2026-12-23
Branch: `AgnoyZ/item268-phxbringup-logring-and-pt-refusal` (from `origin/main` `bc8a786d`)
Scope: **offline only** — no `sudo`, no live GPU probe, no EFI/NVRAM/AuxKC/bundle/kext/sysctl mutation, no reboot.
`kKextBuild` stays **36**; legacy `src/phxbringup/PhxBringup.cpp` untouched; Item 267's `core/ip/smu13.*`,
`core/phx_ip.h` and `tests/core/test_sysctl_oid_capacity.cpp` untouched.

RCA: `/Users/Shared/nullarc-item268-rca-20261223/ITEM268-LOG-SPILL-RCA.md`.

## Part A — 12 KiB static kernel log ring (64 x 192 B BSS)

On this macOS the EFI-preLinked `PhxBringup` image's `IOLog` / `os_log` lines are dropped by the kernel's
unified-log sender resolution (`OSKext::kextForAddress` / `__os_trace_addr_in_text_segment`). The kext now keeps
its own copy of every formatted `phx[E/I/D]` line:

- **`src/phxbringup/core/phx_log_ring.h`** — pure C++17 over `__atomic_*` builtins (no libc, no STL, no allocation,
  no mutex). `Ring` is `64 x 192 B + 8 B = 12,296 B`, placed in static BSS by the backend (never on the stack).
  Each slot is a seqlock (`uint64_t version`, `uint64_t text[22]` = 176 B, `uint8_t level`, 7 B pad); a monotonic
  1-based sequence number selects the slot (`(seq - 1) % 64`). Writers claim the slot with a per-slot CAS
  (even version -> odd), store text words/level atomically, then publish `version = seq << 1` with release.
  Readers acquire-load the version, load the words/level atomically, fence, re-check the version and retry
  (bounded 8 attempts) on a concurrent writer or eviction; a torn entry is never returned. Text is truncated to
  175 characters and always NUL-terminated. `phx_log_ring_get_info` / `phx_log_ring_read` are read-only accessors.
- **`src/phxbringup/core/backend_iokit.cpp`** — `static phx::logring::Ring g_phxLogRing;` (BSS; verified
  `__DATA,__bss` symbol `__ZL12g_phxLogRing` in the offline-built bundle). `phx_os_log()` records the already
  formatted `buf` + level char into the ring **before** the unchanged `IOLog` and `os_log` calls. No new KPI
  import; frame cap unchanged (`-Wframe-larger-than=1024` clean).
- **`src/phxbringup/core/backend_sim.cpp`** — same static ring and accessors for the offline simulator/tests;
  sim-only test hooks `phx_os_sim_fail_next_info` and `phx_os_sim_mem_alloc_hook` were added under `PHX_OS_SIM`.

### Readout: additive op under existing `PHXN_SEL_DBG_FAULT` (selector 114), zero new OIDs

`src/phxbringup/PhxNativeABI.h` + `src/phxbringup/v2/PhxDebugClient.cpp` add **op 1** to selector 114.

Gate split (owner-approved Item 268 e5437):
- **op 1 (log-ring readout):** **root-only** (`privileged_` / `kIOClientPrivilegeAdministrator`) and does **NOT**
  require `phxdebug=1` (`owner_->debugEnabled()`); compiled in even when `PHX_DEBUG_SELECTORS == 0`, like selectors
  128/129, because it is strictly read-only, bounded, allocation-free and never touches GPU hardware. Non-root
  callers get `kIOReturnNotPrivileged`.
- **op 0 (first-fault snapshot):** unchanged gate — `debugAllowed()` (`privileged_` AND `phxdebug=1`,
  `kIOReturnNotPrivileged` / `kIOReturnUnsupported`) inside `#if PHX_DEBUG_SELECTORS`.

Read-only, shape-checked, no new selector number, no new sysctl row (zero new OIDs; total stays 181/256 alongside
PR #219's SMU13 STT rows), no ABI size change, `kKextBuild` stays 36.

```
in:  scalarInput[0] = 1 (op), [1] from_seq (0 = oldest retained),
     [2] max entries (1..21 = PHXN_LOG_RING_MAX_INLINE_ENTRIES)
     structureOutput = max entries * sizeof(phxn_log_entry)   (192 B each)
out: scalarOutput[0] = 0x50484C31 ('PHL1')
     [1] last_seq  [2] first_seq  [3] retained count  [4] capacity (64)  [5] entries copied
phxn_log_entry: uint64_t seq; uint8_t level ('E'/'I'/'D'); uint8_t reserved[7]; char text[176];
```

Entries are copied directly into `structureOutput` one 192 B entry at a time (no 12 KiB stack frame).
A single call is capped at `kMaxInlineEntries = 21` (`21 * 192 = 4032 B <= 4096 B`): macOS IOKit switches
`structureOutput` > 4096 B to an out-of-line `structureOutputDescriptor`, which op 1 rejects with
`kIOReturnBadArgument`. Callers collect more than 21 entries by paginating with `from_seq = last returned
entry.seq + 1` (this also works against the live build-36 kext, whose single-call cap is 64).

### Standalone reader CLI

`tools/phx-log-dump/phx_log_dump.c` (built offline by `make build/phx_log_dump`, clang `-Wall -Wextra -Werror`):
opens `PhxBringup`, performs HELLO, calls selector 114 op 1 in `PHX_LOG_DUMP_INLINE_CHUNK = 21` entry chunks
(`min(remaining, 21)`, advancing `from_seq` from the last returned `entry.seq + 1` until `--max` is collected,
`copied == 0`, or `last_copied_seq >= last_seq`), validates magic `0x50484C31` (`PHL1`) on every chunk, and prints
`[seq] [level] text` lines or one JSON object aggregating all chunks (`entries[]`, `copied`, header metadata):

```
phx_log_dump [--from-seq N] [--max N] [--json] | --help
```

Exit codes: 0 ok, 1 usage, 74 selector/open failure, 77 not root (`kIOReturnNotPrivileged`). Offline regression:
`tests/test_phx_log_dump_cli.py` (fake IOKit enforcing the real 4096 B inline limit and the 21-entry single-call
cap; `--help`/argument validation/selector shape/text/JSON/non-root/bad magic/empty/3/21/22/64 entries/`--from-seq`/
wraparound/gaps/non-monotonic reply).

## Part B — refusal accounting and `Space::prepareRange`

### `Refusal::Pt` / `Refusal::Alloc` (existing OIDs, no new rows)

`Space` now carries an optional `phx::mm::WiredBudget *budget` (set once in `PhxBringup::start` to `&budget_`).

| Refusal path | Counter | Location |
|---|---|---|
| `Space::prepareRange` range need > `kMaxTables`, or `usedNow + need > kMaxTables` | `Refusal::Pt` | `core/vm/gpuvm.cpp` |
| `Space::prepare` worst-case `1 + 4*pages > kMaxTables` | `Refusal::Pt` | `core/vm/gpuvm.cpp` |
| `Space::mapEncoded` walk returns NULL (reserved tables exhausted) | `Refusal::Pt` | `core/vm/gpuvm.cpp` |
| `Space::ensureTables` 64 KiB chunk `phx_os_mem_alloc` / `phx_os_mem_info` failure | `Refusal::Alloc` | `core/vm/gpuvm.cpp` |
| `BoTable::map` GPUVM mapper (`mapSys` / `mapUma` / `mapShared`) returns false | `Refusal::Pt` | `core/mm/bo_table.cpp` |
| `BoTable::create` `"kernel map"` (`phx_os_mem_info` failure) | `Refusal::Alloc` | `core/mm/bo_table.cpp` |
| `BoTable::create` `"pool race"` (quota recheck after allocation) | `Refusal::Vis` / `Hi` / `Gtt` (the pool that refused) | `core/mm/bo_table.cpp` |

**Pt vs Alloc choice:** page-table *budget* refusals and page-table *map* refusals (tables full / walk exhausted)
are `Refusal::Pt`; a failed 64 KiB page-table *chunk allocation* is a kernel allocation failure and is counted in
`Refusal::Alloc`, consistent with `BoTable::create`'s `"kernel allocation"` slot. A failure that propagates from
`Space::mapEncoded` through `PhxBringup::mapSys` to `BoTable::map` is counted at both the VM layer (`Pt`) and the
client map layer (`Pt`), so one gemva map refused at the walk can read as +2 in `debug.phx_mem_ref_pt`; both are
real refusal observations at their layer. `prepare`/`prepareRange` budget refusals and `ensureTables` failures each
increment exactly one slot (`Pt` or `Alloc` respectively).

### `Space::prepareRange` no longer silently clamps

Previously `want = usedNow + need` was clamped to `kMaxTables`; when `reserved >= want` it returned `Ok` and the
failure surfaced later inside `walk()` (invisible). Now `prepareRange` returns `Status::NoResources` and increments
`Refusal::Pt` whenever `usedNow + need > kMaxTables`, leaving `reserved` unchanged; the walk remains allocation-free.
Existing offline tests that pinned the old clamp (`tests/core/test_gpuvm.cpp`,
`tests/core/test_item74_gpuvm_isolation.cpp`) were updated to assert the clean refusal.

## Tests

- `tests/core/test_log_ring.cpp` (ASan/UBSan): 12 KiB layout, monotonic seq, wraparound > 64 entries, truncation /
  NUL termination, zero heap allocation (counting `operator new`), concurrent reader/writer torn-entry check,
  `backend_sim` `phx_os_log` recording.
- `tests/core/tsan_log_ring.cpp` (TSan): concurrent writers/readers on `Ring` + concurrent `phx_os_log` from 4
  threads, 0 races.
- `tests/core/test_pt_refusal_accounting.cpp` (ASan/UBSan): `prepareRange`/`prepare` budget refusal -> `Pt`,
  `ensureTables` chunk-alloc failure -> `Alloc`, `mapEncoded` exhaustion -> `Pt`, `BoTable::create` `"kernel map"`
  -> `Alloc`, `"pool race"` -> `Vis` (deterministic via the alloc hook barrier), `BoTable::map` mapper refusal -> `Pt`.
- `tests/core/test_v2_security.cpp`: source-contract check that op 1 is root-only without `phxdebug=1`, defined
  before `#if PHX_DEBUG_SELECTORS`, non-root rejected, op 0 retains `debugAllowed()`, release build no longer stubs
  `doDbgFault`, `kKextBuild == 36`, base sysctl table unchanged (zero new OIDs).
- `tests/test_phx_log_dump_cli.py`: offline fake-IOKit CLI parser/selector smoke test.

## Offline verification (all under `nice -n 15`)

Branch synced with `origin/main` `5b09b575` (PR #219 SMU13 STT telemetry + PR #217 RADV clamp/dup-handle patch).

- `make test-core`: **OK (47 tests, ASan + UBSan)**, including `test_smu13_dpm`, `test_sysctl_oid_capacity`
  (**181/256 rows**, 75 headroom, `kKextBuild=36`), `test_log_ring`, `test_pt_refusal_accounting`, `test_gpuvm`,
  `test_v2_security`.
- `make test-core-tsan`: **OK (8 tests, TSan, 0 races)** including `tsan_log_ring`.
- `make kext-v2-compile KERNEL_SDK=...`: core compiles with `-Wframe-larger-than=1024 -Werror=atomic-memory-ordering`;
  **K1** (pure core -> 19 `phx_os_*`), **K3** (no C++ runtime/STL), **K4** (max frame 856 B, cap 1024), **K5** (all
  42 undefined symbols exported by the live KC) pass. **K2** still reports only the pre-existing Item 265 P1
  `__os_log_default` / `__os_log_internal` / `___dso_handle` imports (identical on `origin/main`); this change adds
  no imports.
- `sh src/phxbringup/v2/build.sh <MacKernelSDK>`: combined PR #219 + PR #218 `PhxBringup.kext` (including
  `PhxDebugClient.cpp`) compiles and links offline with the frame cap (`doDbgLogRing` present, `g_phxLogRing` in
  `__DATA,__bss`); no bundle installed or loaded.
- `PhxDebugClient.cpp` also compiles clean with `-DPHX_DEBUG_SELECTORS=0` (`doDbgFault`/`doDbgLogRing` both present
  in the release-gate object; op 1 stays available).
- `make build/phx_log_dump` + `python3 -B tests/test_phx_log_dump_cli.py`: **OK (6 tests)**; CLI `--help` runs with
  no IOKit calls.
- `python3 -B .github/scripts/privacy_audit.py`: **OK, 0 violations**.
- `tools/check_core_arch.py`: R1–R8 clean; R9 reports the pre-existing v2 shell size over its 4000-line cap
  (baseline on `origin/main` already exceeds it), not caused by this change.

## Rollback

All changes are source-only on the branch; nothing was staged, installed or loaded. Reverting the branch/commit
restores `origin/main` behaviour; no live rollback script or backup is affected.
