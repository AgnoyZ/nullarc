# Native Metal Direct PhxBringup Transport Adapter (Item 194 / P9-4)

`src/nmplugin/nvmtl_native_phx_transport.{h,c}` binds the standalone native Metal
device/scheduler layer (`nvmtl_native_transport_ops` in
`src/nmplugin/nvmtl_native_device.h`) directly onto the PhxBringup `'N48N'`
IOKit user-client ABI (`src/phxbringup/PhxNativeABI.h`, ABI v1.12, kext build
36). It is pure C11 with zero RADV, Vulkan, or Mesa dependencies, so the native
Metal path no longer needs the RADV winsys to allocate BOs, import IOSurfaces,
or submit IBs.

## Files

| File | Purpose |
| --- | --- |
| `src/nmplugin/nvmtl_native_phx_transport.h` | Compile-time golden ABI locks, selector table/spec, handshake/VA/ABI validator API, injectable `nvmtl_phx_iokit_ops`, transport lifecycle and telemetry structs. |
| `src/nmplugin/nvmtl_native_phx_transport.c` | Selector wrappers, all 8 `nvmtl_native_transport_ops` callbacks, quarantine latching, opt-in macOS system IOKit backend. |
| `tests/test_native_phx_transport.c` | Offline ASan/UBSan suite with a stateful fake-kernel simulator (`fake_kext`) and fault injection. |
| `docs/NATIVE-METAL-PHX-TRANSPORT.md` | This document. |

## Golden ABI Lock

The adapter includes `PhxNativeABI.h` directly and mirrors the winsys wire
structs in `nvmtl_native_device.h` (`nvmtl_phxn_*`). `_Static_assert`
(`NVMTL_NATIVE_ABI_ASSERT`) verifies selector numbers, struct sizes, and field
offsets at compile time, including `kKextBuild == 36`.

`nvmtl_phx_transport_verify_abi(tr, &report)` evaluates the selector table and
struct layout fingerprints at runtime, plus the live HELLO handshake when `tr`
is non-NULL (ABI 1.12, build 36, `max_ibs=64`, `vmid=8`, granted capability
bits). Passing `tr == NULL` runs only the static golden checks.

## Selector and Operation Mapping

| `nvmtl_native_transport_ops` | PhxBringup selectors | Notes |
| --- | --- | --- |
| `create` | `HELLO (0)`, `QUERYINFO (1)`, `CTX (6) x2` | Requests `MINOR | SURFSHARE`; fail-closed on build/minor/info drift or missing/misaligned low VA window. Allocates one context per queue (GFX, Compute). |
| `bo_alloc` | `BOCREATE (3)`, `GEMVA MAP (5)`, `map_memory` | 4 KiB minimum / power-of-two alignment up to 2 MiB, 64 KiB VA stride, 48-bit canonical VA checks, kernel size/shape validation. CPU mapping only when `NVMTL_NATIVE_BO_CPU_MAPPED` is set; `RING`-only fence BOs stay unmapped. |
| `bo_free` | unmap, `GEMVA UNMAP (5)`, `BOFREE (4)` | Imported shared BOs use `SURF_SHARE RELEASE (23)` instead and never call `BOFREE`. Double free / unknown handle returns `STALE` without IOKit calls. |
| `bo_import_iosurface` | `SURF_SHARE IMPORT (23)`, `GEMVA MAP (5)` | Requires a cookie registered via `nvmtl_phx_transport_register_surface_cookie()`; imports with `PERM_READ | PERM_WRITE` only (never executable on shared BOs). |
| `submit_ib` | `SUBMIT (7)` | Routes GFX -> `PHX_AMDGPU_HW_IP_GFX`, Compute -> `PHX_AMDGPU_HW_IP_COMPUTE`; validates IB VA/dword bounds against live executable mappings and 64-bit fence VA; rejects ticket `0` / `PHXN_SEQ_LAST`. |
| `query_fence` | mapped atomic load, or `WAITSEQ (8)` | Mapped EOP slot is read with `__ATOMIC_ACQUIRE`; unmapped fence BOs fall back to WAITSEQ against the last recorded ticket (untouched queue reports 0). |
| `wait_fence` | mapped poll + `sleep_ns`, or bounded `WAITSEQ (8)` | Mapped fence memory is authoritative; unmapped fences probe with timeout 0 then bounded slices capped at `PHXN_WAIT_CAP_NS`. Monotonic deadline bounds; never spins forever. Unknown/never-submitted target on an unmapped fence fails closed with `INVALID`. |
| `query_device_caps` | cached `QUERYINFO` descriptor | Populates `nvmtl_native_device_caps` (GFX1103 CU count, wave32/64, wired budget, max IB dwords, VA windows). |
| `reset_or_quarantine` | none | Latches a local quarantine flag; after a fatal IOKit/status error or scheduler hang timeout, no further IOKit method calls are sent to the wedged client. |

Wire shapes locked in the golden table:

- `HELLO`: scalar in `[abi_version, flags]`, scalar out `[abi_version | caps | minor<<16, kext_build, max_ibs, vmid]`.
- `QUERYINFO`: struct out `struct phxn_info` (192 bytes, exact size).
- `BOCREATE`: struct in `struct phxn_gem_create_in` (32 bytes), scalar out `[handle, size, domain, bits]`.
- `BOFREE`: scalar in `[handle]`.
- `GEMVA`: struct in `struct phxn_gem_va` (64 bytes).
- `CTX`: struct in/out `struct phxn_ctx` (16 bytes).
- `SUBMIT`: struct in `struct phxn_cs_in` (32 bytes) + `struct phxn_cs_ib` (32 bytes) per IB, scalar out `[ticket]`.
- `WAITSEQ`: scalar in `[target, timeout_ns, 0]`, scalar out `[busy, retired, emitted]`.
- `SURF_SHARE`: struct in/out `struct phxn_surf_share` (96 bytes, in-band `status`).

