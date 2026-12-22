# Wave 14D (Item 257) — W14-NM2 Host-Backed IOSurface Present Gate, Multiframe Vertex Stride & 4-Stage Native Closure

Offline root-cause fix on `main` (no live GPU probe, no kext/EFI/AuxKC/NVRAM/system
mutation in this change; `kKextBuild` remains `36`).

## 1. Observed Failures (Wave 14C Stage S2B, Gate S2-3a)

`metal_native_multiframe_e2e_probe` failed Cases A/B/C/D under the full W14-NM2 opt-in
environment, and Cases A/B failed the telemetry contract even without the unified bus:

- `native bus: fail-closed reject at objc.present (reason 6, detail 0)` —
  `NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG` aborted the command buffer
  (`MTLCommandBufferErrorInternal`) in Cases A/B/C/D.
- Case C: `g2_native_draws=0 g2_radv_fallbacks=1 air_nir_graphics_hits=0
  bus_takeover_commits=1 bus_takeover_fallbacks=3 present_native_attempts=0
  present_native_ok=0 bus_blit_*_ops=0`.
- Render-only Case A/B: `g2_radv_fallbacks=60/30` from
  `nvmtl-g2: refuse mask=0x10 reason=vertex buffer stride invalid`,
  `present_native_attempts=0`, `surfshare_live_end=3`.

## 2. Root Causes & Fixes

### 2.1 Unified-bus present record rejected host-backed IOSurface drawables

`nvmtl_native_bus_objc_encode_present_record()` treated `length == 0` / `bytes_per_row == 0`
as invalid arguments. Real `CAMetalLayer` drawables on this host are host-backed
IOSurfaces (`root->_hostOn == YES`, `root->_backBuf == nil`), so
`nvmtlRecordDrawable:presentation:` passed `gva=0, len=0, pitch=0` and the gate returned
`REJECT` (`NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG`), aborting the command buffer before
the existing native-present path could run.

- **Bridge gate (`nvmtl_native_metal_bus_objc.c`)**:
  - `valid` now checks only structural arguments (`token`, `width > 0`, `height > 0`,
    `depth_active` in `{0,1}`). `length > 0` and `bytes_per_row > 0` moved into `backed`
    alongside `surface_id`, `gpu_va`, `share_cookie`. An unbacked drawable is a clean
    `PASSTHROUGH` (`PRESENT_STATE`) to the existing native-present/RADV path; truly invalid
    arguments still `REJECT` (`INVALID_ARG`).
  - A token already poisoned by a non-bus encoder (`objc_token_poisoned()`) returns
    `PASSTHROUGH` without opening a bus session.
- **Driver (`NVMTLObjects.m`)**:
  - `nvmtlRecordDrawable:presentation:` resolves the drawable backing once through
    `nvmtl_bus_iosurf_vmidb_pin()` (the same selector-23 VMID-B import path used by the
    proven native-present code: `nvmtl_surface_ensure_shared` +
    `nvmtl_vk_native_iosurface_prepare_import` + `nvmtl_iosurface_vmidb_acquire`) and uses
    that VA / pitch / length / cookie for both the unified-bus present record and the
    native-present descriptor. The VMID-B lease is pinned on the command buffer
    (`NVMTLBusIosurfLease` / `_busIosurfLeases`) until completion and released in both
    finish paths and `dealloc`, matching the G2 commit bridge's lease-retention contract.
  - When the unified bus cannot take the command buffer (render/compute encoder), the
    present record cleanly passes through and the existing native-present path performs
    the present.

### 2.2 Multiframe probe vertex binding had stride 0

`encode_fullscreen_render()` used `setVertexBytes:` without an `MTLVertexDescriptor` or
`attributeStride`, so G2 capture saw `stride == 0` and failed closed with
`refuse mask=0x10 reason=vertex buffer stride invalid` on every frame (and Case C's
`setVertexBuffer:offset:atIndex:` also had stride 0). G2's fail-closed stride check is
kept intact (unit-tested).

- **Probe (`tools/metal_native_multiframe_e2e_probe.m`)**: every render stage now binds a
  shared `MTLBuffer` with
  `setVertexBuffer:vb offset:0 attributeStride:sizeof(ProbeVertex) atIndex:0`
  (`ProbeVertex` is 32 bytes: `float4 pos; float4 col;`). `--self-test` asserts the
  32-byte stride layout.

### 2.3 Case C 4-stage E2E had additional non-native blockers

- **Compute opt-in blocked G2 render**: `renderCommandEncoderWithDescriptor:` sets
  `_nativeIneligible = YES` when `NVMTL_COMPUTE_BACKEND=native` is active (it tracks
  eligibility of the *compute* native record). `g2_candidate` / `render_candidate` /
  `mp_candidate` required `!_nativeIneligible`, so with both compute P3 and G2 enabled the
  native render path was refused (`g2_radv_fallbacks=1`). The compute record on the same
  command buffer is already excluded by `!rec`; the redundant `!_nativeIneligible`
  condition was removed from the dedicated native render candidates.
