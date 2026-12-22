# Wave 14 W14-NM2 (Item 250) — Multi-Frame Windowed Native Present, 4-Stage Unified-Bus E2E & Structured Telemetry

Offline-verified changes on `main` (no live GPU/system mutation in CI):

> **Wave 14D (Item 257) follow-up:** the host-backed IOSurface unified-bus present gate,
> multiframe vertex `attributeStride`, IOSurface offscreen render target, compute-vs-G2
> candidate gating, SurfaceShare teardown pump and honest probe output are fixed in
> `docs/wave14d-fix-nm2-iosurface-present-and-multiframe.md`.

## 1. Multi-frame windowed `CAMetalLayer` native present & dynamic resize

- `src/nmplugin/nvmtl_present_drawable_pool.h/.c` (new): bounded per-drawable
  identity cache for the opt-in native present path.
  - Exact identity key: `(surface_id, plane, width, height, bytes_per_row, gpu_va,
    length, share_cookie, format, tiling)`. A resize or reallocated IOSurface
    that reuses a surface id with changed geometry/cookie/VA retires the stale
    slot (`stale_rejects++`) and never produces a stale cache hit.
  - `nvmtl_present_pool_acquire()` admits/reuses a drawable and assigns a
    monotonic fence sequence. Live entries are bounded by
    `NVMTL_PRESENT_POOL_MAX_SLOTS` (8) with LRU eviction; `retire_surface()`
    runs on drawable texture dealloc and `retire_all()` on device teardown,
    returning `live` to 0.
  - Assigns a monotonic 64-bit fence sequence per present (`_presentFenceSeq`
    replaces the old hardcoded `1ull` sequence).
- `src/nmplugin/NVMTLObjects.m`: wires the pool into `nvmtlRecordDrawable`,
  retires drawable slots in `NVMTLTexture -dealloc`, and resets the pool on
  device teardown. `NVMTLDevice.m` reclaims dead shared-grant keep entries on
  every drawable cold miss (no 48-slot threshold), so retired/resized drawables
  release their SurfaceShare export slots promptly.
- `src/nmplugin/nvmtl_surf_share.c`: `nvmtl_ss_binding` now records geometry and
  format; `nvmtl_surf_share_bind()` releases and re-exports a stale binding when
  the same surface id changes geometry. Added lifecycle counters
  (`nvmtl_surf_share_stats_get()`): exports, releases, live, peak_live.

## 2. Unified-bus 4-stage E2E (Compute P3 -> Render G2 -> CP-DMA Blit -> Windowed Present)

- `nvmtl_native_core_runtime.c/.h` + `nvmtl_native_metal_bus.c/.h`: added
  explicit cross-queue dependency API
  (`nvmtl_native_bus_cmdbuf_set_dependency(cb, dep_queue, dep_seq)`); the
  command buffer waits host-side for the dependency queue to retire `dep_seq`
  before submission.
- `nvmtl_native_metal_bus_objc.c`: a single Metal command buffer may now hold
  one COMPUTE session (CP-DMA blit/events) and one GFX session (present record)
  and commit them in dependency order in one TAKEOVER (COMPUTE first, GFX
  depends on the COMPUTE submit sequence, combined completion after both
  retire). A poisoned/unsupported session still falls back to RADV; a GFX
  commit failure after COMPUTE submission fails the command buffer closed with
  `ERR_STATE` instead of double-executing on RADV.
- `nvmtl_vk.c` / `NVMTLObjects.m`: G2 commit now honors the command buffer's
  recorded Metal wait/signal events (`nvmtl_vk_native_render_g2_commit_ex`),
  and host-side `setSignaledValue:` propagates into the native async event
  slots (`nvmtl_vk_native_event_host_signal`). This gives explicit cross-stage
  MTLEvent synchronization between Compute P3, Render G2, CP-DMA Blit and
  Present, alongside the existing P3 GL2/L1 coherency flush, render CB flush
  and present PWS release/acquire epilogue.

## 3. Default-OFF per-app native opt-in gate