## Error Mapping and Quarantine

| Source | Mapped status | Quarantines |
| --- | --- | --- |
| `kIOReturnNoMemory`, `phx::Status::NoMemory`, `NoResources` | `NOMEM` | no |
| `kIOReturnNoResources`, `KERN_RESOURCE_SHORTAGE`, `kIOReturnBusy`, `phx::Status::Busy` | `BUSY` (transient) | no |
| `kIOReturnBadArgument`, `KERN_INVALID_ARGUMENT`, `phx::Status::BadArgument` | `INVALID` | no |
| `kIOReturnUnsupported`, `KERN_NOT_SUPPORTED`, `kIOReturnNotPrivileged`, `phx::Status::Unsupported` | `UNSUPPORTED` | no |
| `kIOReturnNotFound`, `phx::Status::NotFound`, `StaleHandle` | `STALE` | no |
| `kIOReturnTimeout`, `phx::Status::Timeout` | `TIMEOUT` | no |
| `kIOReturnNotOpen`, `NoDevice`, `NotReady`, `Aborted`, `KERN_ABORTED`, `kIOReturnError`, `phx::Status::Faulted` | `DEVICE_LOST` | **yes** |

After quarantine, all transport callbacks and `nvmtl_phx_transport_query_info`
return `NVMTL_NATIVE_ERR_DEVICE_LOST` and increment `post_quarantine_rejects`
without issuing any IOKit method call. `nvmtl_phx_transport_destroy` skips
per-BO/context method calls on a quarantined client and only closes the
connection (`IOServiceClose` tears down kernel-side state).

## Injectable IOKit Layer and Offline Safety

All macOS IOKit calls go through `nvmtl_phx_iokit_ops`:
`open_service`, `close_service`, `call_method`, `map_memory`, `unmap_memory`,
`monotonic_time_ns` (optional `sleep_ns`).

- `nvmtl_phx_iokit_ops_system()` is compiled only under `#ifdef __APPLE__` and is
  rejected by `nvmtl_phx_transport_create()` unless BOTH
  `nvmtl_phx_iokit_system_set_enabled(1)` and `cfg.allow_system_iokit = 1` are
  set. On non-Apple hosts it returns an all-zero ops table.
- Unit tests inject `fake_iokit_ops(&fake_kext)`, a stateful offline simulator
  that validates every selector's byte shape, 48-bit GPUVM VA alignment and
  overlap, BO handle table, shared-BO permission rules, IOSurface cookie/surface
  ID, executable IB coverage, and WAITSEQ retirement. Zero real
  `IOServiceOpen` / `IOConnectCallMethod` / `IOConnectMapMemory64` calls are
  issued, and the real PhxBringup service is never opened.

## Telemetry

`nvmtl_phx_transport_get_stats(tr, &stats)` exposes:
`iokit_calls_ok`, `iokit_calls_err`, `bo_alloc_calls`, `bo_free_calls`,
`iosurface_import_calls`, `gfx_submits`, `compute_submits`, `fence_waits`,
`fence_timeouts`, `quarantine_trips`, `abi_mismatch_rejects`,
`bo_shared_releases`, `post_quarantine_rejects`.

## Offline Verification

```sh
# Focused golden-ABI / transport / device-cmdsched-core-runtime suite (ASan + UBSan)
nice -n 15 make -j2 test-native-phx-transport

# Plugin syntax check
nice -n 15 make check-nmplugin-compile
```

The test suite covers:

1. Golden ABI constants, selector table, runtime `verify_abi` report.
2. HELLO decode / `verify_handshake` drift matrix.
3. GPUVM VA placement validator.
4. Transport create + `verify_abi` + QUERYINFO + teardown.
5. Fail-closed create failure matrix (build 37/35, minor 11, bad caps, truncated
   QUERYINFO, unsupported open, CTX alloc failures with cleanup).
6. BO alloc/free validation, rollback, alignment, fault mapping.
7. IOSurface import / shared release incl. cookie and in-band status matrix.
8. IB submit/fence paths: mapped atomic acquire loads, stale all-ones wrap
   safety, auto-progress, timeout bound, unmapped WAITSEQ fallback, unknown
   target fail-closed, transient vs fatal error mapping.
9. End-to-end `nvmtl_native_device` + `nvmtl_native_cmdsched` round trip.
10. Scheduler hang timeout -> device quarantine -> transport latched shut.
11. End-to-end `nvmtl_native_core_runtime` submit/poll/wait/heap lifecycle.
12. Core runtime quarantine propagation.

## Invariants

- `kKextBuild` remains **36** (`NVMTL_PHXN_KEXT_BUILD`); never bump for an
  isolated change. Build drift fails closed.
- No RADV, Vulkan, or Mesa symbols are referenced by the transport adapter.
- `nvmtl_phx_transport_ops(NULL)` returns an all-zero ops table.
- `nvmtl_phx_transport_register_surface_cookie()` accepts `plane == 0` only.
- Tests are strictly offline and synthetic; no Apple shaders, live hardware,
  EFI/AuxKC/NVRAM/SIP/AMFI changes, or personal paths.
