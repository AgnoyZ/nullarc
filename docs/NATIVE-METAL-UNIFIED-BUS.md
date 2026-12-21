# Unified Opt-In Native Metal Execution Bus (Item 191 / P9-1)

This document describes the pure-C11 unified Native Metal execution bus
(`src/nmplugin/nvmtl_native_metal_bus.h`, `src/nmplugin/nvmtl_native_metal_bus.c`,
and its Objective-C bridge `src/nmplugin/nvmtl_native_metal_bus_objc.h`) plus
the surgical opt-in routing hooks in `NVMTLDevice.m` / `NVMTLObjects.m`.

The bus unifies every standalone zero-RADV Native Metal subsystem merged in the
P7/P8 waves behind one opt-in device / queue / command-buffer lifecycle with
structured routing verdicts, read-only telemetry, and a fail-closed quarantine
contract.

> **Offline Verification Boundary:** Every test and build verification described
> here runs strictly offline on CPU with synthetic MIT fixtures and the
> deterministic in-memory `nvmtl_native_mock_transport`. There are **zero**
> IOKit calls, **zero** live GPU submissions, and **zero** live system mutations
> (no `/System`, `/Library`, `/Users/Shared/phx-v2`, EFI, NVRAM, AuxKC,
> `nvrm610.conf`, or `NMTrustList.kext` writes). `kKextBuild` remains `36` and
> `src/phxbringup/v2/PhxV2Tables.h` is untouched. Offline validation never
> authorizes a live hardware acceptance claim.

---

## 1. Default-OFF Zero-Regression Guarantee

When `NVMTL_BACKEND` is unset, empty, or `radv` (the default):

- `nvmtl_native_bus_is_enabled()` returns `0` and
  `nvmtl_native_bus_create()` fails with `NVMTL_NATIVE_BUS_ERR_DISABLED` without
  allocating host memory or transport BOs.
- `NVMTLDevice` init calls `nvmtl_native_bus_objc_device_init()` once, which
  parses the environment into static bridge state with stack storage only
  (`getenv` + fixed-size copies), sets the bridge enabled flag to `0`, and
  allocates nothing.
- Every ObjC entry hook checks the bridge's lock-free
  `nvmtl_native_bus_objc_is_enabled()` flag (default `0`) and returns
  immediately, so 100% of the existing RADV, native-compute, and native-render
  behavior runs untouched.
- No bus handle, core runtime, transport callback, scratch/heap BO, or queue is
  initialized.

Opt-in requires `NVMTL_BACKEND=native` (case-insensitive) or `NVMTL_BACKEND=1`.
A bus handle is still only created after an explicit, complete
`nvmtl_native_bus_objc_configure_transport_raw()` call; the bridge never creates
a live GPU/IOKit transport on its own.

---

## 2. File Map

| File | Role |
| --- | --- |
| `src/nmplugin/nvmtl_native_metal_bus.h` | Pure-C11 public facade: config/env parsing, lifecycle, resources, heaps, command buffers, sync, argument buffers, function constants, compute, blit, render extensions, multi-pass, IOSurface present, ICB, occlusion/timestamp queries, routing verdict + counters. |
| `src/nmplugin/nvmtl_native_metal_bus.c` | Pure-C11 implementation composing the P7/P8 subsystems over `nvmtl_native_core_runtime`, plus the C implementation of the Objective-C bridge declared in `nvmtl_native_metal_bus_objc.h`. |
| `src/nmplugin/nvmtl_native_metal_bus_objc.h` | Self-contained ObjC-safe bridge header (plain C types only) for `NVMTLDevice.m` / `NVMTLObjects.m`. Kept separate from `nvmtl_native_metal_bus.h` because `NVMTLObjects.h` already transitively includes `nvmtl_compute_backend.h`, whose enumerators collide with `nvmtl_native_device.h`. |
| `src/nmplugin/NVMTLObjects.h` | Includes the ObjC-safe bridge header. |
| `src/nmplugin/NVMTLDevice.m` | Calls `nvmtl_native_bus_objc_device_init()` at successful device init and `nvmtl_native_bus_objc_device_dealloc()` in `dealloc`. |
| `src/nmplugin/NVMTLObjects.m` | Surgical opt-in routing gates at Blit, Event, Fence, Heap, Present, ICB, Query, ArgumentBuffer, and FunctionConstants entry points, plus fail-closed `NSError` / command-buffer encoding error reporting. |
| `tests/test_native_metal_bus.c` | 13-group ASan + UBSan offline suite using synthetic MIT fixtures and the in-memory mock transport. |
| `Makefile` | Adds `build/tests/test_native_metal_bus`, `check-native-metal-bus-compile`, `test-native-metal-bus`, and registers both in `NATIVE_METAL_ALL_TARGETS`. |
| `src/nmplugin/build.sh` | Compiles and links `nvmtl_native_metal_bus.o` into the plugin bundle beside the existing standalone C11 units. |

