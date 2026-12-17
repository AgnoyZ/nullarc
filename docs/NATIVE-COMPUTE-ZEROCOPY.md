# Native Compute P0 — zero-copy unified BO path and 16-CB async throughput

Status: **offline tests + staged `NVMTLDriver.new` audit + 780M non-invasive A/B benchmark complete; live driver
NOT replaced.** No `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI or `PhxBringup` was
modified. `kKextBuild` stays **36** (zero kernel changes).

This document covers Item 103: the userspace zero-copy path for `MTLResourceStorageModeShared` buffers used by the
opt-in native compute backend, the coherence/safe-reclamation contract, the offline ASan/UBSan evidence, the staged
bundle audit, the 780M A/B throughput measurement, and the one-step atomic deployment checklist for owner review.

## 1. Audit of the live `kKextBuild=36` baseline

### 1.1 What the Stage 2D path did

- `NVMTLBuffer` (`NVMTLObjects.h` / `NVMTLDevice.m`) owns one `nvk_buffer _b` allocated through RADV: a VMID A
  `VkBuffer` + `VkDeviceMemory`, CPU-mapped for `StorageModeShared`. `-[MTLBuffer contents]` returned `_b.map`.
- At native commit (`nvmtl_vk_native_commit`, `nvmtl_vk.c` §Stage 2D) the recorded slice `host` pointer and the
  RADV device address `vmid_a` were passed to `nvmtl_native_async_submit` with `is_native_backed = 0`. The runtime
  acquired a staging BO in VMID B, copied the host bytes in before submit (`async_slot_stage_inputs`), and copied
  outputs back after the fence (`async_retire_one`).
- `docs/NATIVE-COMPUTE-BACKEND.md` §9.9 measured 16-CB async on the real Metal API at **1.975 ms/batch
  (123.4 µs/CB)** versus RADV **0.804 ms/batch (50.3 µs/CB)**: the native runtime's submit cost was fine and the
  gap was the per-CB staging copies.
- `nvmtl_native_async` already had an `is_native_backed = 1` binding shape (`nvmtl_native_async_buffer::native_va /
  native_handle`) that copies nothing, and `tools/native_compute_probe.cpp --mode async-pipeline` already used it
  with BOs it allocated itself. The driver simply did not have a persistent VMID B BO for an `MTLBuffer`.

### 1.2 Can one physical page be mapped in CPU + VMID A + VMID B? (Route A verdict)

No, not without kernel changes. `PhxBringup` v2 build 36 gives each `IOUserClient` (VMID) its own GPUVM page table
(`PhxNativeClient.cpp` `spacePrepare` + `dma-buf`/GEM mapping); the native BO path creates GEM BOs and maps them in
the client's VMID B, while RADV maps its own BOs through its separate N48N/r3n connection in VMID A. External
memory import that exists in this stack (`VK_EXT_external_memory_host`) imports host pages into RADV's **VMID A**
only; it does not create a VMID B mapping. `PhxBringup` build 36 has no userptr/host-import selector that would
alias an existing RADV allocation into a second VMID. A shared physical page across both VMIDs would therefore need
a kernel/GEM change, which P0 forbids (`kKextBuild=36`).

Observed address layout on the live 780M (Metal app, build 36): RADV buffer device addresses are in the upper half
(`0xffff8001002xxxxx`), while native data BOs are placed in the reported low window (`0x10000..0x7fffffffffff`);
the high window (`0xffff800000000000..`) is used only for 32-bit descriptor-table BOs. The VMID A poison set is still
checked first by value, so a collision would fail closed to RADV, never submit.

### 1.3 Chosen design — Route B: persistent VMID B BO + explicit coherence state machine

Implemented in pure C in **`src/nmplugin/nvmtl_native_buf_coh.h`** and wired in `nvmtl_vk.c`, `NVMTLObjects.h/.m`,
`NVMTLDevice.m`, `NVMTLDevice_contract.m`, `NVMTLEventSync.m` and `nvmtl_native_driver.h`.

**When a buffer is native-backed.** Only when `NVMTL_COMPUTE_BACKEND=native` is active on an eligible process
(`nvmtl_vk_native_optin_process()`), the `MTLBuffer` is plain `StorageModeShared` with a host mapping, and its length
is `1..64 MiB` (`NVMTL_NATIVE_BUF_MAX_BYTES`). `nvmtl_native_buf_eligible()` returns 0 for every other shape
(Private, Managed, heap sub-allocation, `newBufferWithBytesNoCopy`, oversized, or any default/radv process). Ineligible
buffers keep the Stage 2D staged path unchanged.

**Memory model.** For an eligible buffer the driver keeps both copies:
- **A (VMID A)**: `nvk_buffer _b` as before (`_b.map`), still used by every RADV/graphics/blit/fallback command.
- **B (VMID B)**: one persistent BO from `nvmtl_phxn_c_bo_alloc` (`nvk_buffer`-external `nvmtl_native_buf`), whose CPU
  map **is** `-[MTLBuffer contents]` from creation onward, so a cached `contents` pointer stays valid for the
  buffer's life. The RADV address `vmid_a` is still what `nvmtl_vk_native_rec_note_buffer` records and the runtime
  still registers as VMID A poison.

Creation seeds B from A (after the existing zero-fill) so both start identical and the state is `BOTH_CLEAN`.

### 1.4 Coherence state machine (`nvmtl_native_buf_coh.h`)

States: `NVMTL_COH_BOTH_CLEAN`, `NVMTL_COH_NATIVE` (B authoritative: CPU or native GPU wrote it), `NVMTL_COH_RADV`
(A authoritative: a RADV submission wrote it). Two counters: `in_flight_native_refs` and `in_flight_radv_refs`, plus
`pending_free`.

| transition | rule | copies |
| --- | --- | --- |
| `native_acquire` from `RADV` | native submission binds B | **1 copy A→B** (`sync_in`), then state `NATIVE` |
| `native_acquire` from `NATIVE` / `BOTH_CLEAN` | pure native stream | **0 copies** — the 16-CB fast path |
| `native_release(gpu_wrote=1)` | native CB retired | state `NATIVE`; returns `1` when a deferred free may run |
| `radv_acquire` | caller drains native refs first; `-1` (fail closed) if any remain | `NATIVE`→**1 copy B→A**, then `BOTH_CLEAN`; `BOTH_CLEAN`/`RADV` → 0 copies |
| `radv_release(gpu_wrote=1)` | RADV fence retired | **1 writeback A→B**, then `NATIVE` (B is the CPU-visible truth) |
| `radv_release(gpu_wrote=0)` / `radv_abort` | submit failed before writing A | no copy; B stays authoritative |
| `mark_native` / `touch` | `contents` getter, `didModifyRange:`, zero-fill | state `NATIVE` |
| `request_free` | app released the `MTLBuffer` | returns `1` if no refs; otherwise `pending_free=1` and the BO is freed by the last retirement |

Why `NATIVE` after a RADV writeback even when the CPU did not call `contents` again: Metal allows an app to cache
the `contents` pointer. Treating B as potentially CPU-written makes a later RADV boundary copy B→A, so a write
through a cached pointer is never lost. A pure native stream has no RADV boundary and therefore pays no copy.

**Driver wiring for the mixed path** (`NVMTLEventSync.m`): before `nvmtl_vk_submit_begin` for a part
(`nvmtlSubmitAhead` and the inline path in `nvmtlAdvancePart`) `nvmtl_native_radv_before` drains every native
submission referencing each `NVMTLBuffer` (and any `NVMTLTexture._backBuf`) in `part->resources` and copies B→A
when needed; after the fence (`nvmtl_gsub_finish` and the inline path) `nvmtl_native_radv_after` copies A→B when
RADV wrote. A failed `submit_begin` calls `nvmtl_native_radv_abort`. The whole sequence is gated by
`nvmtl_vk_native_optin_process()` and `part->nativeRadvSynced`, so the default `radv` path executes nothing.

**Safe reclamation.** `NVMTLBuffer -dealloc` calls `nvmtl_vk_native_buf_owner_released`. If native/RADV references
are still outstanding the VMID B BO is not freed; the retirement trampoline (`nvmtl_drv_done_trampoline`) releases
each unique native buffer reference **before** invoking the user completion callback, and the last release frees
the BO exactly once. A completion callback that commits a RADV command buffer touching the same buffer therefore
drains without waiting on itself. ASan tests prove no use-after-free and no leak.

**VMID A poison invariant.** `nvmtl_vk_native_rec_note_buffer` keeps recording `vmid_a` for every binding (native or
staged); `nvmtl_native_async_submit` still registers it in the runtime poison list and gates every buffer address,
table slot, ISA address and every IB dword/64-bit pair against poison. A VMID A address that overlaps a native
binding is still refused (`vmid_refusals++`, `NVMTL_NATIVE_FALLBACK_VMID_LEAK`, nothing submitted).

### 1.5 `nvmtl_native_async` 16-CB fast-path audit and changes

- **Redundant per-CB work removed in the driver**: `nvmtl_vk_native_commit` previously `calloc`'d the dispatch
  array and completion context per command buffer and read runtime stats under the runtime lock every commit. It now
  uses a stack dispatch array for `<= 8` dispatches (heap fallback for larger), a fixed 64-entry lock-free
  `nvmtl_drv_done_ctx` pool, and a cached `vmid_refusals` counter for failure classification; zero-copy references
  are attached to the pooled context.
- **Single-pass Set-0 table build** in `nvmtl_native_async_submit`: the old code built and wrote every table in a
  loop and then rebuilt the same table for IB encoding. One pass now builds, writes and encodes each dispatch.
- **Staged-only loops**: the slot records the indices of staged inputs/outputs. A zero-copy command buffer has
  `n_staged_in == n_staged_out == 0`, so both the submit-time staging loop and the retirement output-drain loop are
  empty (no per-binding scan, no copy, no byte counters).
- **O(1) arena release**: bindings keep the arena slot returned when they were added; retirement clears the entry
  directly instead of scanning the arena.
- **Poison list fast path**: `poison_min`/`poison_max` bounds reject ordinary IB register/index dwords without
  walking the table, and `poison_hint` short-circuits repeated shared-buffer additions.
- **No per-commit poll / `retire_lock` contention**: `nvmtl_vk_native_commit` no longer calls
  `nvmtl_native_async_poll()` before every submit. That call contended on `retire_lock` with the retirement
  thread's blocking `wait_seq` and added a zero-timeout `WAITSEQ` syscall per command buffer; the background
  retirement thread drains slots and the submit path only waits on backpressure when the ring is full.
- **Single-waiter wakeup**: `cond_work` is signalled (only the retirement thread waits on it) while
  `cond_progress` remains broadcast for backpressure waiters.
- New stats fields: `staged_copies` (actual host↔VMID B copies) and `zero_copy_bindings` (alias of the zero-copy
  binding count for the new tests/benchmarks); `bytes_staged_in/out` still report the copied bytes.

### 1.6 Default `radv` path

`NVMTL_COMPUTE_BACKEND` unset or `radv` makes `nvmtl_vk_native_optin_process()` return 0:
- `newBufferWithLength` never calls `nvmtl_vk_native_buf_create` (no extra `bo_alloc`, no PhxBringup connection, no
  background thread, no `_nativeBuf`);
- `-[MTLBuffer contents]` / `nvmtl_buf_cpu` / `didModifyRange:` are byte-for-byte the old behaviour;
- `NVMTLEventSync.m` coherence hooks return on the first cached-int check (`nativeRadvSynced` never set);
- `nvmtl_native_async` never sees `is_native_backed = 1` from the driver.

---

## 2. Offline validation (ASan + UBSan, CPU only, no device)

New test binary **`tests/test_native_compute_zerocopy.c`** (Makefile target
`build/tests/test_native_compute_zerocopy`, wired into `make test-native-compute-backend` and `make test`).

Coverage (333 checks, 0 failures, ASan + UBSan `-fno-sanitize-recover=all`, 0 leaks):

1. **State-machine exhaustive transitions**: `RADV → NATIVE → NATIVE (0 copies) → RADV (drain + sync) → NATIVE`,
   `BOTH_CLEAN` and `RADV` no-copy paths, `radv_acquire` refusal with a live native ref, deferred free accounting,
   failed/aborted RADV release. Eligibility matrix (`optin=0`, Private, non-plain, 0, 64 MiB, 64 MiB+1) and default
   `radv` routing.
2. **16-CB async zero-copy batch**: 16 cbs in flight, `staged_copies == 0`, `bytes_staged_in == 0`,
   `bytes_staged_out == 0`, `zero_copy_bindings >= 48`, 17th submit backpressure while the ring is full, FIFO
   completion callback order, 100% bit-exact simulated outputs (`C = A + B` on the VMID B maps).
3. **`MTLSharedEvent` (`nvmtl_native_event`) 2-CB chain**: CB2 deferred behind CB1's signal, then executed in order,
   zero staging copies, both outputs bit-exact.
4. **Mixed-path data consistency through the same state machine**: blit (RADV) → native compute → blit (RADV);
   native compute → texture-bound fallback (RADV); native compute → indirect fallback (RADV); CPU write through a
   cached native copy followed by a RADV boundary. All outputs and both copies checked bit-exact.
5. **Deferred release**: an `MTLBuffer` released while two native submissions are still in flight keeps its VMID B
   BO alive; after the first retirement the reference is still 1; the second retirement frees the BO exactly once
   (`host_mock_bo_free` returns 0 on a second attempt). ASan reports no UAF/leak.
6. **VMID A poison with zero-copy enabled**: a native-backed buffer whose `vmid_a` collides with its own native VA
   and another whose `vmid_a` collides with a different buffer's native VA are both refused with
   `vmid_refusals >= 1` and **zero submits**; disjoint upper-half `vmid_a` succeeds with zero copies.
7. **Staged path still reports copies**: 3 staged bindings → `staged_copies == 3`, expected staged bytes,
   `zero_copy_bindings == 0`.

Additional gates run on this branch:

| check | result |
| --- | --- |
| `make check-native-compute-compile` | OK — 6 TUs, `-Wall -Wextra -Werror` |
| `make check-nmplugin-compile` | OK (`NVMTLDevice.m` + `nvmtl_vk.c`, syntax only) |
| `make check-native-compute-r3n` | OK |
| `make test-native-compute-backend` | **PASS** — `test_native_compute_backend` 3228 checks + `test_native_compute_zerocopy` 333 checks |
| `tests/test_nmplugin_descriptor_mask.py` | PASS after re-pinning `BASELINE_SHA256` to the new `nvmtl_vk.c` (patch context still applies cleanly) |
| `tests/test_nmplugin_{metal_capabilities,render_pass_integrity,cache_wiring,upload_ring,app_profile_wiring,descriptor_mask}.py`, `test_windowserver_opt.py`, `test_accelerator_selection.py` | PASS |

Note: `tests/test_nmplugin_wave_size.py::test_variant_creation_pins_and_falls_back` expects exactly one
`nvmtl_wave_pin(` call site in `nvmtl_vk.c`, while `HEAD` already contains two (the Stage 2D Phase 2A r2 native
per-tg variant site plus the RADV site). That failure is pre-existing on `main` and untouched by P0.

---

## 3. Staged `NVMTLDriver.new` audit (no live install)

Built with the repository's own `build.sh` into a temporary directory only:

```sh
OUT=/tmp/nvmtl-p0-stage/build DRIVER_OUT=/tmp/nvmtl-p0-stage/NVMTLDriver.new sh src/nmplugin/build.sh
codesign --force --sign - /tmp/nvmtl-p0-stage/NVMTLDriver.new
codesign --verify --strict /tmp/nvmtl-p0-stage/NVMTLDriver.new
```

Result: **built cleanly; ad-hoc signature valid on disk**; SHA-256
**`5a00b9566dea2676591995d34a03d4b74ab8d15e7b1d426dc9465cd01197fce2`** (1,775,584 bytes).

`otool -L` (only system frameworks/libraries):

```
CoreFoundation, Foundation, IOKit, IOSurface, Metal,
/usr/lib/libc++.1.dylib, /usr/lib/libobjc.A.dylib, /usr/lib/libSystem.B.dylib
```

`nm -u` has **no** unresolved `nvmtl*`/`phxn*` symbol (386 undefined symbols, all resolved by the linked system
frameworks); no `NVMTLDriver.new` was written into the source tree. `/tmp/nvmtl-p0-stage` was removed after the
audit.

---

## 4. Live 780M A/B benchmark (`euid=501`, `PhxBringup` build 36, no live driver change)

Tool: `tools/native_compute_zerocopy_bench.cpp` (`make build/tools/native_compute_zerocopy_bench`), using
`nvmtl_native_async` + `nvmtl_pm4_phxn_c` directly on the live `PhxBringup` connection (`kext build 36, vmid 8`).
Workload: 16 independent cbs per batch, shared `A`/`B`, 16 distinct outputs, one `vecadd_set0_u32` dispatch per CB
(64-thread workgroups; 4096 elements = 16 KiB and 65536 elements = 256 KiB); 20 rounds per size, A/B order
alternating every round. Every batch is verified bit-exact, and the five `debug.phx_*` counters plus the
WindowServer PID are checked before the run and after every batch.

| size | A: staged (`is_native_backed=0`) | B: zero-copy (`is_native_backed=1`) | B vs A |
| --- | --- | --- | --- |
| 16 KiB (4096 × 32-bit) | **1.294 ms/batch (80.9 µs/CB)** | **0.407 ms/batch (25.4 µs/CB)** | **3.18× faster** |
| 256 KiB (65536 × 32-bit) | **6.594 ms/batch (412.1 µs/CB)** | **0.464 ms/batch (29.0 µs/CB)** | **14.2× faster** |

Four stable 20-round runs per group (per-run medians, ms/batch):
- 16 KiB staged: 1.294, 1.274, 1.342, 1.294; zero-copy: 0.403, 0.399, 0.411, 0.422.
- 256 KiB staged: 6.467, 6.511, 6.676, 7.040; zero-copy: 0.487, 0.465, 0.463, 0.435.

Runtime counters for the run: `staged_copies = 0` and `zero_copy_bindings = 960` at 16 KiB and 256 KiB
(per 20-round group; 3 bindings × 16 CB × 20 rounds), `vmid_refusals = 0`, `failed = 0`, all 1280 submissions
completed, **100% bit-exact**, all five fault counters `0`, **WindowServer PID 204 unchanged**.

**RADV Metal reference** (same process `MTLCommandBuffer` async 16-CB batch, 20 rounds, live
`NVMTLDriver.bundle` with `NVMTL_COMPUTE_BACKEND=radv`, `NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` wave32 token):
`tools/native_compute_radv_async16_bench.mm` reports 16 KiB **0.907 ms/batch (56.7 µs/CB)** and 256 KiB
**0.905 ms/batch (56.6 µs/CB)** (three runs: 16 KiB 1.060/0.841/0.907, 256 KiB 0.905/0.881/0.932); the existing
`tools/native_compute_metal_e2e.mm --iters 20` independently reports **0.894 ms/batch (55.9 µs/CB)**.

| size | RADV Metal (reference) | native staged | native zero-copy | zero-copy vs RADV |
| --- | --- | --- | --- | --- |
| 16 KiB | 0.907 ms (56.7 µs/CB) | 1.294 ms (80.9 µs/CB) | **0.407 ms (25.4 µs/CB)** | **2.23× faster** |
| 256 KiB | 0.905 ms (56.6 µs/CB) | 6.594 ms (412.1 µs/CB) | **0.464 ms (29.0 µs/CB)** | **1.95× faster** |

The measured copy gap on the Metal API path was 1.975 ms/batch (Stage 2D §9.9); the zero-copy runtime removes the
staging copies entirely (`staged_copies == 0`) and now beats RADV at both payload sizes in the direct native
harness. What remains is the per-CB native submission overhead (~25–29 µs/CB at 16–256 KiB), not copy cost.

---

## 5. Atomic deployment checklist — **OWNER APPROVAL REQUIRED, NOT PERFORMED**

P0 changes `NVMTLDriver.bundle` only (userspace). Do not run any step below without explicit owner approval. Never
overwrite or `codesign` in place on the live bundle; never touch EFI, NVRAM, SIP, AMFI, `PhxBringup` or `PhxAccel`.

1. **Preflight (read-only).** Confirm `euid=501`, `ioreg -rn PhxBringup | grep phx-build` == 36, all five
   `sysctl debug.phx_*` == 0, `pgrep -x WindowServer` PID recorded, and record the live bundle CDHash
   (`codesign -dv` / `tools/security/gen-cdhash-manifest.py --check`).
2. **Stage and sign (never in place).**
   ```sh
   rm -rf /tmp/nvmtl-p0-stage && mkdir -p /tmp/nvmtl-p0-stage
   nice -n 15 env OUT=/tmp/nvmtl-p0-stage/build \
       DRIVER_OUT=/tmp/nvmtl-p0-stage/NVMTLDriver.new sh src/nmplugin/build.sh
   codesign --force --sign - /tmp/nvmtl-p0-stage/NVMTLDriver.new
   codesign --verify --strict /tmp/nvmtl-p0-stage/NVMTLDriver.new
   otool -L /tmp/nvmtl-p0-stage/NVMTLDriver.new
   nm -u   /tmp/nvmtl-p0-stage/NVMTLDriver.new | grep -E 'nvmtl|phxn'   # must print nothing
   shasum -a 256 /tmp/nvmtl-p0-stage/NVMTLDriver.new
   ```
3. **Backup and rollback script.** Copy the live bundle to a timestamped private directory
   (`/private/var/db/nullarc-p0-<stamp>/NVMTLDriver.prev`) and write a rollback script that restores it with the
   same atomic swap and trust regeneration described in step 6. Verify `sh -n` on it. Keep it intact.
4. **Atomic swap (`renamex_np(RENAME_SWAP)`).** Place the signed new binary in a staging directory on the same
   volume as the live bundle, then atomically swap the two `Contents/MacOS/NVMTLDriver` files (never
   `cp` over the live file and never `codesign` it in place — WindowServer `SIGBUS`):
   ```sh
   LIVE=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver
   # (confirm LIVE from the live load log / release record before running)
   LIVE="$LIVE" STAGED=/tmp/nvmtl-p0-stage/NVMTLDriver.staged /usr/bin/python3 - <<'PY'
   import ctypes, os
   libc = ctypes.CDLL(None)
   RENAME_SWAP = 2
   live = os.environ["LIVE"]; staged = os.environ["STAGED"]
   rc = libc.renamex_np(staged.encode(), live.encode(), RENAME_SWAP)
   if rc != 0: raise OSError(ctypes.get_errno(), "renamex_np(RENAME_SWAP) failed")
   PY
   ```
5. **Regenerate trust state (preserving all 5 AuxKC kexts).**
   ```sh
   tools/security/gen-cdhash-manifest.py --emit-trust-list-kext <NMTrustList.kext dir>
   # rebuild AuxKC preserving every existing kext (count must remain 5), as in §9.8/§9.9
   ```
   `nvrm610.conf` (if edited) must be written strictly in place to preserve its hardlink inode.
6. **Post-swap verification.** Confirm `kKextBuild == 36`, all five `debug.phx_*` == 0, WindowServer PID unchanged,
   and run the scoped Metal verification with the wave32 interlock (`NVMTL_COMPUTE_BACKEND=native`,
   `NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` carrying the wave32 token, `NVMTL_ALLOW_NN` only for an exact
   process name if needed). Check `native_compute_metal_e2e` reports zero-copy buffers bound (`is_native_backed`)
   and `staged_copies == 0` for the 16-CB async batch, bit-exact output, and default `core` paths unchanged.
   Any fault-counter or WindowServer drift aborts immediately (exit 9); do not retry.
7. **One-step rollback.** Run the prepared rollback script: atomic `RENAME_SWAP` of the saved bundle, re-run
   `gen-cdhash-manifest.py --emit-trust-list-kext`, rebuild AuxKC preserving all 5 kexts, then re-sample
   `debug.phx*` and the WindowServer PID. No reboot and no NVRAM reset without separate owner approval.
