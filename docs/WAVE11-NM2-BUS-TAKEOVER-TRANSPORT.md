# Wave 11 W11-NM2 — Submit-Capable Shared VMID-B Bus Transport & TAKEOVER Closure

**Status:** Offline implementation & ASan/UBSan + Python regression verified. Live Radeon 780M (`gfx1103`) hardware probe verification is **pending owner-authorized staging**.

## 1. Root Cause from Wave 10B Stage S2 Live Evidence

During Wave 10B Stage S2 on the live Radeon 780M host, `metal_native_bus_takeover_probe --live` under `NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1 NVMTL_COMPUTE_BACKEND=native` recorded all 8 blit operations (`b2t=1 t2b=1 t2t=1 sync=3`), `MTLEvent` signal/wait, and `MTLFence` update/wait with `malformed_ib=0` and `invalid_bo=0`, but failed closed at submit time:

- **Primary root cause (`transport_source=1 RADV_BORROWED`, `bus_takeover_commits=0`, `bus_takeover_fallbacks=2`, `submits_fail_transport=2`):**
  `NVMTLDevice.m` calls `nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED, ...)` after `nvmtl_vk_init()`. Because RADV had already adopted its PhxBringup `'N48N'` connection (`nvmtl_ss_connection() != 0`), `nvmtl_native_bus_objc_production_wire()` built a `RADV_BORROWED` transport (`borrowed_conn=1`). `nvmtl_native_phx_transport.c::tr_op_submit_ib_locked()` intentionally rejects `borrowed_conn` (`NVMTL_NATIVE_ERR_INVALID`) to avoid RADV lock/ticket collisions and cross-VMID faults.
- **Secondary 1 (`native bus: event setSignaledValue: fail-closed reject`, `routing_rejects=1`):**
  When a command buffer encoded `encodeSignalEvent:event value:1` onto the bus (`signaled_value=1, completed_value=0`) and then fell back to RADV, RADV's completion path invoked `[event setSignaledValue:1]`. The bus routed that through strict monotonic `nvmtl_sync_host_signal()`, which rejected `value <= signaled_value` with `ERR_MONOTONIC`, and never wrote host-signaled values into the CPU-mapped `sync_bo` slot for live GPU `WAIT_REG_MEM64`.
- **Secondary 2 (`expected_contract=radv_fallback` under `NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1` alone):**
  `nvmtl_vk_native_any_optin_process()` did not include `NVMTL_NATIVE_BUS_TAKEOVER=1`, so `_nativeBuf` VMID-B backing was not allocated unless `NVMTL_COMPUTE_BACKEND=native` was also set; `tools/metal_native_bus_takeover_probe.m` mirrored that check in `probe_native_vmidb_hint()`.
- **Additional live-path findings closed offline:**
  - `NVMTLTexture` `getBytes:` / `replaceRegion:` read/wrote VMID-A Vulkan images without bracketing buffer-backed textures (`_backBuf->_nativeBuf`) with `nvmtl_vk_native_buf_before_radv()` / `nvmtl_vk_native_buf_after_radv()`, which would read stale VMID-A zeros after a VMID-B bus TAKEOVER write.
  - `nvmtl_native_bus_objc_encode_event_signal()` emitted `NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS` (`0x00000528`) instead of `NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH` (`0x06603514` on GFX11 MEC / `0x0670F514` on GFX), risking missing GL2 writeback before downstream `WAIT_REG_MEM64`.
  - `NVMTLBlitCommandEncoder` `copyFromBuffer:` / `fillBuffer:` did not call `nvmtl_native_bus_note_gate()` on `PASSTHROUGH`, and `NVMTLCommandBuffer commit` did not drain prior RADV work or manage `_nativeBuf` acquire/release + event signal replay around bus TAKEOVER.

## 2. Design: Shared VMID-B Submit-Capable Transport (`VMIDB_SHARED`)