---

## 3. Composed Subsystems

The unified bus keeps each P7/P8 module standalone while composing it behind one
bus handle and one command-buffer lifetime (EOP pinning, deferred retirement,
and quarantine):

| Subsystem | Foundation Composed | Unified Bus Facade |
| --- | --- | --- |
| Core runtime | `nvmtl_native_core_runtime`, `nvmtl_native_device`, `nvmtl_native_cmdsched`, `nvmtl_native_isa_cache`, `nvmtl_native_scratch`, `nvmtl_native_heap`, `nvmtl_native_sync` | `nvmtl_native_bus_create` / `destroy`, `poll` / `wait`, resource registry (`bo_alloc`, `bo_unref`, `register_external_bo`, `unregister_resource`, `find_resource_by_va`), heap bridge, command-buffer lifecycle, event/fence sync bridge, pipeline resolve/release |
| Blit | `nvmtl_native_blit` | `blit_fill_buffer`, `blit_copy_buffer`, `blit_copy_buffer_to_texture`, `blit_copy_texture_to_buffer`, `blit_copy_texture_to_texture`, `blit_generate_mipmaps`, `blit_synchronize_resource` |
| Argument buffers + Function constants | `nvmtl_native_argbuf`, `nvmtl_native_funcconst` | `argbuf_validate_residency`, `argbuf_bind_buffer`, `pipeline_resolve` (folds function-constant specialization into the canonical 256-bit ISA cache key) |
| Compute | `nvmtl_pm4_compute`, core runtime pipeline/scratch binding | `compute_dispatch` |
| Extended render + Present | `nvmtl_pm4_gfx11_render_ext`, `nvmtl_native_present_iosurface` | `render_ext_cb0`, `render_ext_msaa_state`, `render_ext_msaa_restore_1x`, `render_ext_resolve`, `render_ext_num_instances`, `render_ext_draw_offsets`, `render_ext_indirect_draw`, `present_record` |
| Multi-pass render | `nvmtl_native_render_multipass` + G1/G2 runtimes | `render_multipass` |
| ICB | `nvmtl_native_icb` | `icb_execute` |
| Occlusion / timestamp queries | `nvmtl_native_query` | `occlusion_begin`, `occlusion_end`, `counter_timestamp`, `counter_pipelinestat`, `query_resolve_occlusion`, `query_resolve_timestamps` |

---

## 4. Environment & Configuration

| Variable | Values | Default | Purpose |
| --- | --- | --- | --- |
| `NVMTL_BACKEND` | `native` (case-insensitive) or `1` | unset / `radv` = OFF | Master opt-in gate for the unified native bus. Any other value stays OFF. |
| `NVMTL_NATIVE_BUS_CACHE_DIR` | absolute/relative path | empty | Optional ISA disk cache directory passed to the core runtime; enables atomic cache persistence/prewarm when set. |
| `NVMTL_NATIVE_BUS_SHADOW_DIFF` | `1`/`true`/`yes`/`on` | `0` | Enables shadow pixel-diff telemetry in the bus/render shadow-diff path. |
| `NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED` | `1`/`true`/`yes`/`on` | `0` | Converts unsupported fallbacks (and unconfigured opt-in calls) into explicit `REJECT_INVALID` fail-closed verdicts. |
| `NVMTL_NATIVE_BUS_TAKEOVER` | `1` | `0` | When `1`, a finished command-buffer bus session that recorded only non-shadow operations is ended and committed to the configured transport (submit to the PM4 scheduler). Default `0` keeps RADV authoritative: sessions are fully validated/encoded into the bus IB but discarded at command-buffer commit, so nothing executes twice. |
| `NVMTL_NATIVE_BUS_PRESENT` | `1` | `0` | Opt-in for the unified-bus present epilogue on `NVMTLCommandBuffer -nvmtlRecordDrawable:presentation:`. Requires a valid VMID-B drawable backing (IOSurface ID, GPU VA, nonzero share cookie, 256-byte aligned pitch); otherwise the gate falls back cleanly to RADV (or rejects under strict mode). |

