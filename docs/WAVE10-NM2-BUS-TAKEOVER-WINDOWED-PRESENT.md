# Wave 10 / W10-NM2 (Item 232) — Unified Native Bus TAKEOVER Blit/Sync Closure & Windowed CAMetalLayer Present Probe

Branch: `AgnoyZ/wave10-nm2-bus-takeover-windowed-present` (offline-only; no `--live`, no install, no system mutation).
`kKextBuild` remains **36** (`src/phxbringup/` untouched).

## 1. Remaining MTLBlitCommandEncoder methods now on the unified bus

`MTLBlitCommandEncoder` used to forward only `copyFromBuffer:toBuffer:` and `fillBuffer:range:value:`.
Wave 10 adds ObjC-safe descriptors and bridge functions in `nvmtl_native_metal_bus_objc.{h,c}`:

| Metal selector | Bridge function | Bus encoding |
| --- | --- | --- |
| `copyFromBuffer:...toTexture:...` | `nvmtl_native_bus_objc_encode_blit_b2t` | `nvmtl_native_bus_blit_copy_buffer_to_texture` |
| `copyFromTexture:...toBuffer:...` | `..._encode_blit_t2b` | `..._blit_copy_texture_to_buffer` |
| `copyFromTexture:...toTexture:...` | `..._encode_blit_t2t` | `..._blit_copy_texture_to_texture` |
| `generateMipmapsForTexture:` | `..._encode_blit_gen_mipmaps` | `..._blit_generate_mipmaps` |
| `synchronizeResource:` | `..._encode_blit_sync_resource` | `..._blit_synchronize_resource` |

`nvmtl_native_bus_objc_blit_texture` (plain C) carries the real VMID-B base VA/size, width/height/depth,
array length, mip count, sample count, `SW_MODE` (0 linear / 24 64KiB Z-X tiled), IOSurface plane/flags,
row pitch, format and texture type. `NVMTLObjects.m` fills it only for textures directly backed by a
persistent VMID-B buffer span (`_backBuf->_nativeBuf`, no parent/view/alias/swizzle/private copy/tiled
image) whose linear level chain fits the span. Anything else is a clean `PASSTHROUGH` (or strict `REJECT`
under `NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED=1`), and the command buffer is marked as unsupported.

The default path (`NVMTL_BACKEND` unset/`radv`, `NVMTL_NATIVE_BUS_TAKEOVER` unset/`0`,
`NVMTL_RENDER_PRESENT` unset/`0`) is byte-identical: every hook starts with the lock-free
`nvmtl_native_bus_objc_is_enabled()` branch and allocates/records nothing.

## 2. TAKEOVER commit, EOP retirement and RADV abandonment

* `nvmtl_native_bus_objc_session_takeover(token, complete, user_ctx)` ends a single healthy bus session,
  commits it to the configured transport, and returns:
  * `1` — takeover committed; `complete` fires exactly once on bus EOP retirement;
  * `0` — not taken (disabled, no session, poisoned/mixed-unsupported, >1 queue session, capacity or
    transport refusal); the caller runs the untouched RADV path;
  * `-1` — strict fail-closed refusal (the command buffer must fail closed).
* A bridge-owned poller polls each committed bus sequence (2 ms cadence) and invokes the completion
  callback. Teardown stops and joins it before the bus is destroyed (`predestroy` hook), draining pending
  entries with an error status. A 10 s deadline is a timeout, never a false success.
* `-[NVMTLCommandBuffer commit]` in TAKEOVER mode abandons every unused RADV submission part and the
  `_c` recording before returning, sets Committed/Scheduled, then lets `nvmtlFinishNativeStatus:` publish
  `MTLCommandBufferStatusCompleted`, run completion handlers and present actions after EOP retirement.
  Nothing executes twice.
* Any unsupported/RADV-only operation on the same command buffer (render/parallel-render/compute/accel
  encoder, non-native resource, present fallback, options/aspect override, event/fence passthrough) calls
  `nvmtl_native_bus_objc_mark_unsupported(token)`; takeover then falls back to RADV (or `-1` in strict mode).
* Command-buffer `encodeSignalEvent:` / `encodeWaitForEvent:` now share the COMPUTE session with blit/fence
  ops so mixed Blit+Sync+Compute command buffers take over as one bus command buffer.

New bus telemetry fields (also formatted by `nvmtl_native_bus_objc_format_stats`):

```
bus_takeover_commits bus_takeover_fallbacks
bus_blit_b2t_ops bus_blit_t2b_ops bus_blit_t2t_ops bus_blit_mipmap_ops bus_blit_sync_ops
```

`nvmtl_native_bus_objc_diag` exposes `bus_takeover_commits` / `bus_takeover_fallbacks` and the existing
session counters.

## 3. `--windowed` CAMetalLayer present probe

`tools/metal_native_present_probe.m` keeps every headless behavior and adds `--windowed`:

* Offline `--dry-run --windowed` / `--self-test --windowed` / `--validate-source --windowed` are pure CPU
  (`gpu_calls=0`) and verify the `windowed_native` / `windowed_radv_fallback` transitions and the borderless
  `NSWindow` + `CAMetalLayer` plan without touching AppKit or Metal.
* `--live --i-understand-live-gpu --windowed` creates a 64×64 borderless `NSWindow` on the AppKit main
  thread with a `CAMetalLayer` (`framebufferOnly=NO`, BGRA8Unorm), draws the deterministic full-screen
  triangle, calls `presentDrawable:`, pumps the runloop briefly, verifies pixel parity and tears down.
  Headless `--live` remains exactly as before.

## 4. Probes and offline verification

* `tools/metal_native_bus_takeover_probe.m` + `tests/test_metal_native_bus_takeover_probe.py`:
  offline `--dry-run`, `--self-test`, `--validate-source` (`gpu_calls=0`) verify env parsing,
  default-RADV vs shadow-only vs native-takeover vs no-VMIDB vs mixed-unsupported/strict contracts, and the
  Blit+Sync API surface. The gated `--live --i-understand-live-gpu` path exercises real
  `fillBuffer`, `copyFromBuffer:toBuffer:`, `copyFromBuffer:toTexture:`, `copyFromTexture:toBuffer:`,
  `copyFromTexture:toTexture:`, `synchronizeResource:`, `MTLEvent`/`MTLFence` and CPU readback.
* `tests/test_native_metal_bus.c` adds: all five bridge ops (valid + invalid VA/format/overlap), per-op
  telemetry + formatted stats, TAKEOVER commit with EOP-retirement callback, mixed-unsupported fallback,
  strict `-1` refusal, and a bus-level Blit+Sync+Compute ordering test asserting
  `DMA_DATA → CS_PARTIAL_FLUSH → ACQUIRE_MEM → DISPATCH_DIRECT` with barrier pairs.
* Wired as `make test-metal-native-bus-takeover-probe` (and into `NATIVE_METAL_ALL_TARGETS`), plus the
  `native-metal-bus-takeover-probe` suite in `tools/nullarc_offline_ci.py`.

## 5. Residuals (honest)

* Live windowed `objc.present` and live bus TAKEOVER acceptance remain owner-approved hardware items; this
  wave is offline-only and never authorizes a hardware claim.
* A command buffer containing a render/compute command encoder is intentionally not takeover-eligible in
  this wave (those encoders poison takeover), so mixed coverage here is Blit + Sync + bus-level Compute.