- **Offscreen color target lacked VMID-B backing**: Case C rendered to a plain
  `newTextureWithDescriptor:` color texture (no `_backBuf`/`_g2NativeBuf`). The probe now
  creates an IOSurface-backed 64x64 BGRA8 offscreen target (`make_iosurface_texture`,
  `IOSurfaceCreate` + `newTextureWithDescriptor:iosurface:plane:`), which G2 resolves via
  the selector-23 import cache and the CP-DMA blit can copy to the windowed drawable.
- **Unified-bus blit refused host-backed IOSurface textures**:
  `nvmtl_native_bus_describe_texture()` only accepted buffer-backed textures, so the
  offscreen -> drawable `copyFromTexture:toTexture:` fell back (`bus_blit_*_ops=0`) and
  poisoned the blit command buffer. It now describes host-backed linear IOSurface textures
  (VMID-B VA pinned on the command buffer, pitch/length from the IOSurface,
  `NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_IOSURFACE`), so the blit records as a CP-DMA op on the
  COMPUTE session.
- **Spurious bus fallbacks**: `nvmtl_native_bus_objc_session_takeover()` counted a fallback
  whenever a command buffer had no bus session, and whenever a session contained only
  sync ops (event/fence) on a command buffer poisoned by a render/compute encoder.
  - No session at all now returns `0` without counting a fallback (nothing to take over).
  - Sessions track `gpu_work` (set by blit/present ops). An incomplete session with no GPU
    work is discarded silently; a poisoned session with genuine GPU work still counts one
    fallback.
  - Event/fence encode entry points return `PASSTHROUGH` without opening a session when
    the token is already poisoned.
  - Result for Case C: compute P3 (cb1) and render G2 (cb2) use their dedicated native
    paths with no bus session/fallback; the blit (cb3) and present (cb4) commit through
    the unified bus (`bus_takeover_commits=2`, `bus_takeover_fallbacks=0`,
    `bus_blit_t2t_ops=1`).

### 2.4 Native present counters and SurfaceShare teardown

- `present_native_attempts` stayed 0 in Cases A/B because G2 fell back to RADV, whose
  completion path only runs the present action and never enters
  `nvmtlFinishNativeStatus` (the native-present telemetry/validation gate). With G2
  native rendering restored, the native completion path runs
  `nvmtl_present_native_execute_ex` for windowed Cases A/B/C (native ok) and headless Case
  D (`present_headless_rejects >= 1`, `present_native_ok == 0`).
- `surfshare_live_end=3` / `1` at exit was not a missing export/release: resizes already
  released retired drawables, but the final `NSWindow`/`CAMetalLayer` kept drawables (and
  their IOSurfaces) alive past `main`, so the driver's exit-time dead keep-entry reclaim
  could not release the last slots. The probe now tears down the window/layer
  (`teardown_windowed_layer`: close, clear `contentView`, release the layer) and pumps the
  runloop for 80 ms before returning, so QuartzCore flushes the drawable release
  transaction before exit telemetry; the driver's existing keep reclaim then releases the
  dead SurfaceShare entries (`surfshare_live_end=0`, zero stale entries across
  `256 -> 384 -> 128` resizes).

### 2.5 Honest probe output

Live probe lines now separate measured probe-side results (`compute_stage_ok`,
`render_stage_ok`, `blit_stage_ok`, `present_stage_ok`, `exact`, `present_ok`,
`native_optin_active`) from the driver-telemetry contract (`expected_*`,
`driver_telemetry=NVMTL_TELEMETRY_SUMMARY`). `NVMTL_PROBE_SUMMARY` carries
`probe_scope=probe_only driver_telemetry_correlation=external`; Case D no longer prints a
static `expected_native_optin_active=0` when the process is allowlisted.

## 3. Offline Verification

- `make test-wave14-nm2`: present-pool/telemetry suite, 4-stage bus E2E suite (including
  new Wave 14D host-backed present PASSTHROUGH / no-spurious-fallback / healthy present
  takeover assertions), and the offline multiframe probe suite (`--self-test`,
  `--validate-source`, `--dry-run`, refusal/usage gates; compile with
  `-framework IOSurface`).
- `make test-native-metal-bus`, `make test-native-bus-phx-bridge`,
  `make test-nmplugin-surfshare-lifecycle`, `make test-wave12-nm1`,
  `make test-wave13-nm2`, `make test-wave9a-g2-air-nir` (real-dylib G2 bridge when
  available).
- Full offline CI `python3 tools/nullarc_offline_ci.py --jobs 1`, privacy audit, and
  offline `NVMTLDriver.bundle` build/sign verification.
- No changes to `tools/stage3_air_nir_poc/`, `src/phxbringup/`, `src/phxaccel/`,
  `src/smcphx/`, `src/nmtrust/`, EFI, AuxKC, or NVRAM; `kKextBuild` remains `36`.