`nvmtl_native_bus_env_parse_value()` is a pure, NULL-safe parser (used by
tests), and `nvmtl_native_bus_parse_env()` reads the process environment once
per device lifetime through the ObjC bridge. Re-parsing occurs only after the
final `NVMTLDevice` reference is deallocated.

---

## 5. Structured Routing Verdict & Fail-Closed Contract

`nvmtl_native_bus_route_decision()` evaluates in strict order:

1. Bus missing/disabled -> `REJECT_INVALID` (`DISABLED`).
2. Quarantined device/queue -> `REJECT_QUARANTINED` (`QUARANTINED`), incrementing
   `bus_quarantine_rejects`.
3. Unsupported operation:
   - non-strict -> `FALLBACK_UNSUPPORTED` (caller uses existing RADV path),
     incrementing `bus_fallbacks`;
   - strict -> `REJECT_INVALID` (`STRICT_FAIL_CLOSED`), incrementing
     `bus_invalid_rejects`.
4. Invalid argument/state -> `REJECT_INVALID` with the supplied reason hint
   (default `INVALID_ARG`), incrementing `bus_invalid_rejects`.
5. Otherwise -> `NATIVE_OK` (`NONE`) and the native subsystem executes; each
   successful operation increments its subsystem counter (`bus_blit_ops`,
   `bus_compute_ops`, `bus_render_ops`, `bus_present_ops`, `bus_icb_execs`,
   `bus_query_samples`, `bus_argbuf_residency_checks`,
   `bus_funcconst_specializations`, `bus_mp_submits`, `bus_render_ext_ops`,
   `bus_events_*`, `bus_fences_*`, etc.).

Every mutating API validates state, capacity, residency, and range before
modifying any command-buffer IB, so rejected calls emit zero dwords and leak
nothing.

### 5.1 Quarantine Contract

Once a hang, timeout threshold, explicit quarantine, or device-lost error
latches on either queue:

- All mutating bus API calls fail closed with
  `NVMTL_NATIVE_BUS_ERR_QUARANTINED`, emit no PM4, and increment
  `bus_quarantine_rejects` (or reject routing with `REJECT_QUARANTINED`).
- Cleanup calls (`destroy`, `cmdbuf_destroy`, `bo_unref`, `unregister_resource`,
  heap destroy, argbuf/layout teardown) remain safe and leak-free so teardown
  succeeds while quarantined.
- The ObjC bridge surfaces `quarantined` in diagnostics; with a configured bus
  active, every gate rejects with `REJECT_QUARANTINED`.

---

## 6. Objective-C Opt-In Hook Layer & Production Transport Wiring

`NVMTLObjects.h` includes only `nvmtl_native_metal_bus_objc.h` (plain C types,
no bus subsystem headers). The C11 classification core lives in
`nvmtl_native_metal_bus.c` behind a mutex-protected global state with an atomic
default-OFF fast flag and device reference counting; the production transport
wiring and the live ObjC-to-bus encode bridge live in the dedicated pure-C11
module `nvmtl_native_metal_bus_objc.c` (registered in `src/nmplugin/build.sh`).

- **Lifecycle:** `NVMTLDevice -initWithAcceleratorPort:` calls
  `nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED, ...)`
  after successful device bring-up; `-dealloc` calls
  `nvmtl_native_bus_objc_device_dealloc()`. The bus, configured transport, and
  bridge state are destroyed when the last device reference is released.