- `src/nmplugin/nvmtl_native_optin.h` (new): pure-C rules shared by driver and
  tests.
  - Opt-in sources: `NVMTL_NATIVE_APP_ALLOWLIST=app1,app2` (exact executable
    names, comma separated, whitespace trimmed) or `app-profiles.conf` profile
    option `native_optin=1` (also `on|true|yes`; `0|off|false|no|inherit`).
  - Wildcards and blanket spellings (`*`, `all`, `1`, `0`) are rejected
    fail-closed for the whole allowlist.
  - Hard guard: `WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`,
    `WindowManager`, `SystemUIServer` are never auto-enabled, even when named;
    a dedicated debug override `NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL=1` (exact `1`)
    is required to bypass the guard. `NVMTL_NO_NATIVE_OPTIN=1` is an
    unconditional kill switch.
  - `nvmtl_app_profile.h`: `native_optin` is runtime-only; it never changes
    generated shader code or the profile cache tag. `tok[8]` parsing and
    comment skipping remain backwards compatible with the live
    `app-profiles.conf` format.
  - `NVMTLLibraryLoad.m`: resolves the opt-in once per process and fills only
    unset native environment defaults (`NVMTL_BACKEND=native`,
    `NVMTL_COMPUTE_BACKEND=native`, `NVMTL_COMPUTE_P3=1`,
    `NVMTL_COMPUTE_WAVE_SIZE=32`, `NVMTL_BLIT_BACKEND=native`,
    `NVMTL_RENDER_BACKEND=native`, `NVMTL_RENDER_ALLOW_PROC=<me>`,
    `NVMTL_RENDER_G2=1`, `NVMTL_RENDER_G2_AIR_NIR=1`,
    `NVMTL_AIR_COMPILER=nir`, `NVMTL_AIR_GRAPHICS_COMPILER=nir`,
    `NVMTL_RENDER_PRESENT=1`, `NVMTL_NATIVE_BUS_TAKEOVER=1`,
    `NVMTL_NATIVE_BUS_PRESENT=1`). Explicit environment/conf values and kill
    switches win; default unprofiled/non-allowlisted processes are unchanged.

## 4. Structured exit telemetry

`NVMTL_TELEMETRY_SUMMARY=1` emits one key=value line to stderr at exit;
`NVMTL_TELEMETRY_SUMMARY=json` emits a single-line JSON object. Default OFF.

Fields (exact): `g2_native_draws`, `g2_radv_fallbacks`,
`air_nir_compute_hits`, `air_nir_graphics_hits`, `bus_takeover_commits`,
`bus_takeover_fallbacks`, `present_native_attempts`, `present_native_ok`,
`present_headless_rejects`, `present_radv_fallbacks`, `surfshare_exports`,
`surfshare_releases`, `surfshare_live_end`, `surfshare_peak_live`.

## 5. Probe and offline tests

- `tools/metal_native_multiframe_e2e_probe.m`: offline-first probe with
  `--dry-run`/`--self-test`/`--validate-source` (`gpu_calls=0`) and
  `--live --i-understand-live-gpu [--case A|B|C|D|all]`:
  - Case A: 60-frame continuous windowed present, animated color, sampled
    readback (`present_native_ok=60`, `radv_fallbacks=0`,
    `surfshare_peak_live<=8`, `surfshare_live_end=0`).
  - Case B: resize `256x256 -> 384x256 -> 128x128`, 10 frames each, exact
    readback after each resize, zero stale SurfaceShare entries.
  - Case C: single-process Compute P3 -> Render G2 -> CP-DMA Blit -> Windowed
    Native Present with MTLEvent sync, bit-exact readback, 4 native stages,
    `radv_fallbacks=0`, `bus_takeover_fallbacks=0`.
  - Case D: headless present fail-closed (`headless_rejects>=1`) and
    non-allowlisted process stays default RADV (`native_optin_active=0`).
- Live mode prints `NVMTL_PROBE_SUMMARY tag=live ...` with the observed stage
  results alongside the driver's `NVMTL_TELEMETRY_SUMMARY` exit line.
- Offline tests: `tests/test_wave14_nm2_present_telemetry.c` (100-frame +
  multi-resize pool churn, opt-in/profile parsing, telemetry formatting) and
  `tests/test_wave14_nm2_bus_e2e.c` (4-stage packet/sync ordering, multi-session
  TAKEOVER); wired as `make test-wave14-nm2`.
- `kKextBuild` remains 36; no kernel change.
