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

## 6. Objective-C Opt-In Hook Layer

`NVMTLObjects.h` includes only `nvmtl_native_metal_bus_objc.h` (plain C types,
no bus subsystem headers). The bridge implementation lives in
`nvmtl_native_metal_bus.c` behind a mutex-protected global state with an atomic
default-OFF fast flag and device reference counting:

- **Lifecycle:** `NVMTLDevice -initWithAcceleratorPort:` calls
  `nvmtl_native_bus_objc_device_init()` after successful device bring-up;
  `-dealloc` calls `nvmtl_native_bus_objc_device_dealloc()`. The bus, configured
  transport, and bridge state are destroyed when the last device reference is
  released.
- **Transport configuration:** `nvmtl_native_bus_objc_configure_transport_raw()`
  accepts a size-checked copy of `nvmtl_native_transport_ops` (queried via
  `nvmtl_native_bus_objc_transport_ops_size()`) and validates all eight
  callbacks (`bo_alloc`, `bo_free`, `bo_import_iosurface`, `submit_ib`,
  `query_fence`, `wait_fence`, `query_device_caps`, `reset_or_quarantine`)
  before creating the bus. It returns `ERR_DISABLED` when not opted in and
  `ERR_INVALID` for any incomplete/mismatched vtable.
- **Read-only hooks:** `nvmtl_native_bus_objc_is_enabled()`,
  `bus_is_active()`, `is_quarantined()`, `get_diag()`, and `get_telemetry()`
  expose lifecycle state, routing counters, and mirrored bus counters without
  exposing internal bus pointers to Objective-C code.
- **Gated entry points:**
  - Argument Buffers: `setArgumentBuffer:offset:`, `setBuffer:offset:atIndex:`
  - Function Constants: `newFunctionWithName:constantValues:error:`
  - Queries: `resolveCounterRange:`, `nvmtl_sample_counter`, `resolveCounters:inRange:...`
  - Blit: buffer copy, buffer fill, blit fences, counter resolve
  - Fences: Blit/Render/Compute `updateFence:` / `waitForFence:`
  - Heaps: `newBufferWithLength:options:`, `newTextureWithDescriptor:`
  - Present: `nvmtlRecordDrawable:presentation:`
  - ICB: `indirectComputeCommandAtIndex:`, `indirectRenderCommandAtIndex:`
  - Events: command-buffer `encodeSignalEvent:value:` / `encodeWaitForEvent:value:`,
    `NVMTLEvent` / `NVMTLSharedEvent -setSignaledValue:`

When a gate returns `REJECT`, Objective-C fails closed cleanly:

- Command encoders record an `MTLCommandBufferErrorInternal` encoding error
  via `nvmtlRecordEncodingError:` and return without encoding;
- Factory methods (`newBufferWithLength:options:`, `newTextureWithDescriptor:`,
  ICB command accessors, `resolveCounterRange:`) return `nil`;
- `newFunctionWithName:constantValues:error:` returns `nil` and populates the
  caller's `NSError *` (domain `"NVMTL"`, code `5`);
- Argument-encoder bindings and event host signals return without mutating
  state.

**Current live ObjC capability classification:** In this offline increment the
ObjC entry hooks do not yet encode Metal objects directly through bus BOs, so
they classify the operation as `supported = 0` (`UNSUPPORTED_OP`) while still
invoking `nvmtl_native_bus_route_decision()` whenever the opt-in bus is active.
The resulting behavior is deterministic and safe: non-strict mode returns
`PASSTHROUGH` with a `FALLBACK_UNSUPPORTED` decision and leaves the existing
RADV/native paths untouched; strict mode returns `REJECT` (`STRICT_FAIL_CLOSED`);
once a live ObjC-to-bus encode bridge marks an operation `supported = 1` with
valid state, the same gates return `NATIVE_OK` (verified by the bridge tests
and the C facade tests).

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

### Exact Offline Verification Results

| Command | Result |
| --- | --- |
| `nice -n 15 make check-native-metal-bus-compile` | `OK (2 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)` |
| `nice -n 15 make -j2 test-native-metal-bus` | `test_native_metal_bus: 549 passed, 0 failed` (ASan + UBSan, `ASAN_OPTIONS=detect_leaks=0`) |
| `nice -n 15 make check-nmplugin-compile` | `OK` (`NVMTLDevice.m + nvmtl_vk.c` syntax-only); 0 new warnings attributable to the modified files (baseline 404 pre-existing warnings unchanged) |
| Temp-dir `OUT=<mktemp>/build DRIVER_OUT=<mktemp>/NVMTLDriver.new nice -n 15 src/nmplugin/build.sh <Vulkan-Headers>/include`, cleaned up | `built <tmp>/NVMTLDriver.new` |
| `python3 -B .github/scripts/privacy_audit.py` | `0 violations` |

### Reproduce Offline

```sh
nice -n 15 make check-native-metal-bus-compile
nice -n 15 make -j2 test-native-metal-bus
nice -n 15 make check-nmplugin-compile

# Temp-dir bundle compile/link check (never writes the workspace or live paths):
TMP=$(mktemp -d)
OUT="$TMP/build" DRIVER_OUT="$TMP/NVMTLDriver.new" \
  nice -n 15 src/nmplugin/build.sh <path-to-Vulkan-Headers>/include
rm -rf "$TMP"

python3 -B .github/scripts/privacy_audit.py
```