- **Production transport wiring (`NVMTL_BACKEND=native` only, Wave 8A / W8-N1):**
  - `nvmtl_native_bus_objc_production_wire()` borrows the already-open
    PhxBringup `'N48N'` connection that RADV adopted (`nvmtl_ss_connection()`),
    uses an explicitly supplied connection (`EXPLICIT_BORROWED`), opens a cleanly
    owned transport (`OWNED_SYSTEM`, contexts + connection closed on teardown)
    when RADV has no adopted connection, or injects an offline
    `nvmtl_phx_iokit_ops` vtable (`MOCK_IOKIT` borrowed / `OWNED_MOCK_IOKIT`).
    It validates the ABI 1.12 / build 36 handshake + QUERYINFO, obtains
    `nvmtl_phx_transport_ops()`, and configures the unified bus through
    `nvmtl_native_bus_objc_configure_transport_raw()`.
  - System IOKit is used only after the explicit `allow_system_iokit` opt-in
    (`NVMTLDevice` passes `1`; disabled/default processes return before any
    transport work). Borrowed transports never close RADV's connection; owned
    transports allocate both queue contexts and close their own connection once.
    The wire lifecycle is serialized by an init mutex, and a failed re-wire
    leaves the previous bus/transport intact.
  - Any failure (no permitted transport, kernel open failure, handshake/ABI drift,
    incomplete vtable, BO allocation failure) fails closed back to RADV,
    increments `transport_failures` in `nvmtl_native_bus_objc_diag`, and leaves
    `bus_created=0` with `transport_source = NONE` and no bus active. Diagnostics
    and session counters restart per device lifetime on teardown.
  - Teardown is installed as a hook on the pure-C11 bus core so the bus module
    stays transport-free: the bus is destroyed before the owned/borrowed
    transport, then the transport releases every still-live BO (and closes its
    own connection/contexts only when owned).
- **Transport configuration:** `nvmtl_native_bus_objc_configure_transport_raw()`
  accepts a size-checked copy of `nvmtl_native_transport_ops` (queried via
  `nvmtl_native_bus_objc_transport_ops_size()`) and validates all eight
  callbacks (`bo_alloc`, `bo_free`, `bo_import_iosurface`, `submit_ib`,
  `query_fence`, `wait_fence`, `query_device_caps`, `reset_or_quarantine`)
  before creating the bus. It returns `ERR_DISABLED` when not opted in and
  `ERR_INVALID` for any incomplete/mismatched vtable.
- **Read-only hooks:** `nvmtl_native_bus_objc_is_enabled()`,
  `bus_is_active()`, `is_quarantined()`, `get_diag()`, and `get_telemetry()`
  expose lifecycle state (`transport_source`, `takeover_enabled`,
  `transport_failures`, `sessions_opened/committed/discarded`), routing
  counters, and mirrored bus counters without exposing internal bus pointers
  to Objective-C code.

### 6.1 Live ObjC capability classification (23 gate sites)

Every gate now calls the corresponding `nvmtl_native_bus_objc_encode_*()`
entry point with real Metal arguments. The shared decision flow is:

1. Not enabled -> `PASSTHROUGH` (`DISABLED`), zero bus work.
2. Invalid argument/range/state -> `REJECT` (`INVALID_ARG` / `OUT_OF_RANGE`).
3. Not natively representable (no native VMID-B backing, opt-in present
   disabled, unsupported function-constant type, etc.) -> non-strict
   `PASSTHROUGH` (`FALLBACK_UNSUPPORTED`), strict `REJECT`
   (`STRICT_FAIL_CLOSED`).
4. Bus subsystem rejects (capacity, residency, ICB/query error, ...) or
   quarantined -> `REJECT` with the mapped reason (`REJECT_QUARANTINED` when
   quarantined).
5. Otherwise the operation is encoded into a per-command-buffer bus session
   (`NATIVE_OK`, supported = 1), and the matching bus subsystem + telemetry
   counters advance.

Sessions are keyed by `(command-buffer, queue)`; the GFX queue covers render,
fences/events and present, the COMPUTE queue covers blit copy/fill and compute
queries. `NVMTLCommandBuffer -commit` / `-dealloc` call
`nvmtl_native_bus_objc_session_finish(token, 0)`: default mode validates and
encodes into the bus IB, then discards the session so RADV remains
authoritative; with `NVMTL_NATIVE_BUS_TAKEOVER=1` a healthy, non-shadow session
with at least one recorded operation is ended and committed to the transport.