Each `IOServiceOpen(PhxBringup, 'N48N')` user client owns a distinct kernel `vmid_` GPUVM page table (`PhxNativeClient`). Every Metal `_nativeBuf` created by `nvmtl_vk_native_buf_create()` lives in `g_native_phxn`'s `vmid_` (the same VMID-B connection already proven fault-free by Native Compute P3). Opening a separate `OWNED_SYSTEM` connection for the unified bus would create a different GPUVM page table and page-fault on `_nativeBuf` addresses; submitting on RADV's `nvmtl_ss_connection()` would collide with RADV's VMID-A space and ticket state.

W11-NM2 introduces a clean submit-capable shared transport mode (`NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED = 6`, offline test counterpart `VMIDB_SHARED_MOCK_IOKIT = 7`):

1. **Explicit ownership vs. submit capability (`nvmtl_native_phx_transport.[hc]`):**
   - Splits transport flags into `owns_conn` and `submit_capable`.
   - `nvmtl_phx_transport_create_borrowed[_with_ops]()` keeps `owns_conn=0, submit_capable=0` (strictly fail-closed on `submit_ib`).
   - `nvmtl_phx_transport_create_shared_submit[_with_ops]()` runs with `owns_conn=0, submit_capable=1` on the existing VMID-B `g_native_phxn` connection (`nvmtl_vk_native_phxn_connection()`):
     - Runs `HELLO` + `QUERYINFO` and allocates 2 dedicated contexts (`GFX` + `COMPUTE`, disjoint from `g_native_phxn`'s `ctx_[1]` out of `PHXN_MAX_CTX=64`).
     - Places all bus BOs (ring/IB/fence/sync/scratch) in the top quarter of the canonical low VA range (`va_low_first + (span / 4) * 3`), strictly disjoint from both `g_native_phxn`'s base allocator and borrowed IOSurface mid-window mappings while sharing the exact same GPUVM page table as every `_nativeBuf`.
     - Teardown frees bus BOs and the 2 bus contexts, and never calls `IOServiceClose` on `g_native_phxn`.
2. **Opt-in wiring (`nvmtl_native_metal_bus_objc.[hc]`, `nvmtl_vk.c`, `nvmtl_native_driver.h`):**
   - `nvmtl_vk_native_bus_takeover_optin_process()` returns `1` iff `!nvmtl_vk_native_fallback_forced()` and `NVMTL_BACKEND=native` and `NVMTL_NATIVE_BUS_TAKEOVER=1` (default `0`), and is included in `nvmtl_vk_native_any_optin_process()`.
   - When `NVMTL_NATIVE_BUS_TAKEOVER=1` is active under `NVMTL_BACKEND=native`, `nvmtl_native_bus_objc_production_wire()` resolves `RADV_BORROWED` to `VMIDB_SHARED` using `nvmtl_vk_native_phxn_connection()` (strong symbol in `nvmtl_vk.c`, weak `0` default for standalone offline C links). Shadow-only mode (`NVMTL_BACKEND=native` without `TAKEOVER=1`) remains on `RADV_BORROWED` / `OWNED_SYSTEM`; default-OFF (`NVMTL_BACKEND` unset/`radv`) performs zero IOKit or bus work.
3. **Safe host `setSignaledValue:` + `sync_mem_cpu` writeback (`nvmtl_native_sync.[hc]`, `nvmtl_native_core_runtime.[hc]`, `nvmtl_native_metal_bus.[hc]`):**
   - Preserves strict monotonic `nvmtl_sync_host_signal()` / `nvmtl_native_bus_host_signal_event()`.
   - Adds `nvmtl_sync_host_complete_or_signal()` and `nvmtl_native_bus_host_signal_event_safe()`: advances forward signals (`value > signaled_value`), retires encoded-but-fallback events (`completed_value < value <= signaled_value`) cleanly without `ERR_MONOTONIC`, and treats already-completed values (`0 < value <= completed_value`) as idempotent `OK`.
   - Stores `sync_mem_cpu` / `sync_mem_size` on `nvmtl_native_core_runtime` and atomically writes (`__ATOMIC_RELEASE`) host-signaled 64-bit timeline values into the mapped `sync_bo` slot so live GPU `WAIT_REG_MEM64` observes host signals.
   - Emits `NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH` for bus GPU `encodeSignalEvent:value:` so GL2 writes flush before downstream `WAIT_REG_MEM64`.
4. **Coherent TAKEOVER commit & buffer-backed texture readback (`NVMTLObjects.m`):**
   - Drains prior RADV command buffers on the queue, checks earlier uncommitted reservations, acquires/releases deduplicated `_nativeBuf`s across `_resources` / `_parts`, clears stale G79 wait state, and replays recorded `MTLEvent` signals on successful EOP completion.
   - Brackets `NVMTLTexture` `getBytes:` / `replaceRegion:` with `nvmtl_vk_native_buf_before_radv()` / `nvmtl_vk_native_buf_after_radv()` whenever `root->_backBuf->_nativeBuf` is present.
5. **Opt-in telemetry summary logging & probe contract (`nvmtl_native_metal_bus_objc.[hc]`, `tools/metal_native_bus_takeover_probe.m`):**
   - Adds `transport_source` and `submits_fail_transport` to `nvmtl_native_bus_objc_telemetry` / `nvmtl_native_bus_objc_diag` and `nvmtl_native_bus_objc_format_stats()`.
   - Prints a single `NVMTL_NATIVE_BUS_SUMMARY` line on `stderr` at device teardown / process exit (`atexit` for singleton device CLIs) only when `NVMTL_BACKEND=native` and (`NVMTL_NATIVE_BUS_LOG=1` or `NVMTL_NATIVE_BUS_TAKEOVER=1`, suppressible via `NVMTL_NATIVE_BUS_LOG=0`; silent when default-OFF or shadow-only).
   - Updates `tools/metal_native_bus_takeover_probe.m` so `NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1` alone reports `native_vmidb_hint=1` and `current_expectation=native_bus_takeover`.

## 3. Offline Verification Scope

- **ASan/UBSan C suites:**
  - `test-native-bus-phx-bridge`: verifies `VMIDB_SHARED_MOCK_IOKIT` lifecycle (`HELLO` + `QUERYINFO` + 2 bus contexts alongside pre-existing `ctx_[1]`, top-quarter VA isolation, 2 consecutive TAKEOVER commits with `submits_fail_transport=0`, clean host completion replay with `routing_rejects=0`, teardown freeing bus BOs + bus contexts without closing the shared connection or touching `ctx_[1]`), fail-closed zero-connection rejection, and `MOCK_IOKIT` borrowed rejection telemetry.
  - `test-native-metal-bus`: verifies `nvmtl_native_bus_host_signal_event_safe()` + mapped `sync_mem_cpu` 64-bit writeback, GFX11 MEC `EOP_CACHE_FLUSH` (`0x06603514`) emission, idempotent/fallback host `setSignaledValue:` with `routing_rejects=0`, and `NVMTL_NATIVE_BUS_LOG` / `NVMTL_NATIVE_BUS_SUMMARY` gating and formatting.
  - `test-native-scratch-heap-sync`: preserves all strict monotonic sync invariants.
- **Python contract & probe suites:**
  - `test_native_bus_transport_init_contract.py` and `test_metal_native_bus_takeover_probe.py` (including standalone `NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1` dry-run contract).
- **Full offline CI, driver bundle link, and privacy audit:**
  - `python3 tools/nullarc_offline_ci.py --jobs 2`
  - `sh src/nmplugin/build.sh` (verifies strong linkage of `_nvmtl_vk_native_phxn_connection` and all new symbols)
  - `python3 .github/scripts/privacy_audit.py --diff origin/main...HEAD`

## 4. Pending Live Hardware Acceptance (Not Executed Offline)

Offline verification does **not** authorize a live hardware acceptance claim. After PR review and owner-approved staging of `NVMTLDriver.bundle` onto the Radeon 780M host, run the authorized live probe under:

1. `NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1` (standalone TAKEOVER without `NVMTL_COMPUTE_BACKEND=native`), and
2. `NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1 NVMTL_COMPUTE_BACKEND=native`

and confirm on `stderr` / probe output: `transport_source=6 (VMIDB_SHARED)`, `bus_takeover_commits=2`, `bus_takeover_fallbacks=0`, `submits_fail_transport=0`, `routing_rejects=0`, bit-exact buffer & texture readback, and zero GPUVM faults.