| # | Family | Gate sites (`NVMTLObjects.m`) | Native encoding / fail-closed rule |
| --- | --- | --- | --- |
| 1 | ArgBuf | `setArgumentBuffer:offset:` (2406) | `encode_argbuf_set`: builds/replays the Tier-2 argument-buffer layout in the bus ArgBuf module; rejects `offset + encodedLength > size` or invalid GPU VA. |
| 2 | ArgBuf | `setBuffer:offset:atIndex:` (2422) | `encode_argbuf_bind`: encodes a buffer descriptor (VA/size/offset/stride) into the bus ArgBuf module; rejects fields not described by the layout or out-of-range index/offset. |
| 3 | Funcconst | `newFunctionWithName:constantValues:error:` (2620) | `encode_funcconst_specialize`: maps the indexed `MTLFunctionConstant` values to bus `nvmtl_funcconst_table_t` and computes the specialized ISA cache key; unsupported 64-bit/bool types fall back (or strict-reject). |
| 4 | Query | `resolveCounterRange:` (2882) | `encode_query_resolve`: validates the slot range against the bridge's bus-backed counter sample buffer; OOB -> `REJECT`; requires an active sample range. |
| 5 | Query | `nvmtl_sample_counter` (2908) | `encode_query_sample`: emits a bus `counter_timestamp` into a CPU-mapped shadow sample BO and marks the session shadow-only; invalid slot/count or OOB slot -> `REJECT`. |
| 6 | Query | `resolveCounters:inRange:destinationBuffer:` (6790) | `encode_query_resolve`: validates range against the sample buffer; OOB -> `REJECT` and records the encoding error. |
| 7 | Fence | Render `updateFence:afterStages:` (4930) | `encode_fence_update` on the GFX session: creates/reuses a bus fence and emits the update; invalid fence/token -> `REJECT`. |
| 8 | Fence | Render `waitForFence:beforeStages:` (4937) | `encode_fence_wait` on the GFX session; invalid fence -> `REJECT`. |
| 9 | Fence | Compute `updateFence:` (6533) | `encode_fence_update` on the COMPUTE session. |
| 10 | Fence | Compute `waitForFence:` (6540) | `encode_fence_wait` on the COMPUTE session. |
| 11 | Fence | Blit `updateFence:` (6993) | `encode_fence_update` on the COMPUTE session. |
| 12 | Fence | Blit `waitForFence:` (7000) | `encode_fence_wait` on the COMPUTE session. |
| 13 | Heap | `newBufferWithLength:options:` (5314) | `encode_heap_alloc`: lazily creates a real bus heap BO from the `MTLHeap` size/type and records the sub-allocation; creation/allocation failure -> `REJECT` (`nil`). |
| 14 | Heap | `newTextureWithDescriptor:` (5422) | `encode_heap_alloc` with the texture size/alignment charge; failure -> `REJECT`. |
| 15 | ICB | `indirectComputeCommandAtIndex:` (5591) | `encode_icb_range`: validates `[index, index+1)` against a bus ICB buffer sized from `_cmds.count`; empty/OOB -> `REJECT` (`nil`). |
| 16 | ICB | `indirectRenderCommandAtIndex:` (5602) | Same ICB range validation for render commands. |
| 17 | Blit | `copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:` (6642) | `encode_blit_copy` on the COMPUTE session when both buffers have native VMID-B BOs (`_nativeBuf`, non-shadow/host); otherwise clean `PASSTHROUGH`; bounds/misalignment -> `REJECT`. |
| 18 | Blit | `fillBuffer:range:value:` (6670) | `encode_blit_fill` on the COMPUTE session when the buffer has a native VMID-B BO; OOB range / zero length -> `REJECT`. |
| 19 | Present | `nvmtlRecordDrawable:presentation:` (7198) | `encode_present_record` on the GFX session: requires `NVMTL_NATIVE_BUS_PRESENT=1` and a valid VMID-B drawable backing (IOSurface ID, GPU VA, nonzero share cookie, 256B-aligned pitch/VA); otherwise clean `PASSTHROUGH` (strict -> `REJECT`). |
| 20 | Event | `encodeSignalEvent:value:` (7265) | `encode_event_signal` on the GFX session: creates/reuses a bus event and records the signal; invalid value/event -> `REJECT`. |
| 21 | Event | `encodeWaitForEvent:value:` (7275) | `encode_event_wait` on the GFX session; invalid event/value -> `REJECT`. |
| 22 | Event | `NVMTLEvent -setSignaledValue:` (7526) | `encode_event_host_signal`: records the host signal into the bus event; `0` is treated as invalid non-strict fallback. |
| 23 | Event | `NVMTLSharedEvent -setSignaledValue:` (7543) | Same host-signal encoding for shared events. |

When a gate returns `REJECT`, Objective-C fails closed cleanly:

- Command encoders record an `MTLCommandBufferErrorInternal` encoding error
  via `nvmtlRecordEncodingError:` and return without encoding;
- Factory methods (`newBufferWithLength:options:`, `newTextureWithDescriptor:`,
  ICB command accessors, `resolveCounterRange:`) return `nil`;
- `newFunctionWithName:constantValues:error:` returns `nil` and populates the
  caller's `NSError *` (domain `"NVMTL"`, code `5`);
- Argument-encoder bindings and event host signals return without mutating
  state.

---

## 7. Offline Test Matrix

`tests/test_native_metal_bus.c` runs 13 groups under ASan + UBSan
(`-fsanitize=address,undefined -fno-sanitize-recover=all`):

1. `test_env_gating` — env parsing, default-OFF, disabled create allocates zero BOs.
2. `test_routing_resources_heaps` — routing verdicts, resource registry, external spans, heap allocation/aliasing/deferred free.
3. `test_sync_and_cmdbuf_lifecycle` — cross-queue events, intra-queue fences, command-buffer begin/end/commit/wait, invalid ordering.
4. `test_argbuf_funcconst_pipeline` — Tier 1/2 argument-buffer residency, binding validation, function-constant ISA key specialization, 256-bit cache correctness.
5. `test_compute_blit` — compute dispatch, buffer copy/fill, buffer/texture/mipmap blit encodings and PM4 walk validation.
6. `test_render_ext_present` — RGBA16F / 4x MSAA state/resolve, instanced/indirect draws, IOSurface present EOP handoff.
7. `test_multipass` — G1/G2 multi-pass capture, attribute ring, set0 staging, submission rollup.
8. `test_icb_bridge` — ICB compute/render expansion, inherited state, bounds/rejection.
9. `test_query_bridge` — occlusion begin/end/resolve, timestamps, pipeline-stat snapshots, calibration.
10. `test_unified_e2e` — combined graphics/compute command buffers using blit, render ext, multipass, present, ICB, queries, argument buffers, function constants, events and fences in one bus lifecycle.
11. `test_quarantine` — hang/device-lost latch, fail-closed mutating calls, safe leak-free cleanup while quarantined.
12. `test_strict_fail_closed` — strict unsupported/invalid rejection paths emit zero dwords and count invalid rejects.
13. `test_objc_bridge` — ObjC-safe bridge default-OFF env parse/diag/telemetry, raw vtable validation, device reference counting/dealloc teardown, non-strict fallback, strict reject, and `NATIVE_OK` routing with the in-memory mock transport.
14. `test_objc_encode_bridge` — Wave 7C / P10-2 production encode bridge: default-OFF zero-allocation pass-through; opt-in mock transport encoding of blit copy/fill, heap sub-allocation/free, fence update/wait, event signal/wait/host-signal, argument-buffer set/bind, function-constant specialization, ICB range, query sample/resolve, and opt-in present; invalid/OOB inputs reject; takeover commit submits to the mock transport; strict fail-closed + quarantine rejections; zero mock BOs leaked on teardown.

`tests/test_native_bus_phx_bridge.c` (target `test-native-bus-phx-bridge`) exercises
the exact production lifecycle with an injectable fake `nvmtl_phx_iokit_ops`
vtable (zero live IOKit calls): default-OFF never opens the service; mock-iokit
init → HELLO/QUERYINFO → borrowed transport → `configure_transport_raw()` →
encode → teardown releases every borrowed BO without closing the connection;
handshake failure fails closed with `transport_failures` incremented; the
RADV-borrowed path refuses to run without an adopted `nvmtl_ss_connection()`;
and the injected mock transport dispatch path commits on takeover.

### Exact Offline Verification Results

| Command | Result |
| --- | --- |
| `nice -n 15 make check-native-metal-bus-compile` | `OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)` |
| `nice -n 15 make -j2 test-native-metal-bus` | `test_native_metal_bus: 597 passed, 0 failed` (ASan + UBSan, `ASAN_OPTIONS=detect_leaks=0`) |
| `nice -n 15 make -j1 test-native-bus-phx-bridge` | `test_native_bus_phx_bridge: 36 passed, 0 failed` (ASan + UBSan, 0 live IOKit calls) |
| `nice -n 15 make check-nmplugin-compile` | `OK` (`NVMTLDevice.m + nvmtl_vk.c` syntax-only); 0 new warnings attributable to the modified files (baseline 404 pre-existing warnings unchanged) |
| `python3 -B .github/scripts/privacy_audit.py` | `0 violations` |

### Reproduce Offline

```sh
nice -n 15 make check-native-metal-bus-compile
nice -n 15 make -j2 test-native-metal-bus test-native-bus-phx-bridge
nice -n 15 make check-nmplugin-compile
python3 -B tools/nullarc_offline_ci.py --groups native-metal
python3 -B .github/scripts/privacy_audit.py
```
